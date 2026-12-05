-- Gives the drain-guard runtime user access to the lock table only.
-- The drain_guard role is created by YBA before migrations run (see bootstrap.sql).
GRANT SELECT, INSERT, UPDATE, DELETE ON drain_lock TO drain_guard;
