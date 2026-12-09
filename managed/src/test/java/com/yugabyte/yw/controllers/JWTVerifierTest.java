// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static org.hamcrest.MatcherAssert.assertThat;
import static org.hamcrest.Matchers.containsString;
import static org.junit.Assert.assertNull;
import static org.junit.Assert.assertThrows;
import static org.mockito.ArgumentMatchers.any;
import static org.mockito.ArgumentMatchers.eq;
import static org.mockito.Mockito.lenient;
import static org.mockito.Mockito.never;
import static org.mockito.Mockito.times;
import static org.mockito.Mockito.verify;
import static org.mockito.Mockito.when;

import com.yugabyte.yw.common.NodeAgentClient;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.certmgmt.CertificateHelper;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.controllers.JWTVerifier.ClientType;
import com.yugabyte.yw.controllers.handlers.NodeAgentHandler;
import io.jsonwebtoken.Jwts;
import io.jsonwebtoken.SignatureAlgorithm;
import java.security.KeyPair;
import java.security.Security;
import java.time.Duration;
import java.time.Instant;
import java.util.Arrays;
import java.util.Date;
import java.util.UUID;
import org.bouncycastle.jcajce.provider.BouncyCastleFipsProvider;
import org.junit.Before;
import org.junit.Test;
import org.junit.runner.RunWith;
import org.mockito.Mock;
import org.mockito.junit.MockitoJUnitRunner;
import play.mvc.Http.Request;
import play.mvc.Http.RequestBuilder;

@RunWith(MockitoJUnitRunner.class)
public class JWTVerifierTest {
  @Mock private NodeAgentHandler handler;
  @Mock private JWTKeyProvider keyProvider;
  @Mock private RuntimeConfGetter confGetter;
  private static final Duration MAX_TOKEN_LIFETIME = Duration.ofMinutes(15);
  private JWTVerifier verfier;
  private KeyPair keyPair;

  @Before
  public void setup() throws Exception {
    // Install BC-FIPS the way MainModule does. Appending it instead leaves it behind SunEC for
    // the rest of the forked JVM, since MainModule's insert is a no-op once the name is taken.
    if (Security.getProvider(BouncyCastleFipsProvider.PROVIDER_NAME) == null) {
      Security.insertProviderAt(new BouncyCastleFipsProvider("C:HYBRID;ENABLE{All};"), 1);
    }
    // Not every test reaches the claims check.
    lenient()
        .when(confGetter.getGlobalConf(GlobalConfKeys.nodeAgentServerMaxTokenLifetime))
        .thenReturn(MAX_TOKEN_LIFETIME);
    verfier = new JWTVerifier(keyProvider, confGetter);
    RequestContext.clean(TokenAuthenticator.AUTH_KEYS);
    keyPair = CertificateHelper.getKeyPairObject();
  }

  @Test
  public void testAuthenticatorSuccess() {
    UUID nodeAgentUuid = UUID.randomUUID();
    UUID userUuid = UUID.randomUUID();
    String jwt =
        Jwts.builder()
            .setIssuer("https://www.yugabyte.com")
            .setSubject(ClientType.NODE_AGENT.name())
            .setIssuedAt(Date.from(Instant.now()))
            .setExpiration(Date.from(Instant.now().plusSeconds(600)))
            .claim(JWTVerifier.CLIENT_ID_CLAIM.toString(), nodeAgentUuid.toString())
            .claim(JWTVerifier.USER_ID_CLAIM.toString(), userUuid.toString())
            .signWith(keyPair.getPrivate(), SignatureAlgorithm.RS256)
            .compact();
    Request request = new RequestBuilder().header(TokenAuthenticator.API_JWT_HEADER, jwt).build();
    when(keyProvider.getKey(any(), eq(ClientType.NODE_AGENT), eq(nodeAgentUuid), any()))
        .thenReturn(keyPair.getPublic());
    verfier.verify(request, TokenAuthenticator.API_JWT_HEADER);
    verify(keyProvider, times(1))
        .getKey(any(), eq(ClientType.NODE_AGENT), eq(nodeAgentUuid), any());
  }

  @Test
  public void testAuthenticatorMissingNodeUuidFailure() {
    String jwt =
        Jwts.builder()
            .setIssuer("https://www.yugabyte.com")
            .setSubject(ClientType.NODE_AGENT.name())
            .setIssuedAt(Date.from(Instant.now()))
            .setExpiration(Date.from(Instant.now().plusSeconds(600)))
            .signWith(keyPair.getPrivate(), SignatureAlgorithm.RS256)
            .compact();
    Request request = new RequestBuilder().header(TokenAuthenticator.API_JWT_HEADER, jwt).build();
    Exception exception =
        assertThrows(
            PlatformServiceException.class,
            () -> verfier.verify(request, TokenAuthenticator.API_JWT_HEADER));
    assertThat(exception.getMessage(), containsString("Invalid token"));
    verify(keyProvider, never()).getKey(any(), any(), any(), any());
  }

