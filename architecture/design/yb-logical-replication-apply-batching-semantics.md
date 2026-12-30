# Apply batching: what it keeps and what it changes

Companion to [yb-logical-replication-apply-batching.md](yb-logical-replication-apply-batching.md).
The question: with batching on, does everything that runs or is checked during apply behave as
under upstream PostgreSQL apply? Upstream commits one local transaction per remote one, runs
each change at READ COMMITTED with a new snapshot, and finds the row to change with a
dirty-snapshot index scan followed by a lock taken with the latest snapshot
(`RelationFindReplTupleByIndex`). Phase 1 runs each remote transaction's local transaction at
REPEATABLE READ with buffered writes, except streamed and two-phase transactions, which run
unbuffered as without batching.
Phase 2 applies several remote transactions in one such local transaction.
Phase 3 reads the rows of a window of changes at once.

## Reproductions and results

`src/postgres/src/test/subscription/t/yb.orig.234_apply_batch_semantics.pl`, PostgreSQL 18devel
publisher, one-node release-build subscriber, auto-analyze off, measured on an earlier build of
batching. Plain assertions are behavior batching keeps.
`TODO` blocks assert upstream behavior: with grouping on (`yb_subscription_apply_batch_max_txns =
20`) each case fails at least one of them, and with `max_txns = 1` all pass, so each divergence
below comes from grouping.

| Case | Grouped | `max_txns = 1` |
|---|---|---|
| Unique value freed and reused, swap through a third value, across transactions | as upstream | as upstream |
| Trigger on A writes a row of B between two batched lookups of B | as upstream, index consistent | as upstream |
| TRUNCATE between earlier and later transactions' rows | as upstream | as upstream |
| UPDATE and DELETE of rows a local session inserted after the batch's read point, batch already read that tablet | **both skipped**, logged as `update_missing` and `delete_missing` | applied |
| Same, tablet first read after the insert, which committed more than `max_clock_skew_usec` (500 ms by default) after the read point | **both skipped**, logged the same way | applied |
| Same, insert committed within `max_clock_skew_usec` after the read point | "Restart read required", batch retried, then applied | applied |
| Deferred FK with RI triggers `ENABLE ALWAYS`, child before parent in the next transaction | passed (fixed since: the batch closes at pending deferred events) | violation reported, apply stops |
| `now()` default in 10 remote transactions | 1 value | 10 values |
| `SET LOCAL` in a trigger | **visible in the next remote transaction** | gone |
| Trigger reads a row a local session committed during the batch | old value | new value |
| Local write to a replicated row, after the read point | batch fails, restart, warm-up: caught up about 10 s after the write | 3.3 s, no restart |
| Same, local write to a subscriber-only column of that row | same: serialization failure | 3.8 s, no restart |

## Findings, most severe first

### Missed rows after the read point

An UPDATE or DELETE can miss a row a local session committed after the read point.

A buffered transaction has one read point (`yb_start_buffered_xact` sets REPEATABLE READ) and
YB's lookup takes no row lock (`RelationFindReplTupleByIndex` skips `table_tuple_lock` for YB). A
row a local session inserted and committed after the read point is not seen by the
transaction's lookups. An UPDATE or DELETE reads the local row first, so the change is skipped
as missing and nothing is written: there is no write conflict and no retry, and the subscriber
keeps the local row.

Upstream has the same race. Its lookup runs at READ COMMITTED with a fresh snapshot, so a local
insert committed just after the lookup is missed the same way; the window is the time between
one change's lookup and its write. Buffering widens it to the age of the remote transaction's
read point.
Grouping widens it to the batch's age, up to `yb_subscription_apply_batch_max_delay_ms` plus one
remote transaction.
Phase 3 reads a window's rows at the same read point, so it does not widen it further.

It is outside the design center (local sessions do not write the rows apply writes) and is
documented rather than fixed. A fix would lock each key a lookup missed before the local
transaction commits: the lock reads at the read point, where the row is absent, but DocDB checks
it against later commits to the key, so one there fails the transaction and the retry finds the
row. That needs a key, so it covers primary-key lookups only, and costs a locking read per miss.

YB's read restart prevents the miss only for an insert that commits within `max_clock_skew_usec`
(500 ms by default) after the read point, into a tablet the transaction first reads after that:
the insert could then have come before the read point on another node's clock, so the read fails
with "Restart read required" and the transaction is retried. After a later insert, or if the
transaction has already read the tablet, as any earlier change to the same table does, the read
returns the old state without error, and the change is logged as `update_missing` or
`delete_missing`, as upstream logs a row it does not find, though the row exists.

