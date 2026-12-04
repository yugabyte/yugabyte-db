-- Run once by YBA as a superuser, before golang-migrate.
-- Not a migration: CREATE DATABASE cannot run inside the target database, and the
-- role's password must not be stored in migration files. YBA generates the password
-- and stores it in the drain-guard Secret.
--
-- The password is set with \set on stdin ahead of this file, never with -v on the command
-- line, where ps, /proc/<pid>/cmdline, command logs and, through pods/exec, the API
-- server's audit log would show it (see README.md):
--
--   \set dg_password '<generated-password>'
--   <this file>

CREATE DATABASE yb_drain_guard;
CREATE ROLE drain_guard WITH LOGIN PASSWORD :'dg_password';
GRANT CONNECT ON DATABASE yb_drain_guard TO drain_guard;
