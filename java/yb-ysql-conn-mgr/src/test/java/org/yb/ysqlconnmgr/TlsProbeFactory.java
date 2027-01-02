// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License. You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied. See the License for the specific language governing permissions and limitations
// under the License.
//

package org.yb.ysqlconnmgr;

import java.io.IOException;
import java.net.Socket;
import java.security.NoSuchAlgorithmException;
import java.security.Principal;
import java.security.PrivateKey;
import java.security.SecureRandom;
import java.security.cert.X509Certificate;

import javax.net.ssl.KeyManager;
import javax.net.ssl.SSLContext;
import javax.net.ssl.SSLPeerUnverifiedException;
import javax.net.ssl.SSLSocket;
import javax.net.ssl.TrustManager;
import javax.net.ssl.X509KeyManager;
import javax.net.ssl.X509TrustManager;

import com.yugabyte.ssl.WrappedFactory;

/**
 * An sslfactory for the JDBC driver that restricts what the client offers during the TLS
 * handshake and remembers what the handshake settled on. The driver exposes no connection
 * property for either, and it instantiates this class reflectively, so what the client offers
 * travels through static state and tests that use it must not run concurrently.
 */
public class TlsProbeFactory extends WrappedFactory {

  /**
   * A client key manager that never presents a certificate, but records whether the server asked
   * for one and which certificate authorities it named in its CertificateRequest.
   */
  public static class RecordingKeyManager implements X509KeyManager {
    static volatile boolean asked;
    static volatile Principal[] issuers;

    static void reset() {
      asked = false;
      issuers = null;
    }

    @Override
    public String chooseClientAlias(String[] keyType, Principal[] issuers, Socket socket) {
      RecordingKeyManager.asked = true;
      RecordingKeyManager.issuers = issuers;
      return null; // Present no client certificate.
    }

    @Override
    public String[] getClientAliases(String keyType, Principal[] issuers) { return null; }
    @Override
    public String[] getServerAliases(String keyType, Principal[] issuers) { return null; }
    @Override
    public String chooseServerAlias(String keyType, Principal[] issuers, Socket socket) {
      return null;
    }
    @Override
    public X509Certificate[] getCertificateChain(String alias) { return null; }
    @Override
    public PrivateKey getPrivateKey(String alias) { return null; }
  }

  private static String[] offeredProtocols;
  private static String[] offeredCipherSuites;
  private static volatile SSLSocket lastSocket;

  /**
   * JDK 8 ships TLSv1.3 but leaves it out of the "TLS" context's active protocols, and
   * setEnabledProtocols() cannot put it back: getEnabledProtocols() then reports a version the
   * ClientHello never offers, so a TLSv1.3 connection fails as though the server had refused it.
   * A context obtained as "TLSv1.3" enables it, and still lets a test pin a connection to
   * TLSv1.2. JDK 8u252 and older have no TLSv1.3 at all, hence the fallback.
   */
  static SSLContext newContext() throws NoSuchAlgorithmException {
    try {
      return SSLContext.getInstance("TLSv1.3");
    } catch (NoSuchAlgorithmException e) {
      return SSLContext.getInstance("TLS");
    }
  }

  public TlsProbeFactory() throws Exception {
    SSLContext ctx = newContext();
    // These tests are about what the pooler agrees to, not about who signed its certificate.
    // The key manager presents no certificate; it is here only to record whether conn mgr asked
    // for one, and which certificate authorities it named.
    ctx.init(new KeyManager[]{new RecordingKeyManager()},
        new TrustManager[]{new X509TrustManager() {
      public X509Certificate[] getAcceptedIssuers() { return new X509Certificate[0]; }
      public void checkClientTrusted(X509Certificate[] chain, String authType) {}
      public void checkServerTrusted(X509Certificate[] chain, String authType) {}
    }}, new SecureRandom());
    factory = ctx.getSocketFactory();
  }

  /**
   * Restricts what the next connection offers. Passing null for either argument leaves the JDK
   * defaults in place.
   */
  static void offer(String[] protocols, String[] cipherSuites) {
    offeredProtocols = protocols;
    offeredCipherSuites = cipherSuites;
    lastSocket = null;
  }

  static String negotiatedProtocol() {
    return lastSocket.getSession().getProtocol();
  }

  /** The certificate the server presented on the last connection. */
  static X509Certificate serverCertificate() throws SSLPeerUnverifiedException {
    return (X509Certificate) lastSocket.getSession().getPeerCertificates()[0];
  }

  static String negotiatedCipherSuite() {
    return lastSocket.getSession().getCipherSuite();
  }

  @Override
  public Socket createSocket(Socket s, String host, int port, boolean autoClose)
      throws IOException {
    // MakeSSL starts the handshake as soon as this returns, so restrict the socket now.
    SSLSocket socket = (SSLSocket) super.createSocket(s, host, port, autoClose);
    if (offeredProtocols != null) {
      socket.setEnabledProtocols(offeredProtocols);
    }
    if (offeredCipherSuites != null) {
      // JSSE puts the suites in the ClientHello in the order given here, which is what makes the
      // ssl_prefer_server_ciphers test meaningful.
      socket.setEnabledCipherSuites(offeredCipherSuites);
    }
    lastSocket = socket;
    return socket;
  }
}
