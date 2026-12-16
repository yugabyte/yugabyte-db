# Apply batching: what it keeps and what it changes

Companion to [yb-logical-replication-apply-batching.md](yb-logical-replication-apply-batching.md).
The question: with phases 1-3 on (buffered writes, many remote transactions per local
transaction at REPEATABLE READ, batched lookups), does everything that runs or is checked during
apply behave as under upstream PostgreSQL apply? Upstream commits one local transaction per remote
one, runs each change at READ COMMITTED with a new snapshot, and finds the row to change with a
dirty-snapshot index scan followed by a lock taken with the latest snapshot
(`RelationFindReplTupleByIndex`).

Code references are to `src/postgres/src/backend/replication/logical/worker.c` unless another file
is named; line numbers are from the build the findings were made on.

## Reproductions and results

`src/postgres/src/test/subscription/t/yb.orig.234_apply_batch_semantics.pl`, PostgreSQL 18devel
publisher, one-node release-build subscriber, auto-analyze off (see
[Batch size](#found-on-the-way-batch-size-under-a-live-publisher)). Plain assertions are behavior
batching keeps. `TODO` blocks assert upstream behavior, a result or the absence of a worker
restart: with grouping on (`yb_subscription_apply_batch_max_txns = 20`) each case fails at least one
of them, and with `yb_subscription_apply_batch_max_txns = 1` (phase 1 only) all pass, so each
divergence below comes from grouping. Run it with `YB_TAP_BATCH_MAX_TXNS=1` for the control.
The table is the run that found them; findings 1 and 2 are fixed since, and 234 now asserts the
fixed behavior.

| Case | Grouped | `max_txns = 1` |
|---|---|---|
| Unique value freed and reused, swap through a third value, across transactions | as upstream | as upstream |
| Trigger on A writes a row of B between two batched lookups of B | as upstream, index consistent | as upstream |
| TRUNCATE between earlier and later transactions' rows | as upstream | as upstream |
| UPDATE and DELETE of rows a local session inserted after the batch's read point, batch already read that tablet | **both skipped silently** (with and without phase 3) | applied |
| Same, tablet first read after the insert | "Restart read required", batch retried, then applied | applied |
| Deferred FK with RI triggers `ENABLE ALWAYS`, child before parent in the next transaction | **passes** | violation reported, apply stops |
| `now()` default in 10 remote transactions | 1 value | 10 values |
| `SET LOCAL` in a trigger | **visible in the next remote transaction** | gone |
| Trigger reads a row a local session committed during the batch | old value | new value |
| Local write to a replicated row, after the read point | batch fails, restart, warm-up: caught up 12-13 s after the write | 3.3 s, no restart |
| Same, local write to a subscriber-only column of that row | same: serialization failure | 3.8 s, no restart |

## Findings, most severe first

### 1. Wrong, silent: an UPDATE or DELETE misses a row a local session committed after the batch's read point

Fixed since for tables looked up by their primary key, and narrowed to one remote transaction for
the rest:

- Primary-key lookups: a buffered transaction locks, before it commits, the keys its lookups did not
  find (`yb_recheck_missed_lookups`). A re-read cannot work: a REPEATABLE READ transaction keeps its
  read time even after `YbResetTransactionReadPoint`, so it misses the row again. A lock on a key a
  local session wrote after the read point conflicts instead, the batch fails, and the one at a time
  retry finds the row and ends as upstream (`TestPgSubscriptionApplyBatching`).
- Any other lookup (no primary key, REPLICA IDENTITY FULL through another index) has no key to lock.
  A miss there ends the batch after its remote transaction, so the next one starts a local
  transaction at a new read point. The miss itself stands: the window is one remote transaction, as
  in phase 1, instead of the batch.

Conflict reporting is out of scope for this work.

A batch has one read point (`yb_start_buffered_xact`, worker.c:5229, sets REPEATABLE READ) and YB's
lookup takes no row lock (`executor/execReplication.c:176` skips `table_tuple_lock` for YB). A row a
local session inserted and committed after the read point is not seen by later lookups in the
batch. Upstream sees it.

If the table's UPDATE or DELETE reads the local row (secondary index, old-row trigger, check
constraint, stored generated column, unsupplied NOT NULL column; `YbApplyCanSkipLocalFetch`,
worker.c:5193), the change is skipped as "did not find row" (DEBUG1, worker.c:2308, :2451) and
nothing is written, so there is no write conflict and no retry: the subscriber keeps the local row
where upstream updates or deletes it. Phase 3 does not change this; the absent key is cached as
absent at the same read point.

Whether it is silent depends on YB's read restart, measured in 234: if the batch's first read from
that tablet comes after the insert, the read fails with "Restart read required" (even 11 s after
the insert, so not the clock-skew window), the batch is retried one transaction at a time and the
result matches upstream. If the batch has already read the tablet, as any earlier change to the same
table in the batch does, the read returns the old state without error. A plain session at REPEATABLE
READ gets the old state without error in both cases, so the restart is particular to the apply path;
its cause was not traced.

Phase 1 has the same gap for the length of one remote transaction; grouping widens it to the batch's
age, 1-2 s at the target size. It is outside the design center (local sessions do not write the rows
apply writes), but it is the one case found where batching silently ends with a different result
instead of a retry. A row mark on the lookup would not help: there is no row to lock.

CDR does not cover it. This branch only stamps the source time (`ysql_enable_cdr_metadata`); the
detection stack (D57225-D57233) detects in DocDB at write time, and this case never writes:
`update_missing` and `delete_missing` stop at the failed lookup in the apply worker. Under last
writer wins, skipping is right when the local insert is newer than the remote commit, as in 234's
backlog, but only by accident and unreported. It is wrong when the remote transaction committed after
the local insert yet still joined the open batch, which batches of 1-2 s make common: the remote
change should win and is dropped.

Requirement: a lookup that finds no row must be reported as an `update_missing` or `delete_missing`
conflict and logged at LOG, as PostgreSQL 18 does (`ReportApplyConflict`), not left at DEBUG1
(worker.c:2308, :2451, :2677). Nothing reports these on this branch or in the CDR stack. In a batch
the report needs one more step: the lookup ran at a read point up to the batch's age old, so before
a missing row is reported or resolved it has to be confirmed at a fresh read point. Otherwise the
log claims a missing row that exists, and a resolver acts on that. A row found at the fresh read
point is not `*_missing` at all. It is an `update_origin_differs`/`delete_origin_differs` against a
local write, decided by last writer wins, so the batch has to fail and re-apply the change on the
one-at-a-time path.

Fix options were: treat "did not find row" in a buffered transaction as a batch failure, so the
change is re-applied on the one-at-a-time path (expensive where rows are legitimately missing, which
upstream tolerates); or record not-found keys and check them before the batch commits, failing the
batch if one now exists. The second is what is done, by locking rather than re-reading, as above.

### 2. Wrong, narrow: deferred foreign keys enabled ALWAYS are checked once per batch

Fixed since by default: a remote transaction that leaves deferred trigger events pending ends its
batch, so they fire at its own commit, as below. `yb_subscription_apply_batch_defer_checks = on` keeps
them to the batch's commit instead (`TestPgSubscriptionApplyBatchLookups` and
`TestPgSubscriptionApplyBatchDeferChecks`).

