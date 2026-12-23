// Copyright (c) YugabyteDB, Inc.

package com.yugabyte.yw.controllers;

import static play.mvc.Http.Status.FORBIDDEN;
import static play.mvc.Http.Status.UNAUTHORIZED;

import com.google.common.cache.CacheBuilder;
import com.google.common.cache.CacheLoader;
import com.google.common.cache.LoadingCache;
import com.google.common.collect.ImmutableSet;
import com.google.inject.Inject;
import com.typesafe.config.Config;
import com.yugabyte.yw.common.PlatformServiceException;
import com.yugabyte.yw.common.config.GlobalConfKeys;
import com.yugabyte.yw.common.config.RuntimeConfGetter;
import com.yugabyte.yw.common.config.RuntimeConfigCache;
import com.yugabyte.yw.common.rbac.RoleBindingUtil;
import com.yugabyte.yw.common.user.UserService;
import com.yugabyte.yw.models.Customer;
import com.yugabyte.yw.models.NodeAgent;
import com.yugabyte.yw.models.Users;
import com.yugabyte.yw.models.extended.UserWithFeatures;
import com.yugabyte.yw.models.rbac.Role;
import com.yugabyte.yw.models.rbac.RoleBinding;
import com.yugabyte.yw.rbac.handlers.RequestPaths;
import java.time.Duration;
import java.util.Arrays;
import java.util.Collections;
import java.util.HashSet;
import java.util.Optional;
import java.util.Set;
import java.util.UUID;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.CompletionStage;
import java.util.concurrent.TimeUnit;
import java.util.regex.Matcher;
import java.util.regex.Pattern;
import lombok.extern.slf4j.Slf4j;
import org.apache.commons.lang3.StringUtils;
import org.pac4j.core.context.session.SessionStore;
import org.pac4j.core.profile.CommonProfile;
import org.pac4j.core.profile.ProfileManager;
import org.pac4j.play.PlayWebContext;
import play.libs.typedmap.TypedKey;
import play.mvc.Action;
import play.mvc.Http;
import play.mvc.Http.Cookie;
import play.mvc.Result;
import play.mvc.Results;

@Slf4j
public class TokenAuthenticator extends Action.Simple {
  public static final Set<String> READ_POST_ENDPOINTS =
      ImmutableSet.of(
          "/alerts/page",
          "/alerts/count",
          "/alert_templates",
          "/alert_configurations/page",
          "/alert_configurations/list",
          "/maintenance_windows/page",
          "/maintenance_windows/list",
          "/backups/page",
          "/restore/page",
          "/schedules/page",
          "/fetch_package",
          "/performance_recommendations/page",
          "/performance_recommendation_state_change/page",
          "/node_agents/page",
          "/login",
          "/api_token",
          "/job-schedules/page",
          "/job-instances/page");
  public static final String COOKIE_AUTH_TOKEN = "authToken";
  public static final String AUTH_TOKEN_HEADER = "X-AUTH-TOKEN";
  public static final String COOKIE_API_TOKEN = "apiToken";
  public static final String API_TOKEN_HEADER = "X-AUTH-YW-API-TOKEN";
  public static final String API_JWT_HEADER = "X-AUTH-YW-API-JWT";
  public static final String COOKIE_PLAY_SESSION = "PLAY_SESSION";

  public static final TypedKey<Customer> CUSTOMER = TypedKey.create("customer");

  public static final TypedKey<UserWithFeatures> USER = TypedKey.create("user");

  private static final Pattern CUSTOMER_URL_PATTERN = Pattern.compile("/customers/([^/]+)(/.*)?");

  // Node agent token claims. Removed before authenticating a request, since a caller that this
  // authenticator does not wrap (for example /register) can leave them on the worker thread.
  private static final Set<TypedKey<?>> JWT_KEYS =
      ImmutableSet.of(
          JWTVerifier.CLIENT_ID_CLAIM, JWTVerifier.USER_ID_CLAIM, JWTVerifier.CLIENT_TYPE_CLAIM);

  // Removed after every request. RequestContext is a ThreadLocal on a reused worker thread.
  static final Set<TypedKey<?>> AUTH_KEYS =
      ImmutableSet.<TypedKey<?>>builder().add(CUSTOMER, USER).addAll(JWT_KEYS).build();

  private final Config config;

  private final SessionStore sessionStore;

  private final UserService userService;

  private final RuntimeConfGetter confGetter;

  private final RuntimeConfigCache runtimeConfigCache;

