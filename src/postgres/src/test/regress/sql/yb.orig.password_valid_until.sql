--
-- yb_password_validity Testsuite: duration-based password expiration.
--

-- Without a policy configured, VALID UNTIL behaves exactly as in PostgreSQL.
SHOW yb_password_validity;
CREATE ROLE regress_pw_nopolicy PASSWORD 'secret';
SELECT rolvaliduntil IS NULL AS unset
  FROM pg_authid WHERE rolname = 'regress_pw_nopolicy';

--
-- Vaildate that yb_password_validity can be set only in specific circumstances. per role,
--

-- A plain SET/RESET is rejected outright, even for a superuser.
SET yb_password_validity = 0; -- error: session-scoped
RESET yb_password_validity;   -- no-op: RESET re-applies the existing default
                              -- without going through this check

-- ALTER SYSTEM SET is a valid way to set password validity.
-- However, YB does not support this command yet.
ALTER SYSTEM SET yb_password_validity = '15d';
ALTER SYSTEM RESET yb_password_validity;

-- ALTER DATABASE ... SET is rejected: roles aren't database-scoped.
CREATE DATABASE regress_pw_testdb;
ALTER DATABASE regress_pw_testdb SET yb_password_validity = '10d';
DROP DATABASE regress_pw_testdb;

-- ALTER ROLE ... IN DATABASE ... SET is rejected for the same reason.
SELECT current_database() AS cur_db \gset
CREATE ROLE regress_pw_scope_role LOGIN PASSWORD 'secret';
ALTER ROLE regress_pw_scope_role IN DATABASE :cur_db SET yb_password_validity = '10d';

-- ALTER ROLE ... SET is rejected for a role that cannot log in
CREATE ROLE regress_pw_nologin NOLOGIN;
ALTER ROLE regress_pw_nologin SET yb_password_validity = '10d';
DROP ROLE regress_pw_nologin;

-- ALTER ROLE ... SET is accepted for a role that can log in. It applies the
-- next time that specific role connects -- not to the current session, and
-- not to any other role.
SELECT current_user AS cur_user \gset
ALTER ROLE :cur_user SET yb_password_validity = '20d';
ALTER ROLE regress_pw_scope_role SET yb_password_validity = '25d';
SHOW yb_password_validity;

\c - regress_pw_scope_role
SHOW yb_password_validity;

\c - :cur_user
SHOW yb_password_validity;

ALTER ROLE :cur_user RESET yb_password_validity;
ALTER ROLE regress_pw_scope_role RESET yb_password_validity;

-- yb_db_admin cannot set the GUC for its session either.
CREATE ROLE regress_pw_dbadmin LOGIN;
GRANT yb_db_admin TO regress_pw_dbadmin;
CREATE FUNCTION regress_pw_fn() RETURNS int LANGUAGE sql AS 'SELECT 1';
ALTER FUNCTION regress_pw_fn() OWNER TO regress_pw_dbadmin;
-- A superuser's per-role setting, which yb_db_admin overrides below.
ALTER ROLE regress_pw_scope_role SET yb_password_validity = '25d';
SET SESSION AUTHORIZATION regress_pw_dbadmin;
SET yb_password_validity = '30d'; -- error: session-scoped

-- yb_db_admin can manage another role's per-role password policy without
-- superuser or CREATEROLE.  The reuse settings use 0 because a non-zero value
-- is refused while yb_allow_prehashed_passwords is on (the default).
ALTER ROLE regress_pw_scope_role SET yb_password_validity = '30d';
ALTER ROLE regress_pw_scope_role SET yb_password_reuse_history = 0;
ALTER ROLE regress_pw_scope_role SET yb_password_reuse_interval = 0;
-- Parameter names match case-insensitively; the stored name is normalized.
ALTER ROLE regress_pw_scope_role SET "Yb_Password_Validity" = '30d';
SELECT unnest(setconfig) AS setting FROM pg_db_role_setting
  WHERE setrole = 'regress_pw_scope_role'::regrole ORDER BY 1;

-- And its own.
ALTER ROLE regress_pw_dbadmin SET yb_password_validity = '30d';
ALTER ROLE regress_pw_dbadmin RESET yb_password_validity;

-- The exception is for ALTER ROLE <role> SET only.
ALTER ROLE regress_pw_scope_role IN DATABASE :cur_db
  SET yb_password_validity = '30d'; -- error
ALTER ROLE regress_pw_scope_role IN DATABASE :cur_db
  SET "YB_PASSWORD_VALIDITY" = '30d'; -- error
ALTER FUNCTION regress_pw_fn() SET yb_password_validity = '30d'; -- error