  private String createToken(UUID nodeAgentUuid, String issuer, Date issuedAt, Date expiration) {
    return Jwts.builder()
        .setIssuer(issuer)
        .setSubject(ClientType.NODE_AGENT.name())
        .setIssuedAt(issuedAt)
        .setExpiration(expiration)
        .claim(JWTVerifier.CLIENT_ID_CLAIM.toString(), nodeAgentUuid.toString())
        .claim(JWTVerifier.USER_ID_CLAIM.toString(), UUID.randomUUID().toString())
        .signWith(keyPair.getPrivate(), SignatureAlgorithm.RS256)
        .compact();
  }

  @Test
  public void testAuthenticatorInvalidClaimsFailure() {
    UUID nodeAgentUuid = UUID.randomUUID();
    when(keyProvider.getKey(any(), eq(ClientType.NODE_AGENT), eq(nodeAgentUuid), any()))
        .thenReturn(keyPair.getPublic());
    Instant now = Instant.now();
    Date issuedAt = Date.from(now);
    Date expiration = Date.from(now.plusSeconds(600));
    for (String jwt :
        Arrays.asList(
            createToken(nodeAgentUuid, NodeAgentClient.YBA_TOKEN_ISSUER, null, expiration),
            createToken(nodeAgentUuid, NodeAgentClient.YBA_TOKEN_ISSUER, issuedAt, null),
            createToken(
                nodeAgentUuid,
                NodeAgentClient.YBA_TOKEN_ISSUER,
                issuedAt,
                Date.from(now.plus(MAX_TOKEN_LIFETIME).plusSeconds(1))),
            // Within the cap from iat, but iat is in the future, so exp - now is over it.
            createToken(
                nodeAgentUuid,
                NodeAgentClient.YBA_TOKEN_ISSUER,
                Date.from(now.plus(Duration.ofHours(1))),
                Date.from(now.plus(Duration.ofHours(1)).plusSeconds(600))),
            createToken(nodeAgentUuid, "https://example.com", issuedAt, expiration),
            createToken(nodeAgentUuid, null, issuedAt, expiration))) {
      Request request = new RequestBuilder().header(TokenAuthenticator.API_JWT_HEADER, jwt).build();
      Exception exception =
          assertThrows(
              PlatformServiceException.class,
              () -> verfier.verify(request, TokenAuthenticator.API_JWT_HEADER));
      assertThat(exception.getMessage(), containsString("Invalid token"));
    }
  }

  @Test
  public void testAuthenticatorWrongKeyFailure() throws Exception {
    KeyPair newKeyPair = CertificateHelper.getKeyPairObject();
    UUID nodeAgentUuid = UUID.randomUUID();
    UUID userUuid = UUID.randomUUID();
    // Return a different public key.
    String jwt =
        Jwts.builder()
            .setIssuer("https://www.yugabyte.com")
            .setSubject(ClientType.NODE_AGENT.name())
            .setIssuedAt(Date.from(Instant.now()))
            .setExpiration(Date.from(Instant.now().plusSeconds(600)))
            .claim(JWTVerifier.CLIENT_ID_CLAIM.toString(), nodeAgentUuid.toString())
            .claim(JWTVerifier.USER_ID_CLAIM.toString(), userUuid.toString())
            .signWith(newKeyPair.getPrivate(), SignatureAlgorithm.RS256)
            .compact();
    Request request = new RequestBuilder().header(TokenAuthenticator.API_JWT_HEADER, jwt).build();
    when(keyProvider.getKey(any(), eq(ClientType.NODE_AGENT), eq(nodeAgentUuid), any()))
        .thenReturn(keyPair.getPublic());
    Exception exception =
        assertThrows(
            PlatformServiceException.class,
            () -> verfier.verify(request, TokenAuthenticator.API_JWT_HEADER));
    assertThat(exception.getMessage(), containsString("Invalid token"));
    verify(keyProvider, times(1))
        .getKey(any(), eq(ClientType.NODE_AGENT), eq(nodeAgentUuid), any());
    // A token whose signature fails must not leave client details on the thread.
    assertNull(RequestContext.getIfPresent(JWTVerifier.CLIENT_TYPE_CLAIM));
    assertNull(RequestContext.getIfPresent(JWTVerifier.CLIENT_ID_CLAIM));
  }
}