  private final JWTVerifier jwtVerifier;

  private final RoleBindingUtil roleBindingUtil;

  private final LoadingCache<String, Optional<UUID>> authTokenCache =
      CacheBuilder.newBuilder()
          .maximumSize(10000)
          .expireAfterWrite(10, TimeUnit.MINUTES)
          .build(
              new CacheLoader<>() {
                public Optional<UUID> load(String token) {
                  Users user = Users.authWithToken(token, getAuthTokenExpiry());
                  return Optional.ofNullable(user != null ? user.getUuid() : null);
                }
              });

  private final LoadingCache<String, Optional<UUID>> apiTokenCache =
      CacheBuilder.newBuilder()
          .maximumSize(10000)
          .expireAfterWrite(10, TimeUnit.MINUTES)
          .build(
              new CacheLoader<>() {
                public Optional<UUID> load(String token) {
                  Users user = Users.authWithApiToken(token);
                  return Optional.ofNullable(user != null ? user.getUuid() : null);
                }
              });

  @Inject
  public TokenAuthenticator(
      Config config,
      SessionStore sessionStore,
      UserService userService,
      RuntimeConfGetter confGetter,
      RuntimeConfigCache runtimeConfigCache,
      JWTVerifier jwtVerifier,
      RoleBindingUtil roleBindingUtil) {
    this.config = config;
    this.sessionStore = sessionStore;
    this.userService = userService;
    this.confGetter = confGetter;
    this.runtimeConfigCache = runtimeConfigCache;
    this.jwtVerifier = jwtVerifier;
    this.roleBindingUtil = roleBindingUtil;
  }

  public Users getCurrentAuthenticatedUser(Http.Request request) {
    // Drop node agent claims that a caller not wrapped in this authenticator (for example
    // /register) may have left on this worker thread, so that they are not attributed to this
    // request. verify sets them again for a verified node agent token.
    RequestContext.clean(JWT_KEYS);
    String token;
    Users user = null;
    boolean useOAuth = confGetter.getGlobalConf(GlobalConfKeys.useOauth);
    boolean allowLocalLoginWithSso =
        confGetter.getGlobalConf(GlobalConfKeys.allowLocalLoginWithSso);
    Optional<Http.Cookie> cookieValue = request.getCookie(COOKIE_PLAY_SESSION);
    if (useOAuth) {
      final PlayWebContext context = new PlayWebContext(request);
      final ProfileManager profileManager = new ProfileManager(context, sessionStore);
      if (profileManager.isAuthenticated()) {
        CommonProfile profile = profileManager.getProfile(CommonProfile.class).get();
        String emailAttr = confGetter.getGlobalConf(GlobalConfKeys.oidcEmailAttribute);
        String email;
        if (emailAttr.equals("")) {
          email = profile.getEmail();
        } else {
          email = (String) profile.getAttribute(emailAttr);
        }
        if (email != null) {
          user = Users.getByEmail(email.toLowerCase());
        }
      }
      if (user == null) {
        // Defaulting to regular flow to support dual login.
        token = fetchToken(request, false /* isApiToken */);
        user = authWithToken(token, false);
        // Mirrors LoginHandler: only a local-account SuperAdmin may hold a session while local
        // login is restricted. Ordered cheapest-first so the role-binding lookup, which costs
        // several uncached queries, runs only when the flag and the account type both require it.
        if (user != null
            && !allowLocalLoginWithSso
            && !(RoleBindingUtil.isLocalAccount(user) && roleBindingUtil.isSuperAdmin(user))) {
          // Nulling rather than throwing lets the request reach the API-token branch below -- but
          // only when no PLAY_SESSION cookie is present, which line 179 enforces.
          user = null;
        }
      }
    } else {
      token = fetchToken(request, false /* isApiToken */);
      user = authWithToken(token, false);
    }
    if (user == null && !cookieValue.isPresent()) {
      token = fetchToken(request, true /* isApiToken */);
      if (token == null) {
        UUID userUuid = jwtVerifier.verify(request, API_JWT_HEADER);
        if (userUuid != null) {
          user = authorizeNodeAgentRequest(request, userUuid);
        }
      } else {
        user = authWithToken(token, true);
      }
    }
    return user;
  }