CDR does not cover it: detection in DocDB happens at write time, and this case never writes. A
resolver that acts on `*_missing` would have to confirm the row is missing at a fresh read point
first.

### Deferred foreign keys enabled ALWAYS

YB rejects `CREATE CONSTRAINT TRIGGER`, so the only deferred triggers that can fire in apply are a
`DEFERRABLE INITIALLY DEFERRED` foreign key's RI triggers, after a superuser has run `ALTER TABLE
... ENABLE ALWAYS TRIGGER "RI_ConstraintTrigger_..."`. Deferred events fire at the local
transaction's commit. In a batch that would check the state after the whole batch: a child
inserted in one remote transaction and its parent in the next would pass, where upstream raises
the violation at the first one's commit. So a remote COMMIT that leaves deferred trigger events
pending closes the batch (`yb_batch_add_xact`), and they fire at that transaction's commit, as
upstream. Free for subscribers without such triggers.

### Transaction-scoped state spans the batch

Up to `max_txns` remote transactions share one local transaction, and with it:

- `now()`, `transaction_timestamp()`, `current_timestamp`, in subscriber-only column defaults and
  in triggers: one value per batch, the batch's start. `clock_timestamp()` is unaffected.
- `SET LOCAL` and `set_config(..., true)` in a trigger stay in effect for the rest of the batch.
  A trigger running `SET LOCAL session_replication_role = origin` (superuser) would make origin
  triggers and foreign keys fire for later remote transactions.
- The local transaction id, transaction-level advisory locks (held for the whole batch), and
  `ON COMMIT DELETE ROWS` temp tables.
- `NOTIFY` from triggers is delivered at the batch's commit, and identical channel and payload
  pairs are merged within a transaction.

Acceptable if documented. `now()` could stay per remote transaction by resetting the transaction
start timestamp at each remote BEGIN inside a batch; the rest is inherent in grouping.

### Triggers, and foreign keys enabled ALWAYS, read at the read point

A trigger's queries see the publisher's changes applied so far (pggate flushes the buffer before
any read) but no local commit after the transaction's read point. Upstream reads the latest
commit for each change. An RI check enabled `ALWAYS` likewise misses a parent committed locally
after the read point and raises a violation upstream would not.
In a batch the read point is the batch's. The first remote transaction after a worker starts
runs unbuffered at the session default (READ COMMITTED if `yb_enable_read_committed_isolation` is
on, otherwise REPEATABLE READ), so a trigger's view also depends on where its transaction falls
after a restart.

### Local writers to rows apply writes

A local commit to a row after the read point fails the apply transaction's write to it ("could
not serialize access due to concurrent update"), where upstream's write lands after the local
one. That includes a local write to a subscriber-only column the publisher never sends, so the
conflict is per row, not per column. The worker restarts and applies the transaction again,
unbuffered, at a new read point. The failure is not counted in `apply_error_count` and
`disable_on_error` does not act on it, also for a transaction committed on its own (234,
`max_txns = 1`), since upstream would have raised no error.
In a batch the whole batch rolls back and is retried in growing batches from one transaction;
in 234 (`max_txns = 20`, 5 s `wal_retrieve_retry_interval`) each such conflict delayed apply by
about 10 s. While a batch is open its provisional writes hold its rows: a local writer to one
waits for the batch to commit, or with fail-on-conflict one of the two aborts. The batch takes
row locks in the publisher's order across up to `max_txns` transactions, so a local transaction
that takes two of the same rows in the other order can deadlock with it. Local DDL on a
replicated table waits for the batch's table locks.

### Failure blast radius

- A failed batch rolls back up to `max_txns` remote transactions. A real error is reported after
  about log2 of its position plus two restarts. A transient one (a local writer, a tablet leader
  move) costs one restart and a warm-up of batches from one transaction.
- A failure that only happens in batch mode repeats every batch; apply advances a few batches
  per restart.
- Non-transactional side effects of triggers (dblink, external calls, `nextval`) of the
  successful transactions of a failed batch happen again on the retry; upstream repeats only the
  failing transaction's. Sequences get gaps, not duplicates.

### Correct: foreign keys are not checked by apply

The worker sets `session_replication_role = replica`. RI triggers are internal triggers with
`tgenabled = 'O'`, which `TriggerEnabled` skips before YB would queue an FK reference intent, so
no FK read is queued, deferred or not. Only RI triggers enabled `ALWAYS` are checked.

### Correct: unique, primary key, check and NOT NULL constraints

- Check and NOT NULL constraints are evaluated by the executor before the write, on the row
  being written. Unique and primary keys are checked by DocDB when the buffered write is
  flushed, so a violation is raised at the transaction's COMMIT, with its error context.
- A violation in a batch is not reported there: the worker rolls back and exits
  (`yb_exit_for_unbuffered_retry`), and its successors narrow it down until the failing
  transaction is applied alone, where the error carries its own context and finish LSN, so
  `disable_on_error`, SKIP and the error counters work as upstream.
- Same-key order is kept: pggate flushes and waits before a second write to a key already in
  its buffer, table and index rows alike (`pg_operation_buffer.cc`). The exception, an INSERT
  after a DELETE of the same key, becomes an UPSERT in the same flush
  (`ysql_optimize_index_row_rewrites`), which is right because the key was just deleted.
- Exclusion constraints are not supported on YB tables, and `DEFERRABLE` primary keys and unique
  constraints are rejected, so there is no deferred uniqueness check to move.

### Correct: row triggers fire at the same points

Each change is bracketed by `AfterTriggerBeginQuery` and `AfterTriggerEndQuery`, so BEFORE and
AFTER row triggers fire per change in upstream's order. A trigger's statements nest inside
apply's buffering (`YBBeginOperationsBuffering` counts) and do not end it. An `EXCEPTION` block
opens a subtransaction, which flushes and waits first: slower, and an error from an earlier
buffered write surfaces there, outside the block, so the block cannot swallow it.

### Correct: phase 3's window rules are sufficient for trigger writes

A cached row is stale only if something writes it between the window's read and its use:

- A change the window decoded: the window ends at any change to a key already in it, an INSERT
  and an UPDATE's new key included.
- A trigger: a row trigger fires only for a change to its own table; a table with an `ALWAYS` or
  `REPLICA` trigger never enters `yb_prefetch_safe_rels` (`yb_prefetch_note_rel`), and a window
  ends at any table not in it. Deferred triggers fire at commit, after the cache is dropped;
  TRUNCATE ends a window. So a trigger on A that writes cached rows of B cannot run inside a
  window, whatever B is.
- RI cascades: triggers, covered above when enabled `ALWAYS`, inert otherwise.
- Rules: apply does not run the rewriter.
- Tuple routing: partitioned tables and partitions are not read through windows
  (`yb_prefetch_table_eligible`), and a change routed to a partition with an `ALWAYS` or
  `REPLICA` trigger closes the window (`yb_prefetch_note_partition`): the partitioned table's
  triggers, which a window checks, do not show the partition's.
- Local sessions: the window reads at the read point the per-change lookup would use, so phase 3
  is equivalent to phase 2 here, missed rows included.

The rule assumes only `ALWAYS` and `REPLICA` triggers fire in apply; `SET LOCAL
session_replication_role` in a trigger is the one way to break that.

### Correct: TRUNCATE, sequences, generated columns, defaults, unchanged columns

- TRUNCATE sends the buffered writes first, and the rest of its transaction is unbuffered.
  Inside a batch it runs in the batch's transaction, removes the earlier remote transactions'
  uncommitted rows as upstream removes their committed ones, and closes the batch at its
  transaction's commit.
- Sequences are not replicated; `nextval` in a subscriber-only default runs per row.
- Stored generated columns are computed from the row being written.
- Unchanged (`'u'`) columns are filled from the row found at the read point plus the
  transaction's own writes, and are not written.

### Checked and safe: tablesync hand-off

A tablesync worker's catch-up rows are a local writer's. `process_syncing_tables_for_apply`
waits for SYNCDONE after setting CATCHUP and runs only between batches, so the next batch's read
point is after those commits. No batch forms while any table is not READY, so no batch is open
while a tablesync worker runs at all.

## Batch size under a live publisher

- **Keepalives.** A PostgreSQL walsender sends a keepalive every time it catches up with the
  publisher's WAL while the subscriber has not confirmed everything sent, with `requestReply =
  0`, so during a batch one arrives after almost every commit. Only a keepalive that asks for a
  reply closes the batch; the others are answered with the last local commit.
- **Catalog version moves.** Any move of the shared catalog version closes the batch at the next
  BEGIN. yugabyted turns on `ysql_enable_auto_analyze`, and each auto-ANALYZE of a table in the
  database moves the version: in the first 234 run, every 10-20 s in the test database. That
  bounds batch age under write load on many replicated tables, at the cost of one local commit
  per ANALYZE.
