-- yb_get_current_transaction_priority() returns the priority of the session's distributed
-- transaction, or 0 if one hasn't started. A started transaction has the highest priority.

CREATE TABLE test (k INT PRIMARY KEY, v INT);
INSERT INTO test VALUES (1, 1);

-- (1) The priority is 0 until a distributed transaction starts.
BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ;
SELECT yb_get_current_transaction_priority();
SELECT * FROM test; -- a read doesn't start a distributed transaction
SELECT yb_get_current_transaction_priority();
INSERT INTO test VALUES (2, 2); -- starts a distributed transaction
SELECT yb_get_current_transaction_priority();
COMMIT;

BEGIN TRANSACTION ISOLATION LEVEL SERIALIZABLE;
SELECT yb_get_current_transaction_priority();
SELECT * FROM test ORDER BY k; -- a read starts a distributed transaction in serializable isolation
SELECT yb_get_current_transaction_priority();
COMMIT;

-- (2) The priority is 0 outside a transaction block.
SELECT yb_get_current_transaction_priority();

-- (3) With debug_parallel_query on, the function still returns the transaction's
-- priority: it is PARALLEL RESTRICTED, so the leader runs it, not a parallel
-- worker, which does not have the priority.
BEGIN TRANSACTION ISOLATION LEVEL REPEATABLE READ;
INSERT INTO test VALUES (3, 3); -- starts a distributed transaction
SELECT yb_get_current_transaction_priority() AS leader_priority \gset
SET LOCAL debug_parallel_query = on;
EXPLAIN (COSTS OFF) SELECT yb_get_current_transaction_priority();
SELECT yb_get_current_transaction_priority()::text = :'leader_priority' AS same_priority;
COMMIT;