  // A verified node agent token names a user, but the token is signed with a key held on the DB
  // node. The user must be in the signing agent's customer. While
  // yb.node_agent.restrict_jwt_routes is on, the request is also limited to that agent's own
  // endpoints; when it is off, the token can call any API as its user.
  private Users authorizeNodeAgentRequest(Http.Request request, UUID userUuid) {
    UUID nodeAgentUuid = RequestContext.get(JWTVerifier.CLIENT_ID_CLAIM);
    NodeAgent nodeAgent =
        NodeAgent.maybeGet(nodeAgentUuid)
            .orElseThrow(() -> new PlatformServiceException(UNAUTHORIZED, "Invalid token"));
    if (confGetter.getGlobalConf(GlobalConfKeys.nodeAgentRestrictJwtRoutes)) {
      NodeAgentJwtAuthorizer.authorize(request, nodeAgent);
    }
    Users user = Users.get(userUuid);
    if (user == null || !nodeAgent.getCustomerUuid().equals(user.getCustomerUUID())) {
      log.warn("Rejected node agent {} token for user {}", nodeAgentUuid, userUuid);
      throw new PlatformServiceException(FORBIDDEN, "Forbidden");
    }
    log.info(
        "Node agent {} token request {} {} as user {}",
        nodeAgentUuid,
        request.method(),
        request.path(),
        userUuid);
    return user;
  }

  @Override
  public CompletionStage<Result> call(Http.Request request) {
    try {
      boolean useNewAuthz = runtimeConfigCache.getBoolean(GlobalConfKeys.useNewRbacAuthz.getKey());
      if (useNewAuthz) {
        return delegate.call(request);
      }
      String endPoint = "";
      String path = request.path();
      String requestType = request.method();
      // find() returns the first match, which is the route's own ":cUUID".
      Matcher matcher = CUSTOMER_URL_PATTERN.matcher(path);
      UUID custUUID = null;

      // Allow for disabling authentication on proxy endpoint so that
      // Prometheus can scrape database nodes.
      if (RequestPaths.isMetricsProxy(path)
          && !config.getBoolean("yb.security.enable_auth_for_proxy_metrics")) {
        return delegate.call(request);
      }

      if (matcher.find()) {
        custUUID = RequestPaths.parseUuid(matcher.group(1));
        if (custUUID == null) {
          return CompletableFuture.completedFuture(
              Results.unauthorized("Unable To Authenticate User"));
        }
        endPoint = ((endPoint = matcher.group(2)) != null) ? endPoint : "";
      }
      Customer cust;
      Users user = getCurrentAuthenticatedUser(request);

      if (user != null) {
        cust = Customer.get(user.getCustomerUUID());
      } else {
        return CompletableFuture.completedFuture(
            Results.unauthorized("Unable To Authenticate User"));
      }

      // Some authenticated calls don't actually need to be authenticated
      // (e.g. /metadata/column_types). Only check auth_token is valid in that case.
      if (cust != null && (custUUID == null || custUUID.equals(cust.getUuid()))) {
        if (!checkAccessLevel(endPoint, user, requestType, path)) {
          return CompletableFuture.completedFuture(Results.forbidden("User doesn't have access"));
        }
        RequestContext.put(CUSTOMER, cust);
        RequestContext.put(USER, userService.getUserWithFeatures(cust, user));
      } else {
        // Send Unauthorized Response if Authentication Fails.
        return CompletableFuture.completedFuture(
            Results.unauthorized("Unable To Authenticate User"));
      }
      return delegate.call(request);
    } finally {
      RequestContext.clean(AUTH_KEYS);
    }
  }

  public boolean checkAuthentication(Http.Request request, Set<Users.Role> roles) {
    Users user = getCurrentAuthenticatedUser(request);
    if (user != null) {
      boolean foundRole = false;
      boolean useNewAuthz = runtimeConfigCache.getBoolean(GlobalConfKeys.useNewRbacAuthz.getKey());
      if (!useNewAuthz) {
        if (roles.contains(user.getRole())) {
          // So we can audit any super admin actions.
          // If there is a use case also lookup customer and put it in context
          UserWithFeatures userWithFeatures = new UserWithFeatures().setUser(user);
          RequestContext.put(USER, userWithFeatures);
          foundRole = true;
        }
      } else {
        for (Users.Role usersRole : roles) {
          Role role = Role.get(user.getCustomerUUID(), usersRole.name());
          if (role != null && RoleBinding.checkUserHasRole(user.getUuid(), role.getRoleUUID())) {
            UserWithFeatures userWithFeatures = new UserWithFeatures().setUser(user);
            RequestContext.put(USER, userWithFeatures);
            foundRole = true;
          }
        }
      }
      return foundRole;
    }
    return false;
  }

