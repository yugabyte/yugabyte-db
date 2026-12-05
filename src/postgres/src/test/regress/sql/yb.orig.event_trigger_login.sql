--
-- Login event triggers: YB leaves pg_database.dathasloginevt set after the
-- last login event trigger is dropped, and logins keep working.
--
CREATE FUNCTION on_login_proc() RETURNS event_trigger LANGUAGE plpgsql AS $$
BEGIN
END;
$$;
CREATE EVENT TRIGGER on_login ON login EXECUTE FUNCTION on_login_proc();
DROP EVENT TRIGGER on_login;
\c
SELECT dathasloginevt FROM pg_database WHERE datname = current_database();

-- Cleanup
DROP FUNCTION on_login_proc();
