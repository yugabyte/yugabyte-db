// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//
package org.yb.pgsql;

import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.net.Socket;
import java.net.SocketTimeoutException;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.List;

/**
 * Minimal PostgreSQL v3 protocol client (trust auth only).
 *
 * pgjdbc decides on its own where Sync and Flush go, but the YSQL batch detection in
 * SocketBackend peeks at the byte that follows each Execute, so the transaction-site tests need to
 * choose the exact message sequence: Execute+Sync, Execute+Flush, several Executes before one Sync,
 * Describe before Bind. Messages are queued by the builder methods and written by send().
 */
public class TxnSiteWireClient implements AutoCloseable {
  private static final int BODY_READ_TIMEOUT_MS = 120000;

  /** One backend message. */
  public static class Msg {
    public final char type;
    public final byte[] body;

    Msg(char type, byte[] body) {
      this.type = type;
      this.body = body;
    }

    private String field(char code) {
      // ErrorResponse / NoticeResponse: (code byte, cstring)* terminated by 0.
      int i = 0;
      while (i < body.length && body[i] != 0) {
        char c = (char) body[i];
        int end = i + 1;
        while (body[end] != 0) {
          end++;
        }
        if (c == code) {
          return new String(body, i + 1, end - i - 1, StandardCharsets.UTF_8);
        }
        i = end + 1;
      }
      return null;
    }

    public String sqlState() {
      return field('C');
    }

    public String message() {
      return field('M');
    }

    /** CommandComplete tag. */
    public String tag() {
      return new String(body, 0, body.length - 1, StandardCharsets.UTF_8);
    }

    /** DataRow columns as text (null for SQL NULL). */
    public List<String> row() {
      List<String> cols = new ArrayList<>();
      int n = ((body[0] & 0xff) << 8) | (body[1] & 0xff);
      int pos = 2;
      for (int c = 0; c < n; c++) {
        int len = readInt(body, pos);
        pos += 4;
        if (len < 0) {
          cols.add(null);
        } else {
          cols.add(new String(body, pos, len, StandardCharsets.UTF_8));
          pos += len;
        }
      }
      return cols;
    }

    @Override
    public String toString() {
      switch (type) {
        case 'E': return "Error[" + sqlState() + " " + message() + "]";
        case 'N': return "Notice[" + sqlState() + " " + message() + "]";
        case 'C': return "Complete[" + tag() + "]";
        case 'D': return "Row" + row();
        case 'Z': return "Ready[" + (char) body[0] + "]";
        default: return String.valueOf(type);
      }
    }
  }

  private final Socket socket;
  private final java.io.InputStream in;
  private byte[] buf = new byte[65536];
  private int start = 0;
  private int end = 0;
  private final OutputStream out;
  private final ByteArrayOutputStream pending = new ByteArrayOutputStream();
  private int backendPid = -1;

  public TxnSiteWireClient(String host, int port, String user, String database)
      throws IOException {
    socket = new Socket(host, port);
    socket.setTcpNoDelay(true);
    in = socket.getInputStream();
    out = socket.getOutputStream();

    ByteArrayOutputStream startup = new ByteArrayOutputStream();
    writeInt(startup, 196608);
    cstr(startup, "user");
    cstr(startup, user);
    cstr(startup, "database");
    cstr(startup, database);
    startup.write(0);
    byte[] body = startup.toByteArray();
    ByteArrayOutputStream packet = new ByteArrayOutputStream();
    writeInt(packet, body.length + 4);
    packet.write(body, 0, body.length);
    out.write(packet.toByteArray());
    out.flush();

    for (Msg m : readUntilReady(BODY_READ_TIMEOUT_MS)) {
      if (m.type == 'R' && readInt(m.body, 0) != 0) {
        throw new IOException("only trust authentication is supported");
      }
      if (m.type == 'E') {
        throw new IOException("startup failed: " + m);
      }
      if (m.type == 'K') {
        backendPid = readInt(m.body, 0);
      }
    }
  }

  public int backendPid() {
    return backendPid;
  }

  public TxnSiteWireClient parse(String stmtName, String sql) {
    ByteArrayOutputStream b = new ByteArrayOutputStream();
    cstr(b, stmtName);
    cstr(b, sql);
    writeShort(b, 0);
    return queue('P', b);
  }

  /** Bind with text parameters and text results. */
  public TxnSiteWireClient bind(String portal, String stmtName, String... params) {
    ByteArrayOutputStream b = new ByteArrayOutputStream();
    cstr(b, portal);
    cstr(b, stmtName);
    writeShort(b, 0);
    writeShort(b, params.length);
    for (String p : params) {
      if (p == null) {
        writeInt(b, -1);
      } else {
        byte[] v = p.getBytes(StandardCharsets.UTF_8);
        writeInt(b, v.length);
        b.write(v, 0, v.length);
      }
    }
    writeShort(b, 0);
    return queue('B', b);
  }

  public TxnSiteWireClient describeStatement(String stmtName) {
    ByteArrayOutputStream b = new ByteArrayOutputStream();
    b.write('S');
    cstr(b, stmtName);
    return queue('D', b);
  }

  public TxnSiteWireClient describePortal(String portal) {
    ByteArrayOutputStream b = new ByteArrayOutputStream();
    b.write('P');
    cstr(b, portal);
    return queue('D', b);
  }

  public TxnSiteWireClient execute(String portal, int maxRows) {
    ByteArrayOutputStream b = new ByteArrayOutputStream();
    cstr(b, portal);
    writeInt(b, maxRows);
    return queue('E', b);
  }