  public boolean superAdminAuthentication(Http.Request request) {
    return checkAuthentication(
        request, new HashSet<>(Collections.singletonList(Users.Role.SuperAdmin)));
  }

  // Calls that require admin authentication should allow
  // both admins and super-admins.
  public boolean adminAuthentication(Http.Request request) {
    return checkAuthentication(
        request, new HashSet<>(Arrays.asList(Users.Role.Admin, Users.Role.SuperAdmin)));
  }

  public void adminOrThrow(Http.Request request) {
    if (!adminAuthentication(request)) {
      throw new PlatformServiceException(FORBIDDEN, "Only Admins can perform this operation.");
    }
  }

  // TODO: Consider changing to a method annotation
  public void superAdminOrThrow(Http.Request request) {
    if (!superAdminAuthentication(request)) {
      throw new PlatformServiceException(
          FORBIDDEN, "Only Super Admins can perform this operation.");
    }
  }

  private static String fetchToken(Http.Request request, boolean isApiToken) {
    String header, cookie;
    if (isApiToken) {
      header = API_TOKEN_HEADER;
      cookie = COOKIE_API_TOKEN;
    } else {
      header = AUTH_TOKEN_HEADER;
      cookie = COOKIE_AUTH_TOKEN;
    }
    Optional<String> headerValueOp = request.header(header);
    Optional<Http.Cookie> cookieValue = request.getCookie(cookie);

    if (headerValueOp.isPresent()) {
      return headerValueOp.get();
    }
    // If we are accessing authenticated pages, the auth token would be in the cookie
    return cookieValue.map(Cookie::value).orElse(null);
  }

  // Check role, and if the API call is accessible.
  private boolean checkAccessLevel(String endPoint, Users user, String requestType, String path) {
    // Users should be allowed to change their password.
    // Even admin users should not be allowed to change another
    // user's password.
    if (endPoint.endsWith("/change_password")) {
      UUID userUUID = UUID.fromString(endPoint.split("/")[2]);
      return userUUID.equals(user.getUuid());
    }

    if (endPoint.endsWith("/reset_password")) {
      return true;
    }

    if (requestType.equals("GET")
        && (endPoint.endsWith("/users/" + user.getUuid())
            || path.endsWith("/customers/" + user.getCustomerUUID()))) {
      return true;
    }

    // If the user is ConnectOnly, then don't get any further access
    if (user.getRole() == Users.Role.ConnectOnly) {
      return false;
    }

    // Allow only superadmins to change LDAP Group Mappings.
    if (endPoint.endsWith("/ldap_mappings") && requestType.equals("PUT")) {
      return user.getRole() == Users.Role.SuperAdmin;
    }

    // All users have access to get, metrics and setting an API token.
    if (requestType.equals("GET") || endPoint.equals("/metrics") || endPoint.equals("/api_token")) {
      return true;
    }
    // Also some read requests are using POST query, because of complex body.
    if (requestType.equals("POST") && READ_POST_ENDPOINTS.contains(endPoint)) {
      return true;
    }

    if (endPoint.endsWith("/update_profile")) return true;

    // If the user is readonly, then don't get any further access.
    if (user.getRole() == Users.Role.ReadOnly) {
      return false;
    }
    // All users other than read only get access to backup endpoints.
    if (endPoint.endsWith("/create_backup")
        || endPoint.endsWith("/multi_table_backup")
        || endPoint.endsWith("/restore")) {
      return true;
    }
    // Enable New backup and restore endPoints for backup admins.
    if (endPoint.contains("/backups")
        || endPoint.endsWith("create_backup_schedule")
        || endPoint.endsWith("create_backup_schedule_async")
        || endPoint.contains("/schedules")
        || endPoint.endsWith("/restore")
        || endPoint.endsWith("/restore/preflight")
        || endPoint.endsWith("/restore/advanced_restore_preflight")) {
      return true;
    }
    // If the user is backupAdmin, they don't get further access.
    return user.getRole() != Users.Role.BackupAdmin;
    // If the user has reached here, they have complete access.
  }

  private Duration getAuthTokenExpiry() {
    return config.getDuration("yb.authtoken.token_expiry");
  }

  private Users authWithToken(String token, boolean apiToken) {
    if (StringUtils.isEmpty(token)) {
      return null;
    }
    UUID userUuid = (apiToken ? apiTokenCache : authTokenCache).getUnchecked(token).orElse(null);
    if (userUuid == null) {
      return null;
    }
    return Users.get(userUuid);
  }
}