-- Superuser targets and ALTER ROLE ALL SET remain superuser-only.
ALTER ROLE :cur_user SET yb_password_validity = '30d'; -- error
ALTER ROLE ALL SET yb_password_validity = '30d'; -- error

-- The exception covers only the per-role password policy settings.
ALTER ROLE regress_pw_scope_role SET yb_allow_prehashed_passwords = off; -- error
ALTER ROLE regress_pw_scope_role SET log_statement = 'all'; -- error

-- yb_db_admin is not left as superuser after the statement, whether it
-- succeeded or failed (a negative value fails validation inside it).
SELECT current_user, usesuper FROM pg_user WHERE usename = current_user;
ALTER ROLE regress_pw_scope_role SET yb_password_reuse_history = -1; -- error
SELECT current_user, usesuper FROM pg_user WHERE usename = current_user;
SET yb_password_validity = '30d'; -- error: still not superuser
RESET SESSION AUTHORIZATION;

-- The policy set by yb_db_admin is enforced when the role changes its own
-- password.
\c - regress_pw_scope_role
ALTER ROLE regress_pw_scope_role PASSWORD 'secret2';
\c - :cur_user
SELECT rolvaliduntil BETWEEN now() + interval '29 days'
                         AND now() + interval '31 days' AS expires_in_30_days
  FROM pg_roles WHERE rolname = 'regress_pw_scope_role';

SET SESSION AUTHORIZATION regress_pw_dbadmin;
ALTER ROLE regress_pw_scope_role RESET yb_password_validity;
ALTER ROLE regress_pw_scope_role RESET yb_password_reuse_history;
ALTER ROLE regress_pw_scope_role RESET yb_password_reuse_interval;
SELECT count(*) FROM pg_db_role_setting
  WHERE setrole = 'regress_pw_scope_role'::regrole;
RESET SESSION AUTHORIZATION;

-- Without yb_db_admin, the same role is refused.
REVOKE yb_db_admin FROM regress_pw_dbadmin;
SET SESSION AUTHORIZATION regress_pw_dbadmin;
ALTER ROLE regress_pw_scope_role SET yb_password_validity = '30d'; -- error
ALTER ROLE regress_pw_scope_role SET yb_password_reuse_history = 0; -- error
RESET SESSION AUTHORIZATION;
DROP FUNCTION regress_pw_fn();
DROP ROLE regress_pw_dbadmin;

-- ALTER ROLE ALL SET establishes a default for every role's future
-- sessions, including this one; reconnect to pick it up.
ALTER ROLE ALL SET yb_password_validity = '60d';
\c - regress_pw_scope_role
SHOW yb_password_validity;

\c - :cur_user
SHOW yb_password_validity;

-- ALTER ROLE <user> SET ... takes precedence over ALTER ROLE ALL SET ...
ALTER ROLE regress_pw_scope_role SET yb_password_validity = '70d';
ALTER ROLE ALL SET yb_password_validity = '80d';

\c - regress_pw_scope_role
SHOW yb_password_validity;

-- And when ALTER ROLE <user> SET ... is reset, password validity automatically
-- falls back to ALTER ROLE ALL SET ...
\c - :cur_user
ALTER ROLE regress_pw_scope_role RESET yb_password_validity;

\c - regress_pw_scope_role
SHOW yb_password_validity;

\c - :cur_user
DROP ROLE regress_pw_scope_role;

-- CREATE ROLE
CREATE ROLE regress_pw_create PASSWORD 'secret';
SELECT rolvaliduntil BETWEEN now() + interval '79 days'
                         AND now() + interval '81 days' AS expires_in_80_days
  FROM pg_authid WHERE rolname = 'regress_pw_create';

-- No password, so there is nothing to expire.
CREATE ROLE regress_pw_nopass;
SELECT rolvaliduntil IS NULL AS unset
  FROM pg_authid WHERE rolname = 'regress_pw_nopass';

-- An explicit VALID UNTIL wins over the policy.
CREATE ROLE regress_pw_explicit PASSWORD 'secret' VALID UNTIL 'infinity';
SELECT rolvaliduntil FROM pg_authid WHERE rolname = 'regress_pw_explicit';

-- An empty password is cleared, so again there is nothing to expire.
CREATE ROLE regress_pw_empty PASSWORD '';
SELECT rolpassword IS NULL AS no_password, rolvaliduntil IS NULL AS unset
  FROM pg_authid WHERE rolname = 'regress_pw_empty';

-- ALTER ROLE
ALTER ROLE ALL SET yb_password_validity = '90d';
\c -