YB rejects `CREATE CONSTRAINT TRIGGER` (`parser/gram.y:6379`), so the only deferred triggers that
can fire in apply are a `DEFERRABLE INITIALLY DEFERRED` foreign key's RI triggers, after a superuser
has run `ALTER TABLE ... ENABLE ALWAYS TRIGGER "RI_ConstraintTrigger_..."` (`ENABLE ALWAYS TRIGGER
ALL` is not valid syntax). Deferred events fire at the local transaction's commit, which is the
batch's (`yb_close_batch`, worker.c:5357), so the check sees the state after the whole batch: a child
inserted in one remote transaction and its parent in the next pass, where upstream raises the
violation at the first one's commit and stops apply there. 234 shows both.

Fix: at a remote COMMIT with deferred trigger events pending, do not keep the batch open
(`yb_batch_add_xact`, worker.c:5331, returns false), so they fire at that transaction's commit. Free
for subscribers without such triggers. If YB adds `CREATE CONSTRAINT TRIGGER` (#1709), this stops
being narrow.

### 3. Changed: transaction-scoped state spans the batch

Up to `max_txns` remote transactions share one local transaction, and with it:

- `now()`, `transaction_timestamp()`, `current_timestamp`, in subscriber-only column defaults and in
  triggers: one value per batch, the batch's start, up to the batch's age earlier than the change.
  `clock_timestamp()` is unaffected. 232 relies on this to tell batches apart.
- `SET LOCAL` and `set_config(..., true)` in a trigger stay in effect for the rest of the batch. A
  trigger running `SET LOCAL session_replication_role = origin` (superuser) would make origin
  triggers and foreign keys fire for later remote transactions, and would break the phase 3 rule
  in 10, which assumes only `ALWAYS`/`REPLICA` triggers fire.
- The local transaction id (`pg_current_xact_id()`, audit rows keyed by it), transaction-level
  advisory locks (held for the whole batch), `ON COMMIT DELETE ROWS` temp tables.
- `NOTIFY` from triggers is delivered at the batch's commit, and identical channel and payload pairs
  are merged within a transaction (`commands/async.c:1016`), so a trigger that notifies once per
  remote transaction sends one notification per batch.

Acceptable if documented. `now()` could stay per remote transaction by resetting the transaction
start timestamp at each remote BEGIN inside a batch (a YB-only setter in `xact.c`); the rest is
inherent in grouping.

### 4. Changed: triggers, and foreign keys enabled ALWAYS, read at the batch's read point

A trigger's queries see the publisher's changes applied so far in the batch (pggate flushes the
buffer before any read) but no local commit after the batch's read point: 234's trigger read the
old value of a row a local session had changed. Upstream reads the latest commit for each change.
An RI check enabled `ALWAYS` likewise misses a parent committed locally after the read point and
raises a violation upstream would not. This is open decision 2 in the design doc; acceptable if
documented. The first remote transaction after a worker starts runs unbuffered at the session
default (READ COMMITTED in release), so a trigger's view also depends on where its transaction falls
after a restart.

### 5. Changed, cost: local writers to rows a batch writes

A local commit to a row after the batch's read point fails the batch's write to it ("could not
serialize access due to concurrent update"), where upstream's write lands after the local one. The
batch rolls back, the worker restarts, re-applies one transaction at a time, and ends with the
upstream result. That includes a local write to a subscriber-only column the publisher never sends,
so the conflict is per row, not per column. In 234 (`max_txns = 20`, 5 s
`wal_retrieve_retry_interval`) each such conflict delayed apply by about 9 s.

While a batch is open its provisional writes hold its rows: a local writer to one waits for the batch
to commit, or with fail-on-conflict one of the two aborts. The batch takes row locks in the
publisher's order across up to `max_txns` transactions, so a local transaction that takes two of the
same rows in the other order can deadlock with it, which costs the batch. Local DDL on a replicated
table waits for the batch's table locks.

### 6. Changed, cost: failure blast radius at 1-2 s and ~1000 transactions per batch

- A failed batch rolls back up to `max_txns` remote transactions. A real error is reported after two
  restarts and up to `max_txns - 1` one-at-a-time transactions; a transient one (5, or a tablet
  leader move) costs one restart and `max_txns` ungrouped transactions. At `max_txns = 1000` and the
  ungrouped rate measured on the bench (200-260 transactions/s) that is 4-5 s of warm-up plus 5 s
  per restart: 10-15 s per transient failure. A local writer that conflicts more often than that
  holds apply at the warm-up rate.
- The warm-up is `max_txns` long only because a failed batch could have held that many, so growing
  batches by raising `max_txns` raises every fallback's cost linearly. A same-node hint, the failed
  batch's real length kept in the worker's shared memory slot and ignored on another node, would
  bound the warm-up by the batch that failed.
- A failure that only happens in batch mode (anything in 2-4 that raises) repeats every batch; apply
  advances at the warm-up rate.
- Non-transactional side effects of triggers (dblink, external calls, `nextval`) of the successful
  transactions of a failed batch happen again on the retry; upstream repeats only the failing
  transaction's. Sequences get gaps, not duplicates.

### 7. Correct: foreign keys are not checked by apply, and the FK paths stay inert

The worker sets `session_replication_role = replica` (worker.c:4452). RI triggers are internal
triggers with `tgenabled = 'O'`, which `TriggerEnabled` skips before YB would queue an FK reference
intent (`commands/trigger.c:6565`, then `:6744`), so no FK read is queued, deferred or not.
INSERTs into a referenced table still add their `ybctid` to pggate's FK reference cache
(`executor/ybModifyTable.c:473`) and DELETEs remove it (`:1101`); it lives for the local transaction,
so in a batch it is larger and still unused. Only RI triggers enabled `ALWAYS` are checked, and then
2 and 4 apply.

### 8. Correct: unique, primary key, check and NOT NULL constraints

- Check and NOT NULL constraints are evaluated by the executor before the write, synchronously, on
  the row being written (with phase 3, the merged cached row). Unique and primary keys are checked by
  DocDB when the buffered write is flushed.
- A violation in a buffered transaction or batch is not reported there: the worker rolls back and
  exits (`yb_exit_for_unbuffered_retry`), and its successors narrow it down until
  the failing transaction is applied unbuffered first, where the error carries the upstream context
  and finish LSN, so `disable_on_error`, `SKIP` and the error counters work as upstream. 232 tests a
  primary key violation in the middle of a batch; 234's deferred FK case showed the same path (the
  batched attempt failed when the parent was outside the batch, then the unbuffered retry reported
  the violation against the child's transaction).
- Same-key order across remote transactions in one batch is kept: pggate flushes and waits before a
  second write to a key already in its buffer, table and index rows alike
  (`yb/yql/pggate/pg_operation_buffer.cc:456-460`). The exception, an INSERT after a DELETE of the
  same key, becomes an UPSERT in the same flush (`ysql_optimize_index_row_rewrites`, `:334-357`),
  which is right because the key was just deleted. 234: a unique value freed and taken again, and a
  swap of two unique values through a third, each change its own transaction, apply as upstream.
- Exclusion constraints are not supported on YB tables, and `DEFERRABLE` primary keys and unique
  constraints are rejected (`parser/parse_utilcmd.c:1138-1146`), so there is no deferred uniqueness
  check for a batch to move.

### 9. Correct: row triggers fire at the same points

Each change is bracketed by `AfterTriggerBeginQuery` and `AfterTriggerEndQuery` (worker.c:724, :741),
so BEFORE and AFTER row triggers fire per change in upstream's order; apply fires no statement
triggers except TRUNCATE's, upstream or here. pggate flushes before any read, so a trigger sees the
batch's writes. A trigger's statements nest inside apply's buffering (`YBBeginOperationsBuffering`
counts, `utils/misc/pg_yb_utils.c:5319`) and do not end it. An `EXCEPTION` block opens a
subtransaction, which flushes and waits first (`access/transam/xact.c:5137`): slower, and an error
from an earlier buffered write surfaces there, outside the block, so the block cannot swallow it.

### 10. Correct: phase 3's run rules are sufficient for trigger writes

A cached row is stale only if something writes it between the run's read and its use:

- A change the run decoded: the run ends at any change to a key already in it, an INSERT and an
  UPDATE's new key included (worker.c:5754-5760).
- A trigger: a row trigger fires only for a change to its own table; a table with an `ALWAYS` or
  `REPLICA` trigger never enters `yb_prefetch_safe_rels` (`yb_prefetch_note_rel`, worker.c:5443),
  and a run stops at any table not in it. Deferred triggers fire at commit, after the cache is
  dropped; TRUNCATE ends a run. So a trigger on A that writes cached rows of B cannot run inside a
  run, whatever B is, and there is no need to stop at tables a trigger could reach (open decision
  6). 234 checks the A-writes-B case, including that the next lookup of B removes the right old
  index entry.
- RI cascades: triggers, covered above when enabled `ALWAYS`, inert otherwise.
- Rules: apply does not run the rewriter.
- Tuple routing: partitioned tables and partitions are not eligible (`yb_prefetch_table_eligible`,
  worker.c:5431).
- Local sessions: the cached read is at the read point the per-change lookup would use, so phase 3
  is equivalent to phase 2 here, finding 1 included (234 runs it both ways).

The rule assumes only `ALWAYS`/`REPLICA` triggers fire in apply; 3 has the one way to break that.

### 11. Correct: TRUNCATE, sequences, generated columns, defaults, partitions, REPLICA IDENTITY FULL, unchanged columns

- TRUNCATE inside a batch sends the buffered writes first (worker.c:2836), runs in the batch's
  transaction, removes the earlier remote transactions' uncommitted rows as upstream removes their
  committed ones, and closes the batch at its transaction's commit. 234 checks it with transactional
  DDL on (the release default).
- Sequences are not replicated; `nextval` in a subscriber-only default runs per row as before.
- Stored generated columns are computed from the row being written; the table reads its local row
  for UPDATE, as before.
- Volatile defaults other than those in 3 are evaluated per row.
- Partitioned tables: tuple routing is unchanged; they pass through phase 3 runs uncached.
- REPLICA IDENTITY FULL on the publisher: the lookup and the run both key on the old tuple's primary
  key columns (worker.c:5745). A subscriber table without a primary key is not eligible for phase 3
  and uses the scan.
- Unchanged (`'u'`) columns are filled from the row found at the batch's read point plus the batch's
  own writes, and are not written (`updatedCols`, worker.c:2162).

### Checked and safe: tablesync hand-off

A tablesync worker's catch-up rows are a local writer's. `process_syncing_tables_for_apply` waits for
SYNCDONE after setting CATCHUP (`tablesync.c:595`) and runs only between batches, so the next batch's
read point is after those commits. Since then the apply worker buffers nothing while any table is not
READY, so no batch is open while a tablesync worker runs at all.

## Found on the way: batch size under a live publisher

Two things close batches long before the caps, which matters for growing them to 1-2 s and ~1000
transactions:

- **Keepalives** (fixed since: a batch now closes only at a keepalive that asks for a reply; 234
  asserts the live-publisher case). A PostgreSQL walsender sends a keepalive every time it catches up with the
  publisher's WAL while the subscriber has not confirmed everything sent (`walsender.c:1948`). That
  keepalive has `requestReply = 0`, which does not set `waiting_for_ping_response`, so it repeats
  after every commit the walsender catches up on, and during a batch nothing is confirmed. The
  subscriber closes its batch at each keepalive between remote transactions (worker.c, the
  `c == 'k'` branch of `LogicalRepApplyLoop`). 234's last section: 10 single-row transactions
  committed while the subscriber was busy landed in 10 local transactions, where the same 10 sent
  from a backlog shared one. Batches form only once
  the walsender stops catching up, i.e. under a backlog deeper than the socket buffers, which is how
  the bench builds its drains. Since feedback during an open batch already reports only the last
  local commit, a keepalive without `requestReply` could leave the batch open and be answered with
  that position; only one that asks for a reply, or the YB safe-time advance, needs the batch
  closed.
- **Catalog version bumps** (fixed since: a batch closes only at a breaking change, which
  ANALYZE is not). A batch closes when the shared catalog version moves
  (`yb_batch_takes_xact`, worker.c:5305). yugabyted turns on `ysql_enable_auto_analyze`, and each
  auto-ANALYZE of a table in the database bumps its catalog version: in the first 234 run that was
  every 10-20 s in the test database. Under write load on many replicated tables that bounds batch
  age. Comparing the version only when the batch's relations' cache entries were invalidated, or
  excluding ANALYZE's non-breaking bumps, would avoid it.
