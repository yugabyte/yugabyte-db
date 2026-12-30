# Batching in the logical replication apply worker

Status: implemented (phases 1 to 3). The [Results](#results) give the gain of all three phases
on one node; the per-phase numbers are from earlier builds. The targets in
[Measurement](#measurement) stay provisional.

## Goal

Make a YugabyteDB subscriber apply changes faster by cutting the synchronous round trips the
apply worker makes per replicated change, without changing what a subscription guarantees:
transactions are applied in publisher commit order, exactly once, and an apply error names the
transaction that caused it.

Design center, agreed with the feature owner: local sessions may write to the replicated
tables, but almost never to the rows apply is writing. Out of scope: parallel apply workers,
the initial table copy, DDL replication.

## Where the time goes without it

Without buffering, `PgSession::buffering_enabled_` is false and every write op is its own
`Perform` RPC that the worker waits for (`PgSession::RunHelper::Apply`). A write waits for the
Raft replication of its provisional records, so each of these is a full round trip.

| Remote transaction | Sequential round trips |
|---|---|
| W INSERTs | W row writes + 1 origin progress write + 1 commit |
| one UPDATE, primary key only | 1 row read + 1 row write, then origin progress + commit |
| one UPDATE, table with n secondary indexes | 1 row read + 1 row write + 2n index writes, then origin progress + commit |
| one DELETE, table with n secondary indexes | 1 row read + 1 row write + n index writes, then origin progress + commit |

Turning buffering on is not enough by itself. `begin_replication_step()` runs
`GetTransactionSnapshot()` for every change. With `yb_enable_read_committed_isolation` on (off by
default, but yugabyted and YugabyteDB Anywhere set it) that takes a new snapshot each time, and
`YbResetTransactionReadPoint()` flushes the buffer and waits before it does.

## Design

Three phases, each landing and measured on its own:

1. Buffer the writes of one remote transaction.
2. Apply several remote transactions in one local transaction.
3. Read the local rows of a window of changes in one batch.

### Phase 1: buffer writes inside one remote transaction

The worker turns operation buffering on for its local transaction and runs that transaction at
REPEATABLE READ, so there is one read point per transaction and `begin_replication_step()` no
longer flushes. Row writes, index writes and the origin progress write leave in one `Perform`
(split every `ysql_session_max_batch_size` ops and pipelined, as COPY does), followed by the
commit: 2 round trips instead of W + 2.

Why REPEATABLE READ and not a new read point per change or per transaction: a new read point
requires the earlier writes to have completed, which is the wait being removed. It is also what
the worker already gets on any cluster without `yb_enable_read_committed_isolation`. The cost is
that a local commit to a row the transaction later writes is a serialization failure instead of
a silent overwrite, and that a lookup misses a row a local session committed after the
transaction's read point; see the
[semantics write-up](yb-logical-replication-apply-batching-semantics.md). The worker retries a
serialization failure as it does a failed batch ([Failure and restart](#failure-and-restart)),
so it is not counted and `disable_on_error` does not act on it, as upstream raises none. That is
any error a client would see as 40001: DocDB raises a write conflict, a read restart or an
aborted transaction with its own SQLSTATE (YB003, YB002, YB001), which `yb_is_serialization_failure`
matches too.

The isolation is set through `transaction_isolation` (as `SET TRANSACTION ISOLATION LEVEL`
would) right after the local transaction starts, before `maybe_reread_subscription()` reads the
catalog, so the GUC's check that no snapshot has been taken yet still applies.

A TRUNCATE is DDL: the worker sends what is buffered before it and applies the rest of that
transaction unbuffered.

**Errors.** A buffered write reports its error at the next flush, which is the one at COMMIT
unless the buffer filled first. The error context is still the remote transaction's: it names
the transaction and its finish LSN, so `ALTER SUBSCRIPTION ... SKIP`, `disable_on_error` and
`apply_error_count` work as upstream. It names message type COMMIT and no relation, so it does
not say which change failed. Upstream's TAP test `029_on_error.pl` matches on the relation,
which a buffered transaction's error does not carry.

Nothing else changes in this phase: one local transaction per remote transaction, same origin
progress, same feedback.

### Where a read forces a flush

pggate flushes buffered writes before any read, and waits for them.

| Read | When | Verdict |
|---|---|---|
| Local row for UPDATE/DELETE | Always: apply reads the row first, as upstream | One round trip per change in phases 1 and 2 (the buffered writes ride along); batched by phase 3 for tables looked up by primary key. |
| Anything a trigger function runs | `ENABLE REPLICA` / `ALWAYS` triggers | Stays. Foreign keys are not checked by apply. |
| Catalog cache miss | New catalog snapshot | Rare after warm-up. |
| Same row written twice in one flush group | Buffer key conflict | Stays; needed for correctness. |

INSERT never reads: DocDB checks the primary key and unique indexes when it applies the write.
With these reads in place, phase 1 takes an UPDATE from 2 + 2n round trips to 1.

### Phase 2: several remote transactions per local commit

A batch is a run of consecutive buffered remote transactions applied in one local transaction
and committed once. It holds only what was already received: there is no timer and no waiting
for a batch to fill, so an idle or lightly loaded subscriber behaves as in phase 1 and the caps
only bind under backlog.

**Close points.** The batch is committed:

- when the stream is idle: `walrcv_receive()` returned 0 and no remote transaction is open;
- at a keepalive that asks for a reply, outside a remote transaction. Other keepalives do not
  close it: a walsender sends one each time it catches up with its WAL while not everything it
  sent is confirmed, so from a live publisher they come between almost every pair of
  transactions. Their reply confirms only what is committed locally (below);
- before any message but BEGIN, COMMIT, INSERT, UPDATE, DELETE, RELATION, TYPE and MESSAGE.
  Streamed and two-phase transactions then run on a closed batch, unbuffered, each in its own
  local transaction at the session default isolation, as without batching. ORIGIN, which a
  cascading PostgreSQL publisher sends after BEGIN, closes it too: upstream's
  `apply_handle_origin` refuses one inside an open local transaction;
- at a BEGIN after any change of the shared catalog version (`YbGetSharedCatalogVersion()`
  against its value at batch start), since the batch's catalog caches are refreshed only when a
  local transaction starts; after the subscription was invalidated; of the transaction
  `subskiplsn` names, which is skipped on its own; or past the commit spread (below);
- at a COMMIT that leaves deferred trigger events pending, so they fire at that transaction's
  commit, as upstream;
- at a COMMIT while any table of the subscription is not READY (see
  [Failure](#failure-and-restart)), and in a tablesync worker, whose catch-up target then needs
  no check inside a batch;
- at a COMMIT of a transaction that ran a TRUNCATE, which ended its buffering;
- at `yb_subscription_apply_batch_max_txns` remote transactions (default 100), or once the batch
  is `yb_subscription_apply_batch_max_delay_ms` old (default 100), checked at each COMMIT.

The catalog check closes a batch at every ANALYZE too, since each moves the version, and
auto-analyze runs every few seconds on tables apply writes to. That costs one local commit per
ANALYZE.

**No flush at remote commits; source times within a bounded spread.** Each `Perform` carries
`xrepl_source_write_ht`, the commit time current when it is sent, which DocDB stores on the
rows it writes when the tserver flag `ysql_enable_cdr_metadata` (preview, off by default) is on.
Inside a batch the worker does not flush at a remote COMMIT: the writes leave when pggate's
buffer fills, at a second write to a buffered row (a waited flush, which keeps same-row writes
in order) or at the batch's commit. So a row can be stamped with the commit time of a later
remote transaction in its batch, never an earlier one. A remote transaction joins the open
batch only if it committed within `yb_subscription_apply_batch_max_commit_spread_ms` (2 minutes,
also the maximum) of the batch's first, so a stamp is at most that much later than the row's
own commit. `max_delay_ms` does not bound this: it is the batch's age on the subscriber, and in
a backlog 100 ms of apply can cover hours of source time. With CDR, last-writer-wins can let a
replicated change win over a local write made up to the spread after the change;
`yb_subscription_apply_batch_max_txns = 1` gives exact source times.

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
write nothing. `ProcessSyncingRelations(end_lsn)` runs only between batches.

**Feedback.** Upstream `send_feedback()` reports the received position as written and flushed
when nothing is pending in `lsn_mapping`. With a batch open that would acknowledge remote
commits that are not committed here. So the echo is skipped while `yb_batch_xacts` is not zero,
as it already is for a YugabyteDB publisher, and the positions fall back to the last batch
commit. Feedback is sent after every batch close at idle. A keepalive may advance
`last_received` while a batch is open; nothing confirms it, and
`ProcessSyncingRelations(last_received)` runs only once the batch has closed.

`yb_send_drain_feedback()`, which confirms between messages during a drain so that the
publisher's `wal_sender_timeout` does not end it, goes through `send_feedback()` too, so it reports
the last batch commit while a batch is open.

**Visibility.** A batch becomes visible atomically, so readers see a publisher-consistent
state at batch boundaries and never the states in between. Added delay for one transaction is
at most the time to apply the rest of its batch: zero when the stream is idle, bounded by the
delay cap plus one remote transaction under backlog. A consumer decoding the subscriber's own
changes sees one transaction per batch.

### Failure and restart

An error in a batch is raised at a later flush or at the batch's commit, and cannot be pinned on
one of its remote transactions. Reporting it against the open one would name the wrong finish
LSN, which is what SKIP and the `disable_on_error` log line are used for. So the worker narrows
the failure down in steps, with no stored state:

- **The first remote transaction after a worker starts is unbuffered**, at the session's
  default isolation. A real conflict there fails with the upstream message, relation included.
- **Then batches that start at one remote transaction and double** after each local commit, up
  to `yb_subscription_apply_batch_max_txns`. The successor's batches cover positions 2, 3-4,
  5-8, ... from where it started while a backlog is queued, so the batch that holds the failing
  transaction is smaller than its position, and the batches before it commit: each restart at
  least halves the failing transaction's position. It ends up applied alone within about log2 of
  its position restarts, buffered or as the first after a restart, and its error is reported as
  in phase 1. The batch that fails need not shrink by half: one of 100 that fails at its last
  transaction fails again in one of 64. A batch that closes early doubles the limit too, so with
  a queue that keeps running dry it can take more restarts than that, but each worker commits at
  least its first transaction, so it always ends.
  A clean restart is back to full batches within a few hundred milliseconds.
- **An ERROR in a batch** rolls the local transaction back, logs what will be retried (with the
  original message), and exits for a restart. It does not disable the subscription and is not
  counted as an apply error.

After a failed batch the origin's progress puts the worker at the batch's start. A real
conflict at position p of a batch costs about log2(p) + 2 restarts before it is reported. A
transient error (serialization failure against a local writer, tablet leader change) does not
reproduce, and batching resumes. The warm-up needs no stored state, so it also holds when
another node takes the subscription over.

Restart after a crash at any point is the existing mechanism at batch granularity: rows and
origin progress commit together, `replorigin_session_setup()` loads the last batch's position,
and START_REPLICATION begins past it.

**No batch while a table syncs.** An apply worker that exits also stops its tablesync workers
(`yb_apply_worker_onexit`), and a copy that was interrupted starts again from the beginning: it
rolls back, or with the tablesync fast path its rows are emptied first. So no
batch forms while `table_states_not_ready` is not empty. Buffering stays on: a single buffered
transaction exits for a retry only on a serialization failure, which would otherwise have ended
the worker as an error. The apply worker refreshes that list before
it starts a tablesync worker and only between batches, so it is never empty while one can run.
The cost is no batching for the whole subscription while any table syncs, a REFRESH that adds
one table included. Restarting the stream in-process after a failed batch (end streaming,
reconnect, resume from the origin's progress), which keeps the worker and its tablesync
workers, would lift this rule.

What users see:

- A real conflict is reported, and `disable_on_error` acts, only after about log2(position) + 2
  restarts, `wal_retrieve_retry_interval` apart. With `max_txns` = 10000 that is about 15
  restarts.
- A failed batch's error is logged at LOG ("will apply ... again") and not counted in
  `apply_error_count`, whatever its cause, a lost publisher connection included; so is a
  buffered transaction's serialization failure.
- A conflict that `ReportApplyConflict` logs and counts inside a batch that later rolls back is
  logged and counted again on the retry.
- `maybe_reread_subscription()` runs when a local transaction starts, so SKIP, DISABLE and
  publication changes take effect at a batch boundary.

A failure that only occurs in batch mode repeats every batch; replication still advances, a few
batches per restart, and `yb_subscription_apply_batch_max_txns = 1` stops it. The log line is
the signal.

### Phase 3: batched lookups in windows

**Why.** After phase 2 the indexed workload is bound by reads: each UPDATE or DELETE reads its
local row first, one waited read, and pggate flushes the write buffer before it. On the bench
that was 2.0 reads and 6.0 tablet writes per transaction, 258 transactions/s. A small
transaction has one or two such changes, so the reads have to be batched across transactions.

**Lookahead.** A YB wrapper around the apply loop's two `walrcv_receive` calls keeps a queue of
messages that have already arrived (`yb_apply_prefetch.c`): it hands queued messages out first,
and on request reads more without waiting. Messages are processed in the same order as without
the queue, so keepalives, feedback and batch closing see the same stream. The queue holds at
most `YB_PREFETCH_BYTE_CAP` (16MB) read ahead.

**Windows.** At each message boundary in a buffered local transaction, if no window is open,
the worker opens one (`yb_form_window`): the message about to be applied and those queued after
it, decoded once with upstream's decoders, without applying anything. It collects the
primary-key `ybctid` of every UPDATE and DELETE (`YBCComputeYBTupleIdFromSlot` on the replicated
key columns; the old key for a key-changing UPDATE), up to about one pggate buffer of writes
(`ysql_session_max_batch_size` operations). The window ends, exclusive, at:

- a change to a key already in it, INSERT and the new key of an UPDATE included, since the row
  is written in between;
- a change to a table this local transaction has not yet applied a change to, or that has a
  trigger firing in apply (`ENABLE REPLICA` or `ALWAYS`), since a trigger can write any row.
  Each table's first change in a batch reads alone; after that the transaction holds the
  table's lock, and the window reads its attribute map through `yb_logicalrep_rel_peek`, which
  raises nothing and returns nothing for an invalidated entry;
- any message but BEGIN, COMMIT, INSERT, UPDATE and DELETE, or a keepalive that asks for a
  reply; other keepalives pass;
- a BEGIN that would not join the open batch: the checks phase 2 makes at BEGIN, and at COMMIT
  those the messages show (the transaction count, a table not READY, a tablesync worker).

A BEGIN inside a window is checked again when it is applied, since a DDL or ANALYZE can change
the catalog version while the window's earlier changes are applied. Close points the messages do
not show (deferred trigger events, the batch's age) commit the batch at a COMMIT, and such a
catalog change at the BEGIN; either way the window closes with the local transaction. Changes to tables a window cannot
read by key (`yb_prefetch_table_eligible`: partitioned tables and partitions, tables without a
primary key or with another replica identity, or with a key column of a user-defined or domain
type) pass through it uncached and look their rows up one at a time. A change routed to a
partition with a trigger firing in apply closes the window, since the partitioned table's
triggers do not show the partition's and the trigger can write any row the window read.

**Decoding ahead.** A window converts only key columns (`yb_prefetch_key`), and runs before any
handler, so before the switch to the table owner, while the error context still names the
transaction being applied. A user-defined input function or domain CHECK would run there as the
subscription owner, defeating `run_as_owner = false`, so key columns must be of built-in,
non-domain types. A value that fails to convert would be reported with the wrong finish LSN, and
SKIP would skip the wrong transaction, so text values go through soft-error input. A receive
function has no soft-error path, so a binary value is converted only if the publisher sent it as
the local column's type, that column has no type modifier, such as a length, to check it against,
and the receive function cannot fail on it (`yb_prefetch_binary_key_safe`): `int2`, `int4`,
`int8`, `oid` and `uuid` at exactly their length, and `text` and `varchar` whose bytes are valid in
the database encoding, which is what `textrecv` checks while the worker's client encoding is the
database's. Keys of other types are looked up one row at a time. A key that does not convert ends
the window, and its change raises the error when it is applied.

**The read.** At the window's first lookup, one scan per table with the window's `ybctid`s
bound to it (the path a TID scan uses, `yb_scan_desc_bind_ybctids`). Every scan is executed
before any is fetched: pggate sends a select's request at exec and waits only at fetch, so
their round trips overlap. Until a transaction's read time is picked, the tserver rejects a
second request in flight (`Expecting a used read time from the previous RPC`), so a window of
several tables first calls `YBCPgEnsureReadPoint`, as parallel query does before its workers
read, and the local tserver picks the read time for the first request. The read must see the
batch's own writes. pggate sends buffered writes with the first read after them only, and the
scans go out without waiting, so a window of several tables flushes the buffer first, one waited
round trip; a single table's scan carries the writes itself. A key the scan does not return is
cached as absent. The scans fetch without a row limit, as a parallel scan does for
its bounded range: the keys bound the rows, and a paged read would cost a round trip per page.

**The byte cap.** A narrow UPDATE of a wide row costs a few bytes in the stream and the whole
row when read, so message bytes do not bound a read. The scans page at 16MB, and the cache
holds at most that many bytes of rows; rows past it are not cached, and their changes read them
as without the window. The next window collects only as many keys as 16MB holds of the last
window's rows.

**Use.** `FindReplTupleInLocalRel` takes the row, or its absence, from the window before the
upstream lookups. The cache lives exactly one window: it is dropped at the first message past
the window and when the local transaction ends. Only buffered transactions take this path, and
only messages from the stream, not a spooled streamed transaction. The per-change lookup takes
no row lock on YB (`RelationFindReplTupleByIndex` skips `table_tuple_lock` for YB relations),
so a cached row is what the lookup would have returned, since nothing in the window writes it
in between.

**Local writers.** A row the lookup found needs no lock step: under REPEATABLE READ a local
write to it after the batch's read point fails the batch's write, and the batch is retried. A
row the lookup did not find is never written, so a local insert committed after the read point
goes unnoticed and the change is skipped as missing, except where YB's read restart catches an
insert within `max_clock_skew_usec` of the read point. Upstream at READ COMMITTED has the same
race, for a local insert committed just after its lookup; phases 1 and 2 widen it to the
transaction's and the batch's age, and the window does not widen it further. See the
[semantics write-up](yb-logical-replication-apply-batching-semantics.md#missed-rows-after-the-read-point).

**Effect.** Measured on an earlier design that read the same rows in runs started at a cache
miss: reads fell from one per change to one per table per run. On the RF3 bench the indexed
workload from a PostgreSQL publisher went from 300 to 1,994 transactions/s, 2.0 reads and 6.0
tablet writes per transaction becoming 0.033 and 0.115; from a YugabyteDB publisher it ran at
1,328/s. The window design was measured on one node only: about 4,800 transactions/s on that
workload, with 0.02 reads and 0.07 tablet writes per transaction ([Results](#results)).

**Rejected.** Using the old tuple instead of reading: the publisher sends one only for a key
change or REPLICA IDENTITY FULL. Reading on demand with the rest of the current remote
transaction's keys: one or two per transaction. Starting a read at a cache miss and caching each
row for the messages its read decoded: needs per-entry expiry, a prediction of phase 2's close
decision, and a GUC for the read size, which the window replaces. Locking tables ahead of their
first change so that a window can include them: rechecks of each map entry after the lock, for
one read saved per table per batch.

### Interactions

- **Large transactions.** Buffering bounds memory: sends every `ysql_session_max_batch_size`
  ops, at most `ysql_max_in_flight_ops` in flight.
- **Catalog refresh.** `begin_replication_step()` invalidates the catalog snapshot and checks
  the shared catalog version when it starts a local transaction, which becomes once per batch;
  any version change closes the batch at the next BEGIN. DDL that lands mid-transaction is an
  error, as without batching, and goes through the failure path.
- **Tablesync.** No batch forms while any table is not READY. State changes run in
  `ProcessSyncingRelations()`, between batches. A tablesync worker buffers its catch-up
  transactions but never groups them.
- **Streamed and two-phase transactions.** They close the open batch first and run unbuffered,
  each in its own local transaction, as without batching: only `apply_handle_begin()` turns
  buffering on. That includes a large transaction a publisher streams with `streaming` on.
  `apply_handle_stream_stop()` commits a transaction of its own, so stream chunks cannot sit
  inside a batch.
- **Locks.** The batch holds its table locks and row intents until it commits, so local DDL on
  a replicated table waits up to one batch.

## Controls

`PGC_SIGHUP` GUCs:

| GUC | Default | Meaning |
|---|---|---|
| `yb_subscription_apply_buffer_writes` | on | Phase 1. Off restores the unbuffered path and turns batching off. |
| `yb_subscription_apply_batch_max_txns` | 100 | Remote transactions per batch; 1 turns batching off. |
| `yb_subscription_apply_batch_max_delay_ms` | 100 | Maximum age of a batch at a remote commit. |
| `yb_subscription_apply_batch_max_commit_spread_ms` | 2 min | Maximum spread of remote commit times in a batch, and so how much later than its own a row's source time can be. At most 2 min. |

Phase 3 has no GUC: the window's size comes from `ysql_session_max_batch_size` and the byte cap.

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

### Results

**All three phases, one node.** The time to drain a backlog from a PostgreSQL 16 publisher into a
one-node (RF1) subscriber on the same 16-vCPU machine, before batching (layer 2, the apply path
alone) and with the whole stack at its defaults. Median of three runs each, alternating between
the builds; no run logged an apply error.

| Transaction | Before, txns/s | Batched, txns/s | Gain | Tablet writes per transaction | Tablet reads per transaction |
|---|---|---|---|---|---|
| One-row INSERT | 900 | 25,345 | 28x | 1.0 → 0.02 | none |
| One-row UPDATE | 736 | 11,692 | 16x | 1.0 → 0.03 | 1.0 → 0.02 |
| One-row DELETE | 761 | 15,635 | 21x | 1.0 → 0.03 | 1.0 → 0.02 |
| One-row UPDATE of an indexed column | 458 | 8,888 | 19x | 3.0 → 0.05 | 1.0 → 0.02 |
| Indexed (3 changes) | 242 | 4,775 | 20x | 7.0 → 0.07 | 2.0 → 0.02 |
| 99 changes over three tables | 16.7 | 418 | 25x | 99 → 0.26 | 69 → 0.2 |

The table is for `yb_enable_read_committed_isolation` on; with it off the gains are 17x to 26x.
One node means no write waits for replication to another, so the rates and ratios do not carry
over to an RF3 cluster, where only the earlier builds below were measured.

**Each phase, RF3.** Measured on earlier builds of this stack. One machine, RF3
subscriber, sub-millisecond latency between nodes, shared with other work: the per-transaction
counts repeat to within 2% across runs and publishers, the rates do not. `Perform` includes the
shared memory exchange; tablet writes and reads are `TabletServerService` RPCs.

Phase 1, `yb_subscription_apply_buffer_writes` off and on, back to back:

| Workload | Before, per transaction | Phase 1, per transaction | Rate before | Rate, phase 1 |
|---|---|---|---|---|
| Small OLTP (3 changes) | 5.2 `Perform`, 4.0 tablet writes, 1 commit | 1.7 to 2.1 `Perform`, 2.0 tablet writes, 1 commit | 53 to 56 txns/s (about 200 on a quiet machine) | 80 to 84 txns/s (180 on a quiet machine) |
| Indexed (3 changes) | 16.5 `Perform`, 13.2 tablet writes, 2.0 reads, 1 commit | 5.4 `Perform`, 7.0 tablet writes, 2.0 reads, 1 commit | 24 txns/s | 48 txns/s |
| 50,000-row INSERT | 1 `Perform` and 1 tablet write per row | 23 tablet writes | 380 to 580 rows/s | 14,000 to 38,000 rows/s |
| 50,000-row UPDATE | same | 23 tablet writes | 530 to 600 rows/s | 20,000 to 26,000 rows/s |
| 50,000-row DELETE | same | 22 tablet writes | 870 rows/s | 47,000 rows/s |

For scale, one local session on the same cluster loads 29,000 to 60,000 rows/s with COPY.

Phase 2, batches bounded by the commit spread, no flush at remote commits; some runs alongside a
TAP suite:

| Workload | Grouped, per transaction | Rate |
|---|---|---|
| Small OLTP, PG publisher | 0.05 `Perform`, 0.03 tablet writes, 0.015 commits | 4,845 txns/s (14,500 changes/s) |
| Small OLTP, YB publisher | 0.42 `Perform`, 0.39 tablet writes, 0.2 commits | 944 txns/s; batches of about 5, set by the walsender |
| Small OLTP on a 2,000-row hot set | | 2,600 to 3,500 txns/s |
| Indexed, PG publisher | 4.2 `Perform`, 6.0 tablet writes, 2.0 reads, 0.05 commits | 258 txns/s; the reads are phase 3 |
| 50,000-row INSERT | 23 tablet writes | 25,000 to 50,000 rows/s |

Every run's end-of-run check matched, including the hot-set and mixed-size runs that lost rows
when the flush was sent without waiting. Those builds closed batches only at a breaking catalog
change; this one closes them at any.

Phase 3, on the run design described under Effect: indexed, PG publisher, 0.13 `Perform`, 0.12
tablet writes, 0.03 reads and 0.02 commits per transaction, 1,994 txns/s.

## Rejected alternatives

- **Keep READ COMMITTED with a read point per change or per remote transaction.** Each new read
  point waits for the earlier writes: per change it removes the gain entirely, per transaction
  it costs one waited round trip per transaction. Only needed if both sides write the same
  rows, which is not the design center.
- **A subscription option instead of GUCs.** Needs a `pg_subscription` column and a migration;
  can be added later.
- **Wait for a batch to fill (linger timer).** Adds latency when idle and gains nothing under
  backlog, where the queue fills the batch anyway.
- **One `Perform` spanning several remote transactions.** Needs the source commit time on each
  op instead of on the RPC, a protocol change; pipelined sends already avoid the wait.
- **A savepoint per remote transaction, to roll back only the failing one.** Subtransaction
  begin and end flush and wait, so it costs a waited round trip per transaction, and the
  failing transaction still needs a replay to name the change.
- **Replay the failed batch in-process from kept messages.** Faster than a restart, but needs
  the batch's raw messages kept and all apply state reset after an ERROR mid-dispatch, which
  upstream never does. Restarting the stream in-process needs neither.
- **Store a "serial until LSN" hint.** The stateless warm-up gives the same result and survives
  a takeover by another node.
- **Advancing the origin per remote transaction inside the batch.** Same row, same local
  transaction: only the last write matters, and each repeat would force a flush.
- **Close a batch only at a breaking catalog change.** ANALYZE would then not close batches, but
  telling breaking from other changes takes a read of the master's catalog versions once per
  move; any change closing costs one local commit per ANALYZE.
- **Keep deferred trigger events to the batch's commit, behind a GUC.** Checks the state after
  the whole batch, where upstream checks each transaction's; the only such events in apply are
  foreign keys enabled `ALWAYS`.
- **Stop buffering, not only batching, while a table syncs.** A single buffered transaction's
  error does not exit, so it cannot cost a copy.

## Follow-ups

- Restart the stream in-process after a failed batch, which would allow batches while a table
  syncs.
- Keep `now()` per remote transaction inside a batch
  ([semantics](yb-logical-replication-apply-batching-semantics.md#transaction-scoped-state-spans-the-batch)).
- Compare hybrid times as such in the commit spread check on HYBRID_TIME slots.

## Tests

Java, under `java/yb-pgsql/src/test/java/org/yb/pgsql`:

- `TestPgSubscriptionApplyBuffered`: a conflict in a buffered transaction fails it at its
  commit, with `disable_on_error` and one apply error; a transaction of mixed changes over two
  tables applies as a whole. `TestPgSubscriptionSkipTransaction` skips a buffered transaction
  by the finish LSN in its error context.
- On `BasePgSubscriptionApplyBatchTest`, which builds a backlog by disabling the subscription
  or by holding the worker inside a remote transaction at a trigger that waits for an advisory
  lock; a subscriber-only `now()` column counts local transactions:
  - `TestPgSubscriptionApplyBatching`: a backlog is grouped; a conflict mid-batch leaves the
    transactions before it applied once and, with `disable_on_error`, disables the subscription
    with one apply error; deferred checks end the batch.
  - `TestPgSubscriptionApplyBatchTablesync`: no batching while a table copies, batching once it
    is READY.
  - `TestPgSubscriptionApplyBatchStress` and `TestPgSubscriptionApplyBatchStressNoPipelining`:
    hot keys across batches on three nodes, with write pipelining on and off.
  - `TestPgSubscriptionFailoverExactlyOnceBatched`: the node running the worker is killed with
    batches kept open longer; each row is applied once.
  - `TestPgSubscriptionApplyBatchLookups`: windows over two secondary indexes, repeated and
    changed keys, a unique value freed and taken again, rows the subscriber lacks; a 3000-row
    UPDATE of 8KB rows past the byte cap; a trigger on a partition that writes a row a window
    read; a domain CHECK that must run as the table owner, on a key and on a non-key column.

TAP, under `src/postgres/src/test/subscription/t`, run by `TestPgSubscriptionTapBatchChange`,
`...BatchDefault` and `...BatchFull` (the `yb.orig` files with "apply" in their names):

- `yb.orig.231_buffered_apply.pl`: a transaction's rows leave in far fewer write RPCs than rows;
  repeated writes to a row apply in order; a conflict is reported at COMMIT with the finish LSN
  that SKIP takes, counted, and acted on by `disable_on_error`.
- `yb.orig.232_apply_batch.pl`: a backlog is grouped; same-row writes across a batch apply in
  order; a conflict mid-batch is narrowed down and reported against its own transaction; a
  worker killed with a batch open loses nothing; the commit spread splits batches.
- `yb.orig.234_apply_batch_semantics.pl`: what grouping keeps and changes; see the
  [semantics write-up](yb-logical-replication-apply-batching-semantics.md).
- `yb.orig.235_apply_batch_stress.pl`: a randomized workload over every kind of table, from a
  backlog, live, and with the worker killed while it drains.
- `yb.orig.236_apply_batch_bounds.pl`: each batch close point and limit.
- `yb.orig.239_apply_batch_growth.pl`: after a restart, batches double from one transaction.
- `yb.orig.233_apply_prefetch.pl`: windows read far fewer times than there are changes, also
  under REPLICA IDENTITY FULL; repeated, absent, inserted and moved rows; a window over two
  tables.
- `yb.orig.240_apply_batch_indexes.pl`: every kind of indexed UPDATE keeps its indexes in step;
  a window reads more than 1024 rows.
