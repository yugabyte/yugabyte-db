# Batching in the logical replication apply worker

Status: implemented (phases 1 to 3). The [Results](#results) were measured on builds that
predate the origin-progress base this now sits on; the targets in [Measurement](#measurement)
stay provisional.

## Goal

Make a YugabyteDB subscriber apply changes faster by cutting the synchronous round trips the
apply worker makes per replicated change, without changing what a subscription guarantees:
transactions are applied in publisher commit order, exactly once, and an apply error names the
transaction that caused it.

Design center, agreed with the feature owner: local sessions may write to the replicated
tables, but almost never to the rows apply is writing. Out of scope: parallel apply workers,
the initial table copy, DDL replication.

## Where the time goes today

The apply worker never calls `YBBeginOperationsBuffering()`, so `PgSession::buffering_enabled_`
is false and every write op is its own `Perform` RPC that the worker waits for
(`PgSession::RunHelper::Apply`). A write waits for the Raft replication of its provisional
records, so each of these is a full round trip.

| Remote transaction | Sequential round trips today |
|---|---|
| W changes, primary key only, write-only path | W row writes + 1 origin progress write + 1 commit |
| one UPDATE, table with n secondary indexes | 1 row read + 1 row write + 2n index writes, then origin progress + commit |
| one DELETE, table with n secondary indexes | 1 row read + 1 row write + n index writes, then origin progress + commit |

Turning buffering on is not enough by itself. `begin_replication_step()` runs
`GetTransactionSnapshot()` for every change. With READ COMMITTED enabled (the release default)
that takes a new snapshot each time, and `YbResetTransactionReadPoint()` flushes the buffer and
waits before it does.

## Design

Three phases. Each one lands separately and is useful alone.

### Phase 1: buffer writes inside one remote transaction

The worker turns operation buffering on for the lifetime of its local transaction, and runs
that transaction at REPEATABLE READ, so there is one read point per transaction and
`begin_replication_step()` no longer flushes. Row writes, index writes and the origin progress
write then leave in one `Perform` (split every `ysql_session_max_batch_size` ops and pipelined, as
COPY does), followed by the commit: 2 round trips instead of W + 2.

Why REPEATABLE READ and not a new read point per change or per transaction: a new read point
requires the earlier writes to have completed, which is the wait being removed. It is also what
the worker already gets on any cluster without `yb_enable_read_committed_isolation`, debug
builds included, which is how the TAP suite has been running. The cost is that a local commit
to a row the transaction later writes is a serialization failure instead of a silent
overwrite; see [Failure](#failure-and-restart).

A TRUNCATE is DDL: the worker sends what is buffered before it and applies the rest of that
transaction unbuffered.

The isolation is set through `transaction_isolation` (as `SET TRANSACTION ISOLATION LEVEL`
would) right after the local transaction starts, before `maybe_reread_subscription()` reads the
catalog, so the GUC's check that no snapshot has been taken yet still applies.

Nothing is buffered while any table of the subscription is not READY; see
[Failure](#failure-and-restart).

Nothing else changes in this phase: one local transaction per remote transaction, same origin
progress, same feedback.

### Phase 2: group remote transactions into one local transaction

A batch is a run of consecutive remote transactions applied in one local transaction and
committed once.

**Bounds.** The batch is closed (committed) at a remote COMMIT when any of these holds:

- it holds `yb_subscription_apply_batch_max_txns` remote transactions (default 100);
- it has consumed `yb_subscription_apply_batch_max_bytes` of protocol data (default 4MB);
- it has been open for `yb_subscription_apply_batch_max_delay_ms` (default 100);
- the stream is idle: `walrcv_receive()` returned 0 and no remote transaction is open. A
  remote transaction that has joined the batch and is still arriving keeps it open until its
  COMMIT, however long the publisher takes, and the earlier ones keep their locks meanwhile;
- a keepalive that asks for a reply arrives outside a remote transaction. Other keepalives do
  not close it: a walsender sends one each time it catches up with its WAL while not everything
  it sent is confirmed, so from a live publisher they come between almost every pair of
  transactions, and closing at them kept batches at one transaction. Their reply confirms only
  what is committed locally (below);
- the next message is not one of BEGIN, COMMIT, INSERT, UPDATE, DELETE, RELATION, TYPE, ORIGIN
  or MESSAGE (stream and two-phase messages run exactly as today, on a closed batch);
- the remote transaction contained a TRUNCATE;
- the remote transaction left deferred trigger events pending, unless
  `yb_subscription_apply_batch_defer_checks` is on (see the
  [semantics write-up](yb-logical-replication-apply-batching-semantics.md), finding 2);
- a lookup in the batch missed a row that cannot be locked at commit
  ([Locking](#phase-3-batched-lookups));
- a breaking catalog change committed, or the subscription was invalidated, since the batch
  began;
- `subskiplsn` is set.

An ORIGIN message (sent after BEGIN by a cascading PostgreSQL publisher) does not close the
batch. Upstream's `apply_handle_origin` refuses one inside an open transaction, to catch ORIGIN
after the transaction's first write; inside a batch the open transaction holds only earlier
remote transactions, so the check is skipped while the current one has not run a step.

Tablesync workers buffer (phase 1) but do not group: one remote transaction per local commit,
so their catch-up target needs no check inside a batch.

There is no timer and no waiting for a batch to fill. A batch is what was already queued when
the previous one committed, so an idle or lightly loaded subscriber behaves as today and the
caps only bind under backlog. The byte and delay caps are checked at remote COMMIT, so one
large transaction can overshoot them; it cannot be split.

**No flush at remote commits; source times within a bounded spread.** Each `Perform` carries
`xrepl_source_write_ht`, the commit time current when it is sent, which DocDB stores on the
rows it writes when the tserver flag `ysql_enable_cdr_metadata` (preview, off by default) is on.
Inside a batch the worker does not flush at a remote COMMIT: the writes leave when pggate's
buffer fills, at a second write to a buffered row (a waited flush, which keeps same-row writes
in order) or at the batch's commit. So a row can be stamped with the commit time of a later
remote transaction in its batch, never an earlier one. A remote transaction joins the open
batch only if it committed within `yb_subscription_apply_batch_max_commit_spread_ms` (2 minutes,
also the maximum) of the batch's first, so a stamp is at most that much later than the row's
own commit. With CDR, last-writer-wins can then let a replicated change win over a local write
made up to that long after the change; `yb_subscription_apply_batch_max_txns = 1` gives exact
source times, at one local commit per remote transaction.

Two alternatives were measured on the RF3 bench subscriber. A waited flush at each remote
commit gives exact source times and about 1,200 small transactions/s, against 3,200 to 3,500
without it. Sending that flush without waiting, so that the next one overlaps it, lost
updates: commits failed with "Commit of transaction with running requests" and a `Perform` was
still outstanding when the worker exited, with `ysql_enable_write_pipelining` on or off. The
cause is not known. A source time on each write instead of each `Perform` would be exact and
fast, but needs a protocol change and a batcher that splits tablet RPCs by it. The shipped path
relies on pggate's buffer-full sends, which check the keys still in flight before sending
(`pg_operation_buffer.cc`); `TestPgSubscriptionApplyBatchStress` runs hot keys across batches on
three nodes, with write pipelining on and off.

On a HYBRID_TIME slot from a publisher with `ysql_yb_use_commit_time_ht_in_replication`, commit
times are hybrid times, about 4096 times larger than microseconds, so the commit spread check
closes batches that much sooner. That is safe (smaller batches), not intended.

**What is recorded.** At batch close (`yb_close_batch`), once, with the last remote
transaction's values: `clear_subscription_skip_lsn()` as upstream's commit path calls it,
`replorigin_xact_state.origin_lsn` (`end_lsn`) and `origin_timestamp`, and after the commit
`store_flush_position()`. The origin's pre-commit callback persists that position in the
batch's own local transaction, so a crash leaves either the whole batch with its position or
none of it. Remote commits inside the batch return before upstream sets the origin, so they
write nothing. Empty remote transactions inside a batch advance the recorded position too.
`ProcessSyncingRelations(end_lsn)` runs only between batches.

**Feedback.** Upstream `send_feedback()` reports the received position as written and flushed
when nothing is pending in `lsn_mapping`. That is safe only while everything received is either
committed or part of the one open transaction. With a batch open it would acknowledge remote
commits that are not committed here. So the echo is skipped while `yb_batch_xacts` is not zero,
as it already is for a YugabyteDB publisher, and the positions fall back to the last flushed
one: the last batch commit. Feedback goes out as without batching: when the stream is idle, in
reply to a keepalive, and between transactions while a backlog drains (see Feedback in
[yb-logical-replication.md](yb-logical-replication.md)); a batch commit sends none of its own. A
keepalive may advance `last_received` while a batch is open; that is safe because nothing
confirms it, and `ProcessSyncingRelations(last_received)` runs only once the batch has closed.

**Visibility.** A batch becomes visible atomically, so readers see a publisher-consistent
state at batch boundaries and never the states in between. Added delay for one transaction is
at most the time to apply the rest of its batch: zero when the stream is idle, bounded by the
delay cap plus one remote transaction under backlog. A consumer decoding the subscriber's own
changes sees one transaction per batch.

### Failure and restart

Buffered and pipelined writes report errors late: at a later flush, possibly while another
remote transaction is being dispatched. `apply_error_callback` would then name the wrong
change, and with grouping the wrong finish LSN, which is what `ALTER SUBSCRIPTION ... SKIP` and
the `disable_on_error` log line are used for.

So errors are only ever reported from an unbuffered attempt, and the worker narrows a failure
down in steps, with no stored state:

- **The first remote transaction after a worker starts is unbuffered**: today's path, the
  session's default isolation. A real conflict there fails with the upstream message and the
  right LSN, and `disable_on_error`, SKIP and the error statistics behave as today.
- **Then batches that start at one remote transaction and double** after each commit, up to
  `yb_subscription_apply_batch_max_txns`. A failed batch fails again in a batch at most half
  its size, so the failing transaction ends up first after a restart within about log2 of the
  batch size restarts, while a clean restart is back to full batches within a few hundred
  milliseconds. A serial warm-up of `max_txns` transactions, one round trip each, took minutes
  at 25 ms latency with 1,000-transaction batches.
- **Any ERROR in a buffered transaction or a batch** rolls the local transaction back, logs
  what will be retried (with the original message), and exits for a restart. It does not
  disable the subscription and is not counted as an apply error.

After a failed batch the origin's progress puts the worker at the batch's start, and its
transactions are retried in batches of 1, 2, 4 and so on; each failure halves at least the
batch the failing transaction is in, and once it is the first after a restart it is applied
unbuffered. So a real conflict at position p of a batch costs about log2(p) + 2 restarts
before it is reported. A transient error (serialization failure against a local writer,
tablet leader change) does not reproduce, and batching resumes. A large transaction is
unbuffered only when it is the first after a restart.

The warm-up needs no stored state, so it also holds when another node takes the subscription
over. The serial path also runs while `subskiplsn` is set.

Restart after a crash at any point is the existing mechanism at batch granularity: rows and
origin progress commit together, `replorigin_session_setup()` loads the last batch's position,
and START_REPLICATION begins past it.

**No buffering while a table syncs.** An apply worker that exits also stops its tablesync
workers (`yb_apply_worker_onexit`), and a copy that was interrupted is emptied and started again.
So `yb_can_buffer_xact()` buffers nothing while `table_states_not_ready` is not empty: no
buffered failure can then cost a copy, and the worker exits from an unbuffered transaction only
for a real error, as it would without batching. The apply worker refreshes that list before it
starts a tablesync worker and only between batches, so it is never empty while one can run. The
cost is no batching for the whole subscription while any table syncs, a REFRESH that adds one
table included; the drain after an initial copy batches once every table is READY. Restarting
the stream in-process after a buffered failure (end streaming, reconnect, resume from the
origin's progress), which keeps the worker and its tablesync workers, would lift this rule; it
is a planned follow-up.

What users see:

- A real conflict is reported, and `disable_on_error` acts, only after about log2(position) + 2
  restarts, `wal_retrieve_retry_interval` apart. With `max_txns` = 10000 that is about 15
  restarts.
- A buffered attempt's error is logged at LOG ("will apply ... again") and not counted in
  `apply_error_count`, whatever its cause, a lost publisher connection included.
- A conflict that `ReportApplyConflict` logs and counts inside a batch that later rolls back is
  logged and counted again on the retry.
- `maybe_reread_subscription()` runs when a local transaction starts, so SKIP, DISABLE and
  publication changes take effect at a batch boundary.
- Nothing is batched while any table of the subscription syncs, a REFRESH that adds one
  included.

Known cost: a failed batch costs up to about log2 of its size in worker restarts. A failure
that only occurs in batch mode repeats every batch; replication still advances, a few batches
per restart, and turning `yb_subscription_apply_buffer_writes` off stops it. The log line is the
signal.

### Where a read forces a flush

pggate flushes buffered writes before any read, and waits for them.

| Read | When | Verdict |
|---|---|---|
| Local row for UPDATE/DELETE | Identity is not the primary key, or there is no primary key | Stays. One round trip per change (the buffered writes ride along). |
| Local row for UPDATE/DELETE | Table has secondary indexes: old entries are keyed by old values | Stays in phases 1 and 2; batched by phase 3. |
| Local row for UPDATE | Key-changing update | Stays; rare. A blind delete plus insert would create a row PG skips. |
| Local row for UPDATE/DELETE | Old-row trigger, check constraint, stored generated column | Stays. |
| Local row for UPDATE | Unsupplied NOT NULL column (`ExecConstraints` checks the whole slot) | Avoidable by checking only supplied columns; separate small change. |
| Local row for UPDATE | `DEBUG1` enabled, for the missing-row report | Stays; debugging only. |
| Rows-affected for DELETE | `DEBUG1` enabled | Same. |
| Anything a trigger function runs | `ENABLE REPLICA` / `ALWAYS` triggers | Stays. Foreign keys are not checked by apply. |
| Catalog cache miss | New catalog snapshot | Rare after warm-up. |
| Same row written twice in one flush group | Buffer key conflict | Stays; needed for correctness. |

INSERT never reads: DocDB checks the primary key and unique indexes when it applies the write.

With these reads in place, phases 1 and 2 still take an indexed-table UPDATE from 2 + 2n round
trips to 1, and remove the per-transaction progress write and commit.

### Phase 3: batched lookups

**Why.** After phase 2 the indexed workload is bound by reads: each UPDATE or DELETE that needs
its local row (the table has secondary indexes, check constraints or stored generated columns,
or a NOT NULL column was not sent; see `YbApplyCanSkipLocalFetch`) costs one waited read, and
pggate flushes the write buffer before it. On the bench that is 2.0 reads and 6.0 tablet writes
per transaction, 258 transactions/s. Batching reads within one remote transaction gains little,
since a small transaction has one or two such changes; the run has to span transactions.

**Lookahead.** The apply loop dispatches each message as it receives it. A YB wrapper around its
two `walrcv_receive` calls keeps a queue of messages that have already arrived: it hands queued
messages out first, and on request reads more without waiting (`walrcv_receive` returns 0 when
nothing is available). Messages are processed in the same order as without the queue, so
keepalives, feedback and batch closing see the same stream. The queue is bounded by
`yb_subscription_apply_batch_max_bytes`.

**The run.** When an UPDATE or DELETE needs its row and nothing for it is cached, the worker
decodes the queued messages after it and collects the keys of further UPDATEs and DELETEs:
the primary-key `ybctid`, computed from the replicated key columns
(`YBCComputeYBTupleIdFromSlot`; the old key for a key-changing UPDATE). Decoding does not apply
anything. Besides the current table, a run collects keys for every table whose changes read
their rows and that this local transaction has already applied a change to, or that this
worker has opened before. A table of the second kind it locks as applying a change would
(`RowExclusiveLock`, which processes pending invalidations) and keeps only if its map entry is
still current after that; otherwise a batch whose first transaction touches several tables
would read once per table before its one large read. It reads the attribute maps through
`yb_logicalrep_rel_peek`, which raises nothing: `logicalrep_rel_open` would raise the errors
of a change not yet reached, and refuses the current table's entry, which is already open. Changes to applied tables that never read pass. The run ends, exclusive,
at:

- a change to a key already in it, INSERT and the new key of an UPDATE included: the
  cached row would be stale;
- a change to a table that this worker has not opened yet, or that
  has a trigger firing in apply (`ENABLE REPLICA` or `ALWAYS`), since a trigger can write any
  row; the run's own table must have none either;
- any message other than BEGIN, COMMIT, ORIGIN, INSERT, UPDATE and DELETE (RELATION, TYPE,
  TRUNCATE, streaming), or a keepalive that asks for a reply, which closes the batch; other
  keepalives, between most transactions from a live publisher, pass;
- a BEGIN that would not join the open batch (the transaction cap, the commit spread), since the
  cache does not outlive the local transaction;
- `yb_subscription_apply_prefetch_max_rows` keys, or fewer after a run reached the byte cap
  (below).

A key-changing UPDATE does not start a run: the run would not know its new key, and could read
that key before the UPDATE writes it. It still takes its row from the cache when one is there.

**The read.** One scan per table for the whole run, with the run's `ybctid`s bound to it (the
path a TID scan uses, `yb_scan_desc_bind_ybctids`), in the open local transaction. Every scan
is executed before any is fetched: pggate sends a select's request at exec and waits only at
fetch, so their round trips overlap. Until a transaction's read time is picked, the tserver
rejects a second request in flight (`Expecting a used read time from the previous RPC`): a
single-tablet read leaves the pick to the tablet. So a run of several tables first calls
`YBCPgEnsureReadPoint`, as parallel query does before its workers read, and the local tserver
picks the read time for the first request, as it does for one request to several tablets.
The scans fetch without a row limit, as a parallel scan does for its bounded range: the keys
bound the rows, and a paged read would cost a round trip per page. They do page by size, at a
byte cap of four times `yb_subscription_apply_batch_max_bytes` (at least 4MB): an UPDATE that
sends a narrow change of a wide row costs a few bytes in the stream and the whole row when
read, so the keys alone do not bound a response. The cache holds at most that many bytes of
rows; past it, a row the scan returns is not cached, and its change reads it as without the
cache. A run that dropped rows at the cap limits the next runs to as many keys as it kept,
since the change of each dropped row would otherwise start a run of its own, and the limit
doubles again after a run that fills less than half the cap. Below the cap a run is one round
trip whatever its table count, so a backlog batch with no repeated row is read once. pggate
flushes the buffered writes before it, so the read sees
the batch's own writes. A key the scan does not return is cached as absent. The per-change
lookup takes no row lock on YB today (`RelationFindReplTupleByIndex` skips `table_tuple_lock`
for YB relations), so a prefetched row is what the lookup would have returned, provided
nothing writes the row in between, which the run's end rules ensure. Local sessions writing
the same row are the existing REPEATABLE READ case: the conflict surfaces at a write or at
commit, and the batch fails over to one-at-a-time.

**Index writes of an UPDATE.** A message carries the whole new row, so every column looks
updated. When the old row was read, apply decides which secondary indexes to write the way an
SQL UPDATE does: it builds the planner's affected-entity map for the table
(`YbComputeAffectedEntitiesForRelation`, per row, since apply has no plan), compares old and new
values (`YbComputeModifiedColumnsAndSkippableEntities`), and writes through
`YbExecUpdateIndexTuples`, which skips an index none of whose columns changed. The comparison
is bytewise, and the message's values carry 4-byte varlena headers where the stored row has
1-byte ones, so the new row is compared as a formed heap tuple, or every text column would
count as changed. A key-changing UPDATE, or one without the old row, still deletes and
reinserts every entry. The skip list is cleared before AFTER triggers fire.

**Use.** `FindReplTupleInLocalRel` takes the row, or its absence, from the cache before the
upstream lookups, once: the change writes the row, so a later change to it reads again. Each
cached row is valid only for the messages its run decoded (the queue numbers messages in
arrival order), so a key a run collected from a change that was then skipped cannot serve a
later change. The cache is dropped at local commit and abort. Only buffered transactions take
this path, and only messages from the stream, not a spooled streamed transaction.

**Effect.** Reads fall from one per change to one per table per run, and the write flushes
those reads forced fall with them. On the RF3 bench, the indexed workload from a PostgreSQL
publisher went from 300 to 1,994 transactions/s: 2.0 reads and 6.0 tablet writes per
transaction became 0.033 and 0.115. From a YugabyteDB publisher it ran at 1,328/s. The small
OLTP drain (no secondary index, so no reads) was unchanged at 5,540/s, and every run's end-of-run
check matched.

**Locking.** A row the lookup found needs no lock step: under REPEATABLE READ a local write to
it after the batch's read point fails the batch's write, and the batch replays one transaction
at a time, which is why the per-change lookup takes no lock either. A row the lookup did not
find is never written, so a local session that inserted it after the read point would go
unnoticed. Before a buffered transaction commits, the worker therefore locks each key its
lookups missed (`yb_recheck_missed_lookups`): the lock reads at the read point, where the row is
absent, but DocDB checks it against later commits to the key, and one there fails the batch,
whose retry finds the row. A key nobody wrote locks nothing. This needs the key, so it covers
tables looked up by their primary key. For any other lookup that misses (no primary key, or
REPLICA IDENTITY FULL through another index), the batch ends after that remote transaction,
so the next one reads at a new read point; the miss itself stands, as it would in one
unbatched transaction at REPEATABLE READ. A table a run locks before the batch reaches it
(`yb_prefetch_lock_rel`) stays locked until the batch commits, as any table the batch writes
does.

**Rejected.** Using the old tuple instead of reading: the publisher sends one only for a key
change or REPLICA IDENTITY FULL, so it does not help the default. Reading on demand with the
rest of the current remote transaction's keys: one or two per transaction, as above.

### Interactions

- **Catalog refresh.** `begin_replication_step()` invalidates the catalog snapshot and checks
  the shared catalog version when it starts a local transaction, which becomes once per batch.
  At each remote BEGIN inside a batch the worker compares `YbGetSharedCatalogVersion()` with
  the value at batch start (a shared memory read) and checks `MySubscriptionValid`. When the
  version has moved it reads the last breaking version from `pg_yb_catalog_version`, once per
  move, and closes the batch only if a breaking change committed since the batch began, so the
  next transaction starts with a refresh. Auto-analyze moves the version every few seconds on
  the tables apply writes to, and ANALYZE is not breaking. A change that is not breaking leaves
  the batch to the checks any running transaction gets (a table's schema version mismatch
  fails writes to it); one that changes no schema version, such as CREATE TRIGGER, takes
  effect at the next batch. DDL that lands mid-transaction is an error, as today, and goes
  through the fallback.
- **Tablesync.** The apply worker buffers nothing while any table is not READY (see
  [Failure](#failure-and-restart)), so it never groups while a table syncs. State changes run
  in `ProcessSyncingRelations()`, between batches. A tablesync worker buffers its catch-up
  transactions but never groups them.
- **Large transactions.** Buffering already bounds memory: sends every
  `ysql_session_max_batch_size` ops, at most `ysql_max_in_flight_ops` in flight. A transaction
  past the byte cap closes its batch at its commit.
- **Streamed and two-phase transactions.** They close the open batch first and run as today,
  in serial mode. `apply_handle_stream_stop()` commits a transaction of its own, so stream
  chunks cannot sit inside a batch.
- **TRUNCATE.** Runs inside the batch, as it runs today after earlier changes of its own
  transaction, and closes the batch at that transaction's commit.
- **Locks.** The batch holds its table locks and row intents until it commits, so local DDL on
  a replicated table waits up to one batch.

## Controls

`PGC_SIGHUP` GUCs:

| GUC | Default | Meaning |
|---|---|---|
| `yb_subscription_apply_buffer_writes` | on | Phase 1. Off restores today's path and disables grouping. Nothing is buffered while a table syncs. |
| `yb_subscription_apply_batch_max_txns` | 100 | Remote transactions per batch; 1 disables grouping. |
| `yb_subscription_apply_batch_max_bytes` | 4MB | Protocol bytes per batch. |
| `yb_subscription_apply_batch_max_delay_ms` | 100 | Maximum age of a batch at a remote commit. |
| `yb_subscription_apply_prefetch_max_rows` | 8192 (also the maximum) | Phase 3: keys per batched lookup; 0 disables it. The queued bytes (`yb_subscription_apply_batch_max_bytes`) bound a run before this does, and four times them bound its read and cache. |
| `yb_subscription_apply_batch_defer_checks` | off | Off: a remote transaction that leaves deferred trigger events ends its batch, so they fire at its own commit, as upstream. On: they fire once, at the batch's commit. |
| `yb_subscription_apply_batch_max_commit_spread_ms` | 2 min | Maximum spread of remote commit times in a batch, and so how much later than its own a row's source time can be. At most 2 min. |

## Measurement

Release build, RF3, PostgreSQL and YugabyteDB publishers. Build a backlog with the subscription
disabled, enable it, and time the drain. Record transactions/s and rows/s, and from the
subscriber tserver metrics the `Perform` and `FinishTransaction` counts per applied
transaction. The RPC counts are the stable result on a shared machine; throughput gain grows
with the latency between nodes.

| Workload | Shape | Target (provisional) |
|---|---|---|
| Small OLTP | 1 to 5 changes per transaction, primary key only | waited round trips per transaction from W + 2 to under 0.1; at least 5x transactions/s |
| Large transactions | 50k-row INSERT and UPDATE transactions | W + 2 round trips to about W / 3072 + 2; rows/s within 2x of one local session's COPY |
| Indexed tables | the OLTP shape with two secondary indexes, one unique; UPDATE of indexed and non-indexed columns, DELETE | 1 round trip per change in phases 1 and 2; phase 3 target set from these numbers |
| Catch-up during copy | the OLTP shape on a READY table while a large table is in tablesync; and that table's own catch-up | unbuffered while the copy runs; a target once the in-process restart lifts that |

Also recorded: batch fallbacks per run, with a local writer on other rows of the same tables.

The harness comes in a separate benchmark change.

### Results

One machine, RF3 subscriber, sub-millisecond latency between nodes, shared with other work: the
per-transaction counts repeat to within 2% across runs and publishers, the rates do not. Rates
compare one build with `yb_subscription_apply_buffer_writes` off and on, back to back, against
both publishers; ranges span them. `Perform` includes the shared memory exchange; tablet writes and reads are
`TabletServerService` RPCs.

| Workload | Before, per transaction | Phase 1, per transaction | Rate before | Rate, phase 1 |
|---|---|---|---|---|
| Small OLTP (3 changes) | 5.2 `Perform`, 4.0 tablet writes, 1 commit | 1.7 to 2.1 `Perform`, 2.0 tablet writes, 1 commit | 53 to 56 txns/s (about 200 on a quiet machine) | 80 to 84 txns/s (180 on a quiet machine) |
| Indexed (3 changes) | 16.5 `Perform`, 13.2 tablet writes, 2.0 reads, 1 commit | 5.4 `Perform`, 7.0 tablet writes, 2.0 reads, 1 commit | 24 txns/s | 48 txns/s |
| 50,000-row INSERT | 1 `Perform` and 1 tablet write per row | 23 tablet writes | 380 to 580 rows/s | 14,000 to 38,000 rows/s |
| 50,000-row UPDATE | same | 23 tablet writes | 530 to 600 rows/s | 20,000 to 26,000 rows/s |
| 50,000-row DELETE | same | 22 tablet writes | 870 rows/s | 47,000 rows/s |

For scale, one local session on the same cluster loads 29,000 to 60,000 rows/s with COPY, so
large transactions are at their target. Small transactions still pay a flush and a commit each;
that is what phase 2 removes.

Phase 2, one build with `yb_subscription_apply_batch_max_txns` 1 and 100, back to back:

| Workload | Not grouped, per transaction | Grouped, per transaction | Rate not grouped | Rate grouped |
|---|---|---|---|---|
| Small OLTP, PG publisher | 1.9 `Perform`, 2.0 tablet writes, 1 commit | 1.08 `Perform`, 1.03 tablet writes, 0.015 commits | 199 txns/s | 953 txns/s |
| Small OLTP, YB publisher | 2.1 `Perform`, 2.0 tablet writes, 1 commit | 1.06 `Perform`, 1.04 tablet writes, 0.026 commits | 262 txns/s | 422 txns/s |
| Indexed, PG publisher | 5.0 `Perform`, 7.0 tablet writes, 2.0 reads, 1 commit | 4.2 `Perform`, 6.1 tablet writes, 2.0 reads, 0.05 commits | 133 txns/s | 234 txns/s |
| 50,000-row INSERT | 23 tablet writes | 22 tablet writes | 48,000 rows/s | 13,000 to 48,000 rows/s |
| 50,000-row UPDATE | 23 tablet writes (phase 1 run) | 26 tablet writes | 20,000 to 26,000 rows/s (phase 1 run) | 22,000 to 35,000 rows/s |

Against the YB publisher batches close on the delay cap at about 40 transactions; the
walsender, not apply, sets that rate. The remaining tablet write per small transaction is the
waited flush at each remote commit that this build still had.

Without a flush at remote commits (batches bounded by the commit spread), same machine, some
runs alongside a TAP suite:

| Workload | Grouped, per transaction | Rate |
|---|---|---|
| Small OLTP, PG publisher | 0.05 `Perform`, 0.03 tablet writes, 0.015 commits | 4,845 txns/s (14,500 changes/s) |
| Small OLTP, YB publisher | 0.42 `Perform`, 0.39 tablet writes, 0.2 commits | 944 txns/s; batches of about 5, set by the walsender |
| Small OLTP on a 2,000-row hot set | | 2,600 to 3,500 txns/s |
| Indexed, PG publisher | 4.2 `Perform`, 6.0 tablet writes, 2.0 reads, 0.05 commits | 258 txns/s; the reads are phase 3 |
| Indexed, PG publisher, phase 3 | 0.13 `Perform`, 0.12 tablet writes, 0.03 reads, 0.02 commits | 1,994 txns/s |
| 50,000-row INSERT | 23 tablet writes | 25,000 to 50,000 rows/s |

Every run's end-of-run check matched, including the hot-set and mixed-size runs that lost rows
when the flush was sent without waiting.

Not measured yet: a table's own catch-up.

## Rejected alternatives

- **Wait for a batch to fill (linger timer).** Adds latency when idle and gains nothing under
  backlog, where the queue fills the batch anyway.
- **Keep READ COMMITTED with a read point per change or per remote transaction.** Each new read
  point waits for the earlier writes: per change it removes the gain entirely, per transaction
  it costs one waited round trip per transaction. Only needed if both sides write the same
  rows, which is not the design center.
- **One `Perform` spanning several remote transactions.** Needs the source commit time on each
  op instead of on the RPC, a protocol change; pipelined sends already avoid the wait.
- **A savepoint per remote transaction, to roll back only the failing one.** Subtransaction
  begin and end flush and wait, so it costs a waited round trip per transaction, and the
  failing transaction still needs an unbuffered replay to name the change.
- **Replay the failed batch in-process from kept messages.** Faster than a restart, but needs
  the batch's raw messages kept and all apply state reset after an ERROR mid-dispatch, which
  upstream never does. The planned follow-up restarts the stream instead, which needs neither.
- **Store a "serial until LSN" hint.** The stateless warm-up gives the same result and survives
  a takeover by another node.
- **Advancing the origin per remote transaction inside the batch.** Same row, same local
  transaction: only the last write matters, and each repeat would force a flush.
- **Acknowledge or expose progress per remote transaction before the local commit.** Loses the
  batch if the worker dies before committing it.
- **Use the publisher's old tuple for index maintenance instead of reading the local row.**
  Needs REPLICA IDENTITY FULL, and a local row that differs leaves stale index entries with no
  error.
- **A subscription option instead of GUCs.** Needs a `pg_subscription` column and a migration;
  can be added later.
- **Stop buffering only while a tablesync worker is in SYNCWAIT or CATCHUP.** A copy in
  DATASYNC is stopped and emptied by the worker's exit just the same.

## Open decisions

1. Cap defaults (100 transactions, 4MB, 100 ms): placeholders until the baseline.
2. REPEATABLE READ for apply transactions in batch mode also changes what a replica trigger's
   queries see (the batch's snapshot plus its own writes, not the latest commit).
3. Whether a batch fallback gets a counter in `pg_stat_subscription_stats` or stays a log line.
4. Whether tablesync workers should group too. Phase 2 leaves them at one transaction per
   commit.
5. Throughput targets, after the baseline.
6. Phase 3: whether a run should also stop at a table with replica triggers on *another* table it
   could reach, or only at changes to triggered tables as proposed.

## Tests

Java, on `BasePgSubscriptionApplyBatchTest` (`java/yb-pgsql/src/test/java/org/yb/pgsql`). A test
builds a backlog by disabling the subscription, or by holding the worker inside a remote
transaction at a trigger that waits for an advisory lock; a subscriber-only `now()` column counts
local transactions.

- `TestPgSubscriptionApplyBatching`: a backlog is grouped; a conflict mid-batch leaves the
  transactions before it applied once and, with `disable_on_error`, disables the subscription
  with one apply error; a row a local session inserted after the batch's read point is found by
  the retry that the missed-row lock forces; on a table without a primary key the batch ends
  after the miss.
- `TestPgSubscriptionApplyBatchLookups`: batched lookups over two secondary indexes, repeated and
  changed keys, a unique value freed and taken again, rows the subscriber lacks; a 1000-row
  UPDATE of 8KB rows within the byte cap; deferred checks end the batch by default.
- `TestPgSubscriptionApplyBatchDeferChecks`: with `yb_subscription_apply_batch_defer_checks` on,
  they do not.
- `TestPgSubscriptionApplyBatchTablesync`: no grouping while a table copies, grouping once it is
  READY.
- `TestPgSubscriptionApplyBatchStress` and `TestPgSubscriptionApplyBatchStressNoPipelining`: hot
  keys across batches on three nodes, with write pipelining on and off.
- `TestPgSubscriptionFailoverExactlyOnceBatched`: the node running the worker is killed with
  batches kept open longer; each row is applied once.

TAP, under `src/postgres/src/test/subscription/t`, run by
`TestPgSubscriptionTapBatch{Change,Default,Full}` against a YugabyteDB publisher and by `run_subscription_tap.sh` against PostgreSQL too. They cover
what the Java tests do not, and a live PostgreSQL walsender, which puts a keepalive between most
transactions:

- `yb.orig.231_buffered_apply`: write RPCs per transaction, and a conflict reported, counted,
  skipped and acted on by `disable_on_error` only from the unbuffered retry.
- `yb.orig.232_apply_batch`: grouping; a failed batch, or one the worker dies in, applied again
  exactly once; nothing in an open batch confirmed.
- `yb.orig.233_apply_prefetch`: batched lookups with repeated keys, absent rows and rows written
  earlier in the batch, the secondary index kept in step.
- `yb.orig.234_apply_batch_semantics`: the cases of the
  [semantics write-up](yb-logical-replication-apply-batching-semantics.md).
- `yb.orig.235_apply_batch_stress`: a randomized workload over every kind of table, from a
  backlog, live, and with the worker killed.
- `yb.orig.236_apply_batch_bounds`: what ends a batch (each cap, the settings, a publisher
  schema change, a breaking catalog change) and what does not (ANALYZE).
- `yb.orig.239_apply_batch_growth`: batch growth after a restart, and one lookup for a batch
  whose first transaction changes several tables.
- `yb.orig.240_apply_batch_indexes`: index consistency after batched UPDATEs, and a lookup past
  1024 rows.
