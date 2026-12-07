// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import com.google.common.annotations.VisibleForTesting;
import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import io.jsonwebtoken.Claims;
import io.jsonwebtoken.JwsHeader;
import io.jsonwebtoken.Jwts;
import io.jsonwebtoken.SignatureAlgorithm;
import io.jsonwebtoken.SigningKeyResolver;
import java.security.Key;
import java.time.Duration;
import java.util.Date;
import java.util.EnumSet;
import java.util.Optional;
import java.util.UUID;
import javax.inject.Inject;
import javax.inject.Singleton;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import play.libs.typedmap.TypedKey;
import play.mvc.Http.Request;
import play.mvc.Http.Status;

@Singleton
@Slf4j
public class JWTVerifier {
  public static final TypedKey<ClientType> CLIENT_TYPE_CLAIM = TypedKey.create("clientType");
  public static final TypedKey<UUID> CLIENT_ID_CLAIM = TypedKey.create("clientId");
  public static final TypedKey<UUID> USER_ID_CLAIM = TypedKey.create("userId");
  private final JWTKeyProvider keyProvider;
  private final RuntimeConfGetter confGetter;

  public enum ClientType {
    NODE_AGENT;

    public static Optional<ClientType> maybeResolve(String name) {
      return EnumSet.allOf(ClientType.class).stream()
          .filter(e -> e.name().equalsIgnoreCase(name))
          .findFirst();
    }
  }

  @Inject
  public JWTVerifier(JWTKeyProvider keyProvider, RuntimeConfGetter confGetter) {
    this.keyProvider = keyProvider;
    this.confGetter = confGetter;
  }

  // The parser checks exp only when it is present. Node agents issue 10-minute tokens with these
  // claims (node-agent util.GenerateJWT). exp - iat is capped by
  // yb.node_agent.server.max_token_lifetime, not yb.node_agent.client.token_lifetime, which sets
  // the lifetime of the tokens YBA sends to node agents. exp - now is capped too, because iat comes
  // from the token and the parser does not check it: a future iat would otherwise keep a token
  // usable past the cap.
  private void validateClaims(Claims claims) {
    Date issuedAt = claims.getIssuedAt();
    Date expiration = claims.getExpiration();
    Duration maxLifetime = confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerMaxTokenLifetime);
    if (issuedAt == null
        || expiration == null
        || expiration.getTime() - issuedAt.getTime() > maxLifetime.toMillis()
        || expiration.getTime() - System.currentTimeMillis() > maxLifetime.toMillis()
        || !NodeAgentClient.YBA_TOKEN_ISSUER.equals(claims.getIssuer())) {
      log.error("Token claims are missing or invalid");
      throw new PlatformServiceException(Status.UNAUTHORIZED, "Invalid token");
    }
  }

  private SigningKeyResolver getSigningKeyResolver(Request request, String jwt) {
    return new SigningKeyResolver() {
      @Override
      public Key resolveSigningKey(JwsHeader header, Claims claims) {
        SignatureAlgorithm algo = SignatureAlgorithm.forName(header.getAlgorithm());
        Optional<ClientType> clientTypeOp = ClientType.maybeResolve((String) claims.getSubject());
        if (!clientTypeOp.isPresent()) {
          log.error("Client type is not set");
          throw new PlatformServiceException(Status.UNAUTHORIZED, "Invalid token");
        }
        String clientId = (String) claims.get(CLIENT_ID_CLAIM.toString());
        if (StringUtils.isBlank(clientId)) {
          log.error("Client ID is not set");
          throw new PlatformServiceException(Status.UNAUTHORIZED, "Invalid token");
        }
        UUID clientUuid = UUID.fromString(clientId);
        log.trace(
            "Getting JWT provider key for client type {} and client ID {}",
            clientTypeOp.get(),
            clientUuid);
        Key key = keyProvider.getKey(algo, clientTypeOp.get(), clientUuid, claims);
        if (key == null) {
          log.error("Error in getting for claims");
          throw new PlatformServiceException(Status.UNAUTHORIZED, "Invalid token");
        }
        // The signature is not verified yet, so the client details are stored only by verify.
        return key;
      }

      @Override
      public Key resolveSigningKey(JwsHeader header, String plaintext) {
        throw new UnsupportedOperationException();
      }
    };
  }

  @VisibleForTesting
  public UUID verify(Request request, String header) {
    Optional<String> authTokenOp = request.header(header);
    if (authTokenOp.isPresent()) {
      try {
        String jwt = authTokenOp.get();
        Claims claims =
            Jwts.parserBuilder()
                .setSigningKeyResolver(getSigningKeyResolver(request, jwt))
                .build()
                .parseClaimsJws(jwt)
                .getBody();
        validateClaims(claims);
        // Store the client details only for a verified token. The signing key resolver checked
        // that both are present and valid.
        RequestContext.put(
            CLIENT_TYPE_CLAIM, ClientType.maybeResolve(claims.getSubject()).orElseThrow());
        RequestContext.put(
            CLIENT_ID_CLAIM, UUID.fromString((String) claims.get(CLIENT_ID_CLAIM.toString())));
        String userId = (String) claims.get(USER_ID_CLAIM.toString());
        if (StringUtils.isNotBlank(userId)) {
          UUID userUuid = UUID.fromString(userId);
          RequestContext.put(USER_ID_CLAIM, userUuid);
          return userUuid;
        }
      } catch (PlatformServiceException e) {
        throw e;
      } catch (RuntimeException e) {
        log.error("Fail to authenticate", e);
        throw new PlatformServiceException(Status.UNAUTHORIZED, "Invalid token");
      }
    }
    return null;
  }
}
