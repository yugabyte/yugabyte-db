-- Update pg_partman to version 4.7.4-yb-1.1 if it is installed at 4.7.4-yb-1.0
DO $$
BEGIN
    IF EXISTS (SELECT 1 FROM pg_extension WHERE extname = 'pg_partman' AND extversion = '4.7.4-yb-1.0') THEN
        ALTER EXTENSION pg_partman UPDATE TO '4.7.4-yb-1.1';
    END IF;
END $$;
