# A foreign key check must not accept a key whose partition of the referenced
# table is pending detach. DETACH PARTITION CONCURRENTLY checks for referencing
# rows only before it marks the partition, so a row that passes afterwards is
# left without a referenced row once the detach finishes.
#
# 1-2. The partition is already pending when the insert starts, and the insert
#      prunes the partitions of another table at run time (GH #37983).
# 3-5. The partition becomes pending while the insert is running, after the
#      insert has already routed a key to it (GH #40391). The insert writes
#      into a partition of the referencing table, because the detach waits for
#      writers of the referencing table that the constraint was declared on.

setup
{
  CREATE TABLE customers (region text, id int, PRIMARY KEY (region, id))
    PARTITION BY LIST (region);
  CREATE TABLE customers_us PARTITION OF customers FOR VALUES IN ('us');
  CREATE TABLE customers_eu PARTITION OF customers FOR VALUES IN ('eu')
    PARTITION BY RANGE (id);
  CREATE TABLE customers_eu_1 PARTITION OF customers_eu
    FOR VALUES FROM (0) TO (100);
  CREATE TABLE customers_eu_2 PARTITION OF customers_eu
    FOR VALUES FROM (100) TO (200);
  INSERT INTO customers
    SELECT r, g FROM (VALUES ('us'), ('eu')) v(r), generate_series(1, 5) g;

  CREATE TABLE orders (id int PRIMARY KEY, region text, cust int,
                       FOREIGN KEY (region, cust) REFERENCES customers)
    PARTITION BY RANGE (id);
  CREATE TABLE orders_1 PARTITION OF orders FOR VALUES FROM (0) TO (1000);

  CREATE TABLE events (id int, ts timestamptz, region text, cust int)
    PARTITION BY RANGE (ts);
  CREATE TABLE events_old PARTITION OF events
    FOR VALUES FROM ('2000-01-01') TO ('2020-01-01');
  CREATE TABLE events_new PARTITION OF events
    FOR VALUES FROM ('2020-01-01') TO (MAXVALUE);
  INSERT INTO events VALUES (1, now(), 'eu', 1);
}

teardown
{
  DROP TABLE orders, customers, events;
  DROP TABLE IF EXISTS customers_eu, customers_eu_1;
}

session s1
setup					{ SET plan_cache_mode = force_generic_plan; }
step s1_prepare
{
  PREPARE ins(timestamptz) AS
    INSERT INTO orders SELECT id, region, cust FROM events WHERE ts > $1;
}
step s1_ins_stable
{
  INSERT INTO orders
    SELECT id, region, cust FROM events WHERE ts > now() - interval '1 hour';
}
step s1_ins_generic		{ EXECUTE ins('2020-01-01'); }
# Rows 2 and up are produced only after s3 releases the advisory lock.
step s1_ins_eu
{
  INSERT INTO orders_1
    SELECT g, 'eu', g FROM generate_series(1, 3) g
    WHERE g = 1 OR pg_advisory_xact_lock_shared(1) IS NOT NULL;
}
step s1_ins_us
{
  INSERT INTO orders_1
    SELECT g, 'us', g FROM generate_series(1, 3) g
    WHERE g = 1 OR pg_advisory_xact_lock_shared(1) IS NOT NULL;
}

session s2
step s2_detach
{
  ALTER TABLE customers DETACH PARTITION customers_eu CONCURRENTLY;
}
step s2_detach_leaf
{
  ALTER TABLE customers_eu DETACH PARTITION customers_eu_1 CONCURRENTLY;
}

session s3
step s3_lock			{ SELECT pg_advisory_lock(1); }
step s3_unlock			{ SELECT pg_advisory_unlock(1); }

# Keeps the detach waiting, with the partition pending.
session s4
step s4_begin			{ BEGIN; }
step s4_read			{ SELECT count(*) FROM customers; }
step s4_commit			{ COMMIT; }
step s4_pending
{
  SELECT inhrelid::regclass FROM pg_inherits WHERE inhdetachpending;
}
step s4_check
{
  SELECT id, region, cust,
         EXISTS (SELECT 1 FROM customers c
                 WHERE c.region = o.region AND c.id = o.cust) AS has_customer
    FROM orders o ORDER BY id;
}

# 1.
permutation s4_begin s4_read s2_detach s1_ins_stable s4_commit s4_check

# 2.
permutation s1_prepare s4_begin s4_read s2_detach s1_ins_generic s4_commit
    s4_check

# 3.
permutation s3_lock s1_ins_eu s2_detach s4_pending s3_unlock s4_check

# 4. The pending partition is the leaf's parent in 3 and the leaf itself here.
permutation s3_lock s1_ins_eu s2_detach_leaf s4_pending s3_unlock s4_check

# 5. Keys of the other partitions still pass.
permutation s3_lock s1_ins_us s2_detach s4_pending s3_unlock s4_check
