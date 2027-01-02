# Site-derived YSQL transaction tests, group C: FK cache, ON CONFLICT, partitions, table/advisory
# locks and pg_locks (L-14..L-27). Each case was derived from a code site (the branch it must
# reach and the rule it checks are in its 'case:' / 'checks:' lines) and was validated on
# PostgreSQL 17 first; source C-06.spec. The expected output records today's YB behaviour,
# including known failures and deviations, which are marked with 'YB:' comments.
#
# Group C, spec 06: table and advisory locks across nodes (L-21-4, L-22-9).
# On YB run with --yb-host-port-list=127.0.0.1:5433,127.0.0.1:5433,127.0.0.2:5433
# (yb_txn_site_multinode_schedule)
# so that session a is on node 1 and session b on node 2. On PostgreSQL both
# sessions are on the one server.

setup
{
  DROP TABLE IF EXISTS t CASCADE;
  CREATE TABLE t (k int PRIMARY KEY, v int);
  INSERT INTO t VALUES (1, 1);
}

teardown
{
  DROP TABLE IF EXISTS t CASCADE;
}

session a
setup          { SET statement_timeout = '40s'; }
step a_begin   { BEGIN; }
step a_lt      { LOCK TABLE t IN ACCESS EXCLUSIVE MODE; }
step a_adv     { SELECT pg_advisory_lock(1); }
step a_c       { COMMIT; }
step a_unall   { SELECT pg_advisory_unlock_all(); }

session b
setup          { SET statement_timeout = '40s'; }
step b_ins     { INSERT INTO t VALUES (2, 2); }
step b_adv     { SELECT pg_advisory_lock(1); }
step b_unall   { SELECT pg_advisory_unlock_all(); }
step b_node    { SELECT host(inet_server_addr()) AS b_node; }
step b_t       { SELECT * FROM t ORDER BY k; }

# case: id=L-21-4 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: node=other-node (b on 127.0.0.2)
# checks: LCK-5  expect: the other node's DML waits for our ACCESS EXCLUSIVE lock
permutation b_node a_begin a_lt b_ins a_c b_t

# case: id=L-22-9 kind=22 other=P5 own=O0 timing=T3 level=RC shape=S1
# settings: node=other-node (b on 127.0.0.2)
# checks: LCK-7  expect: the other node's pg_advisory_lock(1) waits
permutation a_adv b_adv a_unall b_unall
