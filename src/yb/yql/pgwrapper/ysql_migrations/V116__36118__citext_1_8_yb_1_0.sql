-- Update citext to version 1.8-yb-1.0 if it is installed at 1.8
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_extension WHERE extname = 'citext' AND extversion = '1.8') THEN
        ALTER EXTENSION citext UPDATE TO '1.8-yb-1.0';
    END IF;
END $$;
