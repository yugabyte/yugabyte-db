-- Run once by YBA as a superuser, before golang-migrate.
-- Not a migration: CREATE DATABASE cannot run inside the target database, and the
-- role's password must not be stored in migration files. YBA generates the password
-- and stores it in the drain-guard Secret.
--
-- psql -v dg_password="'<generated-password>'" -f bootstrap.sql

CREATE DATABASE yb_drain_guard;
CREATE ROLE drain_guard WITH LOGIN PASSWORD :dg_password;
GRANT CONNECT ON DATABASE yb_drain_guard TO drain_guard;
