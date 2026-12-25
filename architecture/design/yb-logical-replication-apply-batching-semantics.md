# Apply batching: what it keeps and what it changes

Companion to [yb-logical-replication-apply-batching.md](yb-logical-replication-apply-batching.md).
The question: with batching on, does everything that runs or is checked during apply behave as
under upstream PostgreSQL apply? Upstream commits one local transaction per remote one, runs
each change at READ COMMITTED with a new snapshot, and finds the row to change with a
dirty-snapshot index scan followed by a lock taken with the latest snapshot
(`RelationFindReplTupleByIndex`). Phase 1 runs each remote transaction's local transaction at
REPEATABLE READ with buffered writes.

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

It is outside the design center (local sessions do not write the rows apply writes) and is
documented rather than fixed. A fix would lock each key a lookup missed before the local
transaction commits: the lock reads at the read point, where the row is absent, but DocDB checks
it against later commits to the key, so one there fails the transaction and the retry finds the
row. That needs a key, so it covers primary-key lookups only, and costs a locking read per miss.

Whether a miss happens depends on YB's read restart: if the transaction's first read from that
tablet comes after the insert, the read fails with "Restart read required" and the transaction
is retried. If it has already read the tablet, as any earlier change to the same table does, the
read returns the old state without error, and the change is logged as `update_missing` or
`delete_missing`, as upstream logs a row it does not find, though the row exists.

CDR does not cover it: detection in DocDB happens at write time, and this case never writes. A
resolver that acts on `*_missing` would have to confirm the row is missing at a fresh read point
first.

### Triggers, and foreign keys enabled ALWAYS, read at the read point

A trigger's queries see the publisher's changes applied so far (pggate flushes the buffer before
any read) but no local commit after the transaction's read point. Upstream reads the latest
commit for each change. An RI check enabled `ALWAYS` likewise misses a parent committed locally
after the read point and raises a violation upstream would not.

### Local writers to rows apply writes

A local commit to a row after the read point fails the apply transaction's write to it ("could
not serialize access due to concurrent update"), where upstream's write lands after the local
one. That includes a local write to a subscriber-only column the publisher never sends, so the
conflict is per row, not per column. The worker restarts and applies the transaction again at a
new read point.

### Correct: foreign keys are not checked by apply

The worker sets `session_replication_role = replica`. RI triggers are internal triggers with
`tgenabled = 'O'`, which `TriggerEnabled` skips before YB would queue an FK reference intent, so
no FK read is queued, deferred or not. Only RI triggers enabled `ALWAYS` are checked.

### Correct: unique, primary key, check and NOT NULL constraints

- Check and NOT NULL constraints are evaluated by the executor before the write, on the row
  being written. Unique and primary keys are checked by DocDB when the buffered write is
  flushed, so a violation is raised at the transaction's COMMIT, with its error context.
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

### Correct: TRUNCATE, sequences, generated columns, defaults, unchanged columns

- TRUNCATE sends the buffered writes first, and the rest of its transaction is unbuffered.
- Sequences are not replicated; `nextval` in a subscriber-only default runs per row.
- Stored generated columns are computed from the row being written.
- Unchanged (`'u'`) columns are filled from the row found at the read point plus the
  transaction's own writes, and are not written.