-- Every password change re-stamps the expiration.
ALTER ROLE regress_pw_create PASSWORD 'secret2';
SELECT rolvaliduntil BETWEEN now() + interval '89 days'
                         AND now() + interval '91 days' AS expires_in_90_days
  FROM pg_authid WHERE rolname = 'regress_pw_create';

-- Including for a role whose expiration was previously set by hand.
ALTER ROLE regress_pw_explicit PASSWORD 'secret2';
SELECT rolvaliduntil BETWEEN now() + interval '89 days'
                         AND now() + interval '91 days' AS expires_in_90_days
  FROM pg_authid WHERE rolname = 'regress_pw_explicit';

-- An administrator can still override the expiration, with or without setting
-- a password in the same statement.
ALTER ROLE regress_pw_explicit VALID UNTIL 'infinity';
SELECT rolvaliduntil FROM pg_authid WHERE rolname = 'regress_pw_explicit';
ALTER ROLE regress_pw_explicit PASSWORD 'secret3' VALID UNTIL 'infinity';
SELECT rolvaliduntil FROM pg_authid WHERE rolname = 'regress_pw_explicit';

-- Removing the password leaves the expiration alone.
ALTER ROLE regress_pw_explicit PASSWORD NULL;
SELECT rolpassword IS NULL AS no_password, rolvaliduntil
  FROM pg_authid WHERE rolname = 'regress_pw_explicit';
ALTER ROLE regress_pw_create PASSWORD '';
SELECT rolpassword IS NULL AS no_password,
       rolvaliduntil BETWEEN now() + interval '89 days'
                         AND now() + interval '91 days' AS unchanged
  FROM pg_authid WHERE rolname = 'regress_pw_create';

-- A role changing its own password is subject to the policy.
ALTER ROLE ALL SET yb_password_validity = '30d';
\c -
CREATE ROLE regress_pw_self LOGIN PASSWORD 'secret';
SET SESSION AUTHORIZATION regress_pw_self;
SET yb_password_validity = 0; -- permission denied
ALTER DATABASE template1 SET yb_password_validity = '10d'; -- permission denied
ALTER ROLE regress_pw_self PASSWORD 'secret2';
RESET SESSION AUTHORIZATION;
SELECT rolvaliduntil BETWEEN now() + interval '29 days'
                         AND now() + interval '31 days' AS expires_in_30_days
  FROM pg_authid WHERE rolname = 'regress_pw_self';

-- A later global default does not replace the current setting.
ALTER ROLE ALL SET yb_password_validity = '90d';
SHOW yb_password_validity;
ALTER ROLE ALL RESET yb_password_validity;

-- A per-role default overrides the (now-unset) global default for that
-- role's own sessions, and requires a genuine reconnect to take effect --
-- SET SESSION AUTHORIZATION does not re-run this lookup.
ALTER ROLE regress_pw_self SET yb_password_validity = '10d';
\c - regress_pw_self
SHOW yb_password_validity;
ALTER ROLE regress_pw_self PASSWORD 'secret3';
\c - :cur_user
SELECT rolvaliduntil BETWEEN now() + interval '9 days'
                         AND now() + interval '11 days' AS expires_in_10_days
  FROM pg_authid WHERE rolname = 'regress_pw_self';

-- Bounds of the GUC.
ALTER ROLE ALL SET yb_password_validity = -1; -- fail

-- When the GUC is 0, VALID UNTIL is left alone (no restamp on password change).
SHOW yb_password_validity;
ALTER ROLE regress_pw_explicit PASSWORD 'secret4';
SELECT rolvaliduntil FROM pg_authid WHERE rolname = 'regress_pw_explicit';
CREATE ROLE regress_pw_zero PASSWORD 'secret' VALID UNTIL 'infinity';
SELECT rolvaliduntil FROM pg_authid WHERE rolname = 'regress_pw_zero';

DROP ROLE regress_pw_nopolicy, regress_pw_create, regress_pw_nopass,
          regress_pw_explicit, regress_pw_empty, regress_pw_self,
          regress_pw_zero;

--
-- A password set for another role gets that role's own policy: its ALTER ROLE
-- ... SET value, else ALTER ROLE ALL SET, else the configuration file or the
-- default (0 here), the order that role's login applies them in.
--

-- Resetting an expired account's password gives it the role's own period,
-- although this session has no policy.
SHOW yb_password_validity;
CREATE ROLE regress_pw_target LOGIN PASSWORD 'secret' VALID UNTIL '2020-01-01';
ALTER ROLE regress_pw_target SET yb_password_validity = '30d';
ALTER ROLE regress_pw_target PASSWORD 'secret2';
SELECT rolvaliduntil BETWEEN now() + interval '29 days'
                         AND now() + interval '31 days' AS expires_in_30_days
  FROM pg_authid WHERE rolname = 'regress_pw_target';