  /** Parse + Bind + Execute on the unnamed statement and portal. */
  public TxnSiteWireClient extended(String sql, String... params) {
    return parse("", sql).bind("", "", params).execute("", 0);
  }

  public TxnSiteWireClient sync() {
    return queue('S', new ByteArrayOutputStream());
  }

  public TxnSiteWireClient flush() {
    return queue('H', new ByteArrayOutputStream());
  }

  public TxnSiteWireClient query(String sql) {
    ByteArrayOutputStream b = new ByteArrayOutputStream();
    cstr(b, sql);
    return queue('Q', b);
  }

  /** Writes every queued message in one go. */
  public void send() throws IOException {
    out.write(pending.toByteArray());
    out.flush();
    pending.reset();
  }

  /**
   * Reads one message, or returns null if no complete message arrives within timeoutMs. Bytes of
   * a partly received message stay buffered: with a small ysql_output_buffer_size the server can
   * flush half a DataRow and then block, so a read must never wait for the rest of a message
   * longer than the caller asked.
   */
  public Msg read(long timeoutMs) throws IOException {
    long deadline = System.currentTimeMillis() + timeoutMs;
    while (true) {
      if (end - start >= 5) {
        int len = readInt(buf, start + 1);
        if (end - start >= 1 + len) {
          char type = (char) buf[start];
          byte[] body = new byte[len - 4];
          System.arraycopy(buf, start + 5, body, 0, len - 4);
          start += 1 + len;
          return new Msg(type, body);
        }
      }
      long left = deadline - System.currentTimeMillis();
      if (left <= 0 || !fill(left)) {
        return null;
      }
    }
  }

  private boolean fill(long timeoutMs) throws IOException {
    if (start > 0) {
      System.arraycopy(buf, start, buf, 0, end - start);
      end -= start;
      start = 0;
    }
    if (end == buf.length) {
      buf = java.util.Arrays.copyOf(buf, buf.length * 2);
    }
    socket.setSoTimeout((int) Math.max(1, timeoutMs));
    int n;
    try {
      n = in.read(buf, end, buf.length - end);
    } catch (SocketTimeoutException e) {
      return false;
    }
    if (n < 0) {
      throw new IOException("connection closed by the server");
    }
    end += n;
    return true;
  }

  /** Reads everything that arrives within windowMs. */
  public List<Msg> readFor(long windowMs) throws IOException {
    List<Msg> msgs = new ArrayList<>();
    long deadline = System.currentTimeMillis() + windowMs;
    while (true) {
      long left = deadline - System.currentTimeMillis();
      if (left <= 0) {
        return msgs;
      }
      Msg m = read(left);
      if (m == null) {
        return msgs;
      }
      msgs.add(m);
    }
  }

  /** Reads up to and including the next ReadyForQuery. */
  public List<Msg> readUntilReady(long timeoutMs) throws IOException {
    List<Msg> msgs = new ArrayList<>();
    long deadline = System.currentTimeMillis() + timeoutMs;
    while (true) {
      long left = deadline - System.currentTimeMillis();
      Msg m = left > 0 ? read(left) : null;
      if (m == null) {
        throw new IOException("no ReadyForQuery within " + timeoutMs + " ms; got " + msgs);
      }
      msgs.add(m);
      if (m.type == 'Z') {
        return msgs;
      }
    }
  }

  /** Simple Query round trip. */
  public List<Msg> simple(String sql) throws IOException {
    query(sql).send();
    return readUntilReady(BODY_READ_TIMEOUT_MS);
  }

  public static List<Msg> ofType(List<Msg> msgs, char type) {
    List<Msg> res = new ArrayList<>();
    for (Msg m : msgs) {
      if (m.type == type) {
        res.add(m);
      }
    }
    return res;
  }

  public static Msg firstError(List<Msg> msgs) {
    List<Msg> errs = ofType(msgs, 'E');
    return errs.isEmpty() ? null : errs.get(0);
  }

  public static List<String> tags(List<Msg> msgs) {
    List<String> res = new ArrayList<>();
    for (Msg m : ofType(msgs, 'C')) {
      res.add(m.tag());
    }
    return res;
  }

  @Override
  public void close() throws IOException {
    try {
      queue('X', new ByteArrayOutputStream());
      send();
    } catch (IOException e) {
      // The server may already have closed the connection.
    }
    socket.close();
  }

  private TxnSiteWireClient queue(char type, ByteArrayOutputStream body) {
    byte[] b = body.toByteArray();
    pending.write(type);
    writeInt(pending, b.length + 4);
    pending.write(b, 0, b.length);
    return this;
  }

  private static void cstr(ByteArrayOutputStream b, String s) {
    byte[] v = s.getBytes(StandardCharsets.UTF_8);
    b.write(v, 0, v.length);
    b.write(0);
  }

  private static void writeInt(ByteArrayOutputStream b, int v) {
    b.write((v >>> 24) & 0xff);
    b.write((v >>> 16) & 0xff);
    b.write((v >>> 8) & 0xff);
    b.write(v & 0xff);
  }

  private static void writeShort(ByteArrayOutputStream b, int v) {
    b.write((v >>> 8) & 0xff);
    b.write(v & 0xff);
  }

  private static int readInt(byte[] b, int pos) {
    return ((b[pos] & 0xff) << 24) | ((b[pos + 1] & 0xff) << 16)
        | ((b[pos + 2] & 0xff) << 8) | (b[pos + 3] & 0xff);
  }
}
