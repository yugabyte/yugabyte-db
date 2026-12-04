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

package org.yb.util;

import java.nio.ByteOrder;
import java.util.Collections;
import java.util.List;
import java.util.UUID;
import org.yb.CommonTypes;

// Class to track common info provided by master or tablet server.
public class ServerInfo {
  private String uuid;
  private String host;
  private int port;
  // Note: Need not be set when there is no leader (eg., when all tablet servers are listed).
  private boolean isLeader;
  private String state;
  private CommonTypes.PeerRole peerRole;
  // Every host the server registered, broadcast addresses first, then private RPC addresses. Set
  // by ListTabletServersRequest; other callers report only host.
  private List<String> registeredHosts;

  public ServerInfo(String uuid, String host, int port, boolean isLeader, String state) {
    this(uuid, host, port, isLeader, state, null);
  }

  public ServerInfo(String uuid, String host, int port, boolean isLeader, String state,
                    CommonTypes.PeerRole peerRole) {
    this.uuid = uuid;
    this.host = host;
    this.port = port;
    this.isLeader = isLeader;
    this.state = state;
    this.peerRole = peerRole;
  }

  public String getHost() {
    return host;
  }

  public int getPort() {
    return port;
  }

  public String getUuid() {
    return uuid;
  }

  public boolean isLeader() {
    return isLeader;
  }

  public String getState() {
    return state;
  }

  public CommonTypes.PeerRole getPeerRole() {
    return peerRole;
  }

  // Returns every host the server registered, or only host when the caller did not set the list.
  public List<String> getRegisteredHosts() {
    if (registeredHosts != null) {
      return registeredHosts;
    }
    return host == null ? Collections.emptyList() : Collections.singletonList(host);
  }

  public void setRegisteredHosts(List<String> registeredHosts) {
    this.registeredHosts = registeredHosts;
  }

  // Converts a UUID to string in host byte-order, which is how UUIDs are shown in web server and
  // log.
  public static String UUIDToHostString(UUID uuid) {
    // Strip "-".
    String id = uuid.toString().replaceAll("\\-", "");
    if (ByteOrder.nativeOrder().equals(ByteOrder.BIG_ENDIAN)) {
      return id;
    }
    // Reverse byte-order if host is not in network (big-endian) order.
    StringBuilder sb = new StringBuilder(id.length());
    for (int pos = id.length() - 2; pos >= 0; pos -= 2) {
      sb.append(id.substring(pos, pos + 2));
    }
    return sb.toString();
  }

  @Override
  public String toString() {
    return "ServerInfo "
        + "for server="
        + uuid
        + " host="
        + host
        + ", port="
        + port
        + ", isLeader="
        + isLeader
        + ", state="
        + state
        + ", peerRole="
        + peerRole;
  }
}