-- This session's own policy (20d) is not used for another role, including
-- one exempt with its own 0.
ALTER ROLE :cur_user SET yb_password_validity = '20d';
\c - :cur_user
SHOW yb_password_validity;
ALTER ROLE regress_pw_target PASSWORD 'secret3';
SELECT rolvaliduntil BETWEEN now() + interval '29 days'
                         AND now() + interval '31 days' AS expires_in_30_days
  FROM pg_authid WHERE rolname = 'regress_pw_target';
ALTER ROLE regress_pw_target SET yb_password_validity = 0;
ALTER ROLE regress_pw_target VALID UNTIL 'infinity';
ALTER ROLE regress_pw_target PASSWORD 'secret4';
SELECT rolvaliduntil FROM pg_authid WHERE rolname = 'regress_pw_target';

-- This session's policy (20d) is not used either when this session acts as
-- regress_pw_target through SET SESSION AUTHORIZATION or a SECURITY DEFINER
-- function: that policy was loaded for the role that logged in.
ALTER ROLE regress_pw_target SET yb_password_validity = '30d';
ALTER ROLE regress_pw_target VALID UNTIL 'infinity';
SET SESSION AUTHORIZATION regress_pw_target;
ALTER ROLE regress_pw_target PASSWORD 'secret4a';
RESET SESSION AUTHORIZATION;
SELECT rolvaliduntil BETWEEN now() + interval '29 days'
                         AND now() + interval '31 days' AS expires_in_30_days
  FROM pg_authid WHERE rolname = 'regress_pw_target';
CREATE FUNCTION regress_pw_change_password() RETURNS void
  LANGUAGE plpgsql SECURITY DEFINER
  AS $$ BEGIN ALTER ROLE regress_pw_target PASSWORD 'secret4b'; END $$;
ALTER FUNCTION regress_pw_change_password() OWNER TO regress_pw_target;
ALTER ROLE regress_pw_target VALID UNTIL 'infinity';
SELECT regress_pw_change_password();
SELECT rolvaliduntil BETWEEN now() + interval '29 days'
                         AND now() + interval '31 days' AS expires_in_30_days
  FROM pg_authid WHERE rolname = 'regress_pw_target';
DROP FUNCTION regress_pw_change_password();

-- A role without a policy of its own gets ALTER ROLE ALL SET, and so does a
-- new role.
ALTER ROLE regress_pw_target RESET yb_password_validity;
ALTER ROLE ALL SET yb_password_validity = '40d';
ALTER ROLE regress_pw_target PASSWORD 'secret5';
CREATE ROLE regress_pw_new PASSWORD 'secret';
SELECT rolname, rolvaliduntil BETWEEN now() + interval '39 days'
                                  AND now() + interval '41 days' AS expires_in_40_days
  FROM pg_authid WHERE rolname IN ('regress_pw_target', 'regress_pw_new')
  ORDER BY rolname;

-- Without ALTER ROLE ALL SET, both get the default, 0: nothing is stamped.
ALTER ROLE ALL RESET yb_password_validity;
ALTER ROLE regress_pw_target VALID UNTIL 'infinity';
ALTER ROLE regress_pw_target PASSWORD 'secret6';
CREATE ROLE regress_pw_new2 PASSWORD 'secret';
SELECT rolname, rolvaliduntil FROM pg_authid
  WHERE rolname IN ('regress_pw_target', 'regress_pw_new2') ORDER BY rolname;

ALTER ROLE :cur_user RESET yb_password_validity;
DROP ROLE regress_pw_target, regress_pw_new, regress_pw_new2;

-- A role changing its own password gets the value its login loaded, also
-- after its own setting changed in this session. One transaction keeps both
-- statements in one backend: through Connection Manager, a new backend would
-- load the new setting.
CREATE ROLE regress_pw_super SUPERUSER LOGIN;
ALTER ROLE regress_pw_super SET yb_password_validity = '10d';
\c - regress_pw_super
BEGIN;
ALTER ROLE regress_pw_super SET yb_password_validity = '25d';
ALTER ROLE regress_pw_super PASSWORD 'secret';
COMMIT;
\c - :cur_user
SELECT rolvaliduntil BETWEEN now() + interval '9 days'
                         AND now() + interval '11 days' AS expires_in_10_days
  FROM pg_authid WHERE rolname = 'regress_pw_super';
DROP ROLE regress_pw_super;
