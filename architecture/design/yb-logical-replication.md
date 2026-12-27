# Logical replication into a YugabyteDB subscriber

## Summary

`CREATE SUBSCRIPTION` on a YugabyteDB cluster, receiving from a PostgreSQL publisher or a
YugabyteDB publisher. The subscriber keeps upstream PostgreSQL's apply worker, tablesync and
protocol handling, and changes them only where a distributed database breaks upstream's
assumptions. It guarantees:

- **Exactly-once apply** across worker restarts, node failures, and a slot replaced under the
  subscription.
- **Publisher commit order** for every change applied to the subscriber.
- **One apply worker per subscription** across the cluster, with takeover by another node.
- **Upstream behavior** wherever YugabyteDB can keep it: the same SQL, catalogs, states, error
  reports and `ALTER SUBSCRIPTION ... SKIP`.

Feature detail for batching, pull mode, DDL replication and fast table copy is in linked docs.
This doc describes the target design; how the code gets there is in the
[implementation plan](#appendix-implementation-plan). Code is cited by function name.
**[inferred]** marks a claim read from the code but not confirmed by a run or a test.

## Goals and non-goals

Goals:
- Replicate from PostgreSQL into YugabyteDB, and from YugabyteDB into YugabyteDB, with
  PostgreSQL's logical replication model: publications, and subscriber tables that may differ from
  the publisher's, such as extra columns or different indexes.
- Survive any single node failure on the subscriber without losing or duplicating a change.
- Keep the code close enough to upstream that a PostgreSQL major-version merge stays mechanical.

Non-goals:
- `SEQUENCE` LSN slots on a YugabyteDB publisher ([Alternatives](#alternatives-considered)). The
  subscriber never creates one; one attached with `create_slot = false` is unsupported, not refused.
- `two_phase = true`: YB has no PREPARE TRANSACTION, so CREATE and ALTER SUBSCRIPTION refuse it.
- `REPLICA IDENTITY USING INDEX`, on either side (#1124).
- Conflict reports and counters for a replicated row that already exists (#34102); a conflict
  still fails the apply and retries, as on PG.
- Two-way replication from a YB publisher until it filters by origin (P3).
- DDL replication across databases and of global objects (design only,
  [ddl-multi-database](yb-logical-replication-ddl-multi-database.md)).
- Parallel apply of one subscription.
- A subscriber without transactional DDL, object locking and invalidation messages
  ([Alternatives](#alternatives-considered)). CREATE SUBSCRIPTION refuses without them, and an
  apply worker won't start.

## Background

### Upstream's model

A launcher starts one apply worker per enabled subscription. The apply worker streams changes
from a replication slot on the publisher, applies each remote transaction in one local
transaction, advances a replication origin to the transaction's commit end LSN, and confirms that
LSN back to the publisher once it is flushed locally. A new table is copied by a tablesync worker
at a snapshot, caught up from its own temporary slot, and handed to the apply worker through
states in `pg_subscription_rel`. Every hand-off compares LSNs.

### What upstream assumes that YugabyteDB breaks

| Upstream assumption | Why it fails on YugabyteDB |
|---|---|
| Catalogs and invalidation are node-local; workers learn of `ALTER SUBSCRIPTION` and of each other's `pg_subscription_rel` changes through sinval | Catalogs are cluster-wide, invalidation is driven by catalog version, and a receiver drops another backend's messages unless they pass a filter |
| One node runs every worker | Every node runs a launcher that sees every subscription |
| Rows have a `ctid`, and the heap maintains indexes | Rows are addressed by `ybctid`; DocDB row writes don't maintain PostgreSQL secondary indexes |
| Origin progress is durable through the commit record and checkpoints | No local WAL or checkpoints, so origin progress lives only in memory, and a worker can move to another node |
| The publisher's LSN is a byte position that every slot shares | A YB slot's LSNs are counters per slot (`SEQUENCE`) or commit hybrid times (`HYBRID_TIME`); only hybrid times mean the same on every slot |
| A table's sync slot can be named after the node's system identifier | Every YB node has its own `pg_control` |

## Design overview

```mermaid
flowchart LR
  subgraph PUB[Publisher]
    direction TB
    PGW[PG walsender]
    YBW[YB walsender] --> VWAL[virtual WAL<br/>safe time] --> CDC[CDC service]
    SQLB[YB backend<br/>pull: peek / get]
  end
  subgraph SUB[YugabyteDB subscriber]
    direction TB
    subgraph NA[node A: owner]
      LA[launcher] --> AW[apply worker]
      AW --> TS[tablesync workers]
    end
    subgraph NB[node B]
      LB[launcher]
    end
    subgraph DOCDB[DocDB]
      UT[(user tables)]
      PR[(pg_yb_replication_origin_progress)]
      LK{{advisory lock<br/>per subscription}}
      CAT[(pg_subscription,<br/>pg_subscription_rel)]
    end
    M[master] -. creates .-> PR
  end
  PGW -- stream --> AW
  YBW -- "stream; keepalive position = safe time" --> AW
  SQLB -- poll --> AW
  AW -- "rows + origin progress, one transaction" --> UT
  AW -- same transaction --> PR
  TS -- "COPY, catch-up" --> UT
  AW -. holds .- LK
  LB -. probes .- LK
  LA -. read .- CAT
  LB -. read .- CAT
```

| Component | Role |
|---|---|
| Launcher | One per node. Starts an apply worker for each enabled subscription whose lock no other node holds. |
| Advisory lock | A session-scoped YB advisory lock keyed on the subscription OID in an internal database. Being cluster-wide is what makes ownership single. |
| Apply worker | One per subscription across the cluster. Streams or polls from the publisher, applies changes to DocDB, records progress, and drives table sync. |
| Tablesync workers | One per table being synced, only on the apply worker's node. |
| `yb_system.pg_yb_replication_origin_progress` | The durable copy of each replication origin's progress: `roident → remote_lsn`. Every apply and tablesync worker has its own origin. Created by the master. |
| VWAL safe time | A hybrid time below which a YB slot's decoding session has sent every commit. It moves with every poll of the tablets, writes or not, and is sent as the keepalive position. |
| Slot restart time | The hybrid time, persisted in `cdc_state`, that a new decoding session of the slot starts from. |

A change's path, end to end:

```mermaid
sequenceDiagram
  participant P as publisher
  participant W as apply worker
  participant D as DocDB
  P->>W: BEGIN (final_lsn = commit_ht)
  P->>W: INSERT / UPDATE / DELETE
  W->>W: write by ybctid, maintain indexes, buffer
  P->>W: COMMIT (end_lsn = commit_ht + 1)
  W->>W: pre-commit: write the origin's progress (end_lsn) into the same buffer
  W->>D: commit rows and progress together
  W->>P: feedback: flush = end_lsn
```

## Detailed design

### Positions

The subscriber uses only `HYBRID_TIME` slots on a YugabyteDB publisher. On such a slot every
record of a transaction carries the transaction's commit hybrid time as its LSN: BEGIN's
`final_lsn` is `commit_ht`, and COMMIT's `end_lsn` is `commit_ht + 1`. A commit hybrid time is
the same on every slot of the publisher, so positions from different slots, nodes and worker
lifetimes compare directly, as byte LSNs do on PostgreSQL. That lets the subscriber run
upstream's LSN logic unchanged against both publisher types: `last_received`, origin progress,
`end_lsn` comparisons, and the tablesync hand-off.

| Position | What it is | PG publisher | YB publisher |
|---|---|---|---|
| `final_lsn` (BEGIN) | Where the transaction's commit record starts | WAL byte position | `commit_ht` |
| `end_lsn` (COMMIT) | Where the commit record ends | WAL byte position | `commit_ht + 1` |
| keepalive position | Nothing that ends at or before it is still to come on the slot | WAL send position | the later of the send position and the VWAL safe time, less 1 |
| `last_received` | Highest position received, from data or a keepalive | as upstream | as upstream |
| origin progress | `end_lsn` of the last transaction committed locally | durable through the commit record | durable through `pg_yb_replication_origin_progress` |
| `srsublsn` / `relstate_lsn` | A table's sync position | LSN | hybrid time, in LSN form |

A worker tells a YB publisher from PG by the `server_version` that libpq reports at connect,
which contains `-YB-`, so detection costs no query. It refuses to start if the publisher reports
none, because a YB publisher mistaken for PG would fail silently. On a YB publisher it creates
`HYBRID_TIME` slots with `yboutput`, for the subscription and for table sync; on PG, `pgoutput`
slots as upstream. `yboutput` is `pgoutput` that also streams replica identity CHANGE, a YB
table's default, which `pgoutput` refuses; it marks the columns an UPDATE left out as unchanged,
and the apply worker keeps those at their stored value. A YB publisher that doesn't allow LSN
types refuses the option with its own error, which names the flag. A slot attached with
`create_slot = false` is assumed to be `HYBRID_TIME` and isn't checked.

### Ownership and lifecycle

```mermaid
sequenceDiagram
  participant L as launcher (any node)
  participant W as apply worker
  participant D as DocDB
  participant P as publisher
  L->>L: list subscriptions
  L->>D: probe advisory lock (no wait, release at once)
  alt held by another node
    L-->>L: re-probe after takeover_probe_interval
  else free
    L->>W: start worker
    W->>D: take advisory lock (exclusive, session), 3 tries 1 s apart, else exit
    W->>D: replorigin_session_setup: load origin progress → R
    W->>P: START_REPLICATION from R
    W->>W: apply loop
  end
```

- **Probe.** The launcher's probe (`YbProbeSubscriptionOwnedElsewhere`) is a no-wait acquire and
  an immediate release, so it never holds the lock. A subscription found held is not probed again
  for `yb_subscription_takeover_probe_interval_ms` (60 s), which bounds a takeover.
- **Lock.** The worker takes the lock itself (`yb_acquire_subscription_lock`), because two
  launchers can both see it free; the loser exits after three attempts.
- **Origin.** Origin memory is per node, so a worker never trusts the progress it finds there.
  `replorigin_session_setup` loads the origin's durable row, or resets progress when there is
  none. Origin IDs come from `pg_replication_origin`, a cluster-wide catalog, so a row means the
  same on every node. Origins are never checkpointed: `StartupReplicationOrigin` removes any
  checkpoint file an older binary left, so a rollback can't load stale progress.
- **Tablesync locality.** Tablesync workers run only on the owner's node. On a normal or ERROR
  exit, `yb_apply_worker_onexit` stops them *before* releasing the lock; otherwise another node
  could start a second tablesync worker for a table whose first one still held its slot. A signal
  kill restarts the postmaster, which takes them down too. A tablesync worker also exits on its
  own when no apply worker owns the subscription on its node (`YbExitIfNoApplyWorker`).

```mermaid
sequenceDiagram
  participant A as node A apply worker
  participant TA as node A tablesync
  participant D as DocDB
  participant LB as node B launcher
  participant B as node B apply worker
  A->>TA: stop (before_shmem_exit)
  A->>D: release advisory lock
  Note over LB: within takeover_probe_interval
  LB->>D: probe: free
  LB->>B: start
  B->>D: take lock, load origin progress
  B->>B: resume after the last committed transaction
```

When the owner's node dies, the lock is freed when DocDB expires the dead session **[inferred:
the expiry path is outside the subscriber code]**.

**Catalog freshness.** Subscriptions require cluster-wide object locking and invalidation
messages: without them or transactional DDL, CREATE SUBSCRIPTION refuses, and an apply worker logs
a WARNING and exits, to be retried by the launcher. Object locking counts only when it
is global for the transaction (`YBCUsingObjectLocksGloballyForCurrentTxn`), not just on for this
node: before upgrade finalize, or with `disable_global_object_locks`, another node's DDL would not
wait for this worker's locks. With them, every backend applies other nodes' DDL invalidations in
`AcceptInvalidationMessages`, so upstream's own paths see a cross-node ALTER, DISABLE or DROP;
there is no poll.
- **Sinval.** Subscription catcache messages, and a whole-catalog flush of `pg_subscription` or
  `pg_subscription_rel`, pass the cross-process filter (`YbIsCrossProcessInvalMessage`), which
  restores upstream's tablesync → apply coordination. In per-database catalog version mode,
  `SICleanupQueue` resets a lagging logical replication worker rather than drop one of these
  messages. Other lagging backends are not reset: a reset would fail their open transaction,
  while a missed subscription message only leaves a cache entry stale.
- **Local DDL.** Object locking keeps a subscriber-local ADD COLUMN or TRUNCATE from committing
  while a worker's transaction writes the table: the DDL waits for the worker's relation lock, as
  on PG, and the worker's next lock acquisition applies the DDL's invalidations.

**Catalog writes** are split by who has to act on them. `pg_subscription_rel` state is consumed
only on the writer's node, so it is plain DML (`YB_BEGIN_NON_DDL_SYS_TABLE_WRITE`), as are writes
inside DDL that already bumps the version. The workers' writes to `pg_subscription` bump the
catalog version and join the worker's transaction:
- `DisableSubscription`, so the owner exits once the change reaches it;
- `UpdateTwoPhaseState`, because a later worker on any node reads `two_phase`;
- the `subskiplsn` reset, which commits with the skipped transaction, so that a row another node
  cached can't write the old value back.

Each of the three takes the subscription's object lock before it reads the row
(`YbLockSubscriptionForUpdate` in the first two; upstream's `clear_subscription_skip_lsn` already
locks first). YB writes back every column of an updated catalog row, and under object locking a
catalog write gets no write-write conflict check, so a row read before the lock would silently
undo an `ALTER SUBSCRIPTION` that commits while the write waits, where PG would fail with "tuple
concurrently updated". The lock orders the write after the ALTER, and acquiring it applies the
ALTER's invalidations, so the read sees it.

**DROP and REFRESH.** `DROP SUBSCRIPTION` requires a disabled subscription, unlike PG: DROP can
stop workers only on its own node and then drops the slot with WAIT, so it would hang if the owner
ran elsewhere. Disabled, the owner exits once the DISABLE reaches it, and the WAIT covers it. A REFRESH
that removes a table still syncing must stop that table's tablesync worker, so it runs only on the
owner's node and fails fast elsewhere.

### Applying a change to DocDB

`ExecSimpleRelationInsert`, `ExecSimpleRelationUpdate` and `ExecSimpleRelationDelete` branch to a
YB implementation for YB relations. The upstream apply code around them is unchanged.

```mermaid
flowchart TD
  C[UPDATE or DELETE from the publisher] --> R["read the row: PK index, or upstream's rules<br/>(usable index under REPLICA IDENTITY FULL, else seq scan)"]
  R --> M{found?}
  M -- no --> LOG["upstream's LOG report and<br/>update_missing / delete_missing counter"]
  M -- yes --> KC{key changed?}
  KC -- yes --> DI["delete + insert (YBCExecuteUpdateReplace)"]
  KC -- no --> W["write the sent columns;<br/>update only the indexes whose columns changed"]
```

- **Read first, as upstream.** Every UPDATE and DELETE reads the local row before writing it, and
  a row the read doesn't find takes upstream's not-found branch. Writing blind when nothing needs
  the stored row would save that read, but needs its own eligibility rules, a rows-affected count
  to report a missing row, and changed `ExecSimpleRelationUpdate`/`Delete` signatures: about 370
  lines of YB code. Unbatched, the read costs about 40% of UPDATE and DELETE throughput (about
  1,050 and 1,130 rows/s against 1,750 and 2,025 on one devserver); apply batching's
  lookup windows read a batch's rows together, and one-row UPDATEs and DELETEs then apply 16 to 21
  times faster than unbatched ([results](yb-logical-replication-apply-batching.md#results), one node).
- **Lookup.** No dirty-snapshot wait and no tuple lock; the primary key is the only index-based
  replica identity.
- **UPDATE** writes only the columns the publisher sent, so subscriber-only columns keep their
  values. A partitioned target is read whenever a column is unsent, because NOT NULL is judged
  from the root while a leaf may be stricter.
- **Secondary indexes** are maintained by the apply path. An UPDATE of a row it read writes only
  the indexes whose columns changed, decided as an SQL UPDATE decides it
  (`YbComputeModifiedColumnsAndSkippableEntities`, `YbExecUpdateIndexTuples`). Old and new values
  are compared by their stored bytes, as upstream's HOT check (`heap_attr_equals`) does, so a
  mismatch can only cost an extra index write. The new row is formed as a stored row first,
  otherwise the 4-byte varlena headers in the message would make every text column compare as
  changed. A key change deletes and re-inserts every entry.
- **Conflicts.** A replicated INSERT or UPDATE that hits an existing key fails with DocDB's
  duplicate-key error and retries as on PG.
- **Read time.** The local tserver picks each apply transaction's read time from its own clock.
  Left to the tablet it is the tablet's safe time, which an operation still in flight there can hold
  below the worker's previous commit, and a write to a row that commit wrote then fails with a
  conflict or a read restart.
- **Error context.** Workers keep the PG error context on DocDB errors
  (`yb_keep_docdb_error_context`), so it names the failing change and carries the finish LSN that
  `ALTER SUBSCRIPTION ... SKIP` needs. SKIP isn't checked against node-local origin progress.
- **TRUNCATE** (only a PG publisher sends one) is a version-bumping DDL that joins the apply
  transaction.
- **Commit timestamps.** A YB row has no `xmin`: the value read in its place is the formed
  tuple's length header, which would match an unrelated local transaction. So upstream's lookup
  of the local row's commit timestamp (`GetTupleTransactionInfo`, with `track_commit_timestamp`
  on) reports none for a YB row, and `update_origin_differs` and `delete_origin_differs` aren't
  reported for YB tables.

### Durable progress and restart

Upstream makes a replication origin's progress durable through the commit record and
checkpoints. YB keeps upstream's origins and gives them a durable copy instead:
`yb_system.pg_yb_replication_origin_progress`, an ordinary YSQL table in the internal `yb_system`
database, keyed by `roident` and holding the origin's `remote_lsn`. The master creates it in a
background task when `ysql_yb_enable_pg_subscription` is set
(`YsqlManager::ReplicationOriginProgressBgTask`). Postgres reaches it the way LISTEN/NOTIFY
reaches `pg_yb_notifications`, through a hand-built relation (`yb_origin_progress.c`), so its
write is buffered with the applied rows instead of costing a round trip. All of this lives in
`origin.c`; `worker.c` and `tablesync.c` have no exactly-once code of their own.

- **Commit.** A pre-commit transaction callback writes the session origin's `origin_lsn` when it
  moves forward. Pre-commit runs after the transaction's last write and before
  `YBCCommitTransaction()`, so the progress commits or aborts with the rows it describes.
  `RecordTransactionCommit()` runs after the DocDB commit and still advances the in-memory copy.
- **`replorigin_advance`** with `wal_log` writes the row where upstream writes a WAL record:
  forward only, unless `go_backward`. Tablesync's advance to S + 1 uses it, in a transaction of
  its own before the copy.
- **Load.** `replorigin_session_setup` loads the row, or resets progress when there is none.
- **Delete.** Creating and dropping an origin delete its row, so DROP SUBSCRIPTION and a table
  reaching READY clean up through upstream's origin drops.

```mermaid
sequenceDiagram
  participant W as apply worker (any node)
  participant D as DocDB
  participant P as publisher
  W->>D: replorigin_session_setup: load origin progress → R
  W->>P: START_REPLICATION from R
  P-->>P: drop transactions with commit_lsn < R
  P->>W: transactions after R
  W->>D: apply, commit rows and new progress together
```

A restarted worker on any node starts streaming from R, and the walsender drops every transaction
that commits below it (`yb_decode.c`). A transaction applied before the restart ends at or below
R, so it commits below R and never comes back: the subscriber needs no check of its own on
BEGIN. This is upstream's restart path, with a durable origin under it.

With `yb_enable_pg_subscription` on and no progress table (the master lacks the gflag), writing
progress is an ERROR that names `ysql_yb_enable_pg_subscription`, and the worker retries until the
master creates the table. A subscriber never runs without exactly-once. With the setting off,
origin progress stays in memory, as before.

### Feedback and an idle publisher

`send_feedback` reports `write` as the last position received, and `flush` and `apply` as the
`end_lsn` of the last transaction committed locally, as upstream. When nothing is pending,
upstream reports the received position as flushed too. To a YB publisher it doesn't: mid-way
through a transaction the received position is already that transaction's commit hybrid time, and
the VWAL takes a flush of C as confirming every transaction that commits at or before C
(`CalculateRestartLSN`). So a YB publisher is told only the end positions of local commits, and,
with nothing pending, the keepalive position.

Upstream confirms only at the end of the receive loop, which it doesn't reach while data keeps
arriving, and answers a keepalive's reply request only when it gets to that message in the stream.
Apply on YB is much slower than decoding, so a backlog that takes longer than the publisher's
`wal_sender_timeout` to apply would lose its connection and resume after an error. The worker
also confirms between and inside transactions, at most once per `wal_receiver_status_interval`
(`yb_send_drain_feedback`). Inside a transaction this acknowledges nothing early: a YB publisher's
flush position comes only from local commits, and a PG one's change LSNs are below their own
transaction's commit.

Upstream's walsender reports its send position in keepalives, which stays put while the
publisher is idle. A table waiting to pass a position, such as one in SYNCDONE, would then wait
for the next write. On a `HYBRID_TIME` slot the walsender reports the VWAL's safe time instead
when it is later (P1), so upstream's `last_received` advances while the publisher is idle.
A keepalive is due only after half of `wal_sender_timeout`, so while a table waits for a position
the worker asks for one every 200 ms, with upstream's reply-requested status update.

The VWAL's safe time is the commit time of the last record it took from its merge queue, a commit
or a tablet's safepoint. It takes a record only once every tablet's next record is in the queue,
ships in commit order, and drops any record that arrives later committing below the safe time, so
every transaction committing below it has been sent. It starts at the slot's restart time and
moves with every poll of the tablets, whether or not anything was written.

```mermaid
sequenceDiagram
  participant V as VWAL
  participant S as walsender
  participant W as apply worker
  Note over V: no writes: a poll of the tablets<br/>moves the safe time to T
  V->>S: empty response, safe_time T
  S->>W: keepalive, position max(sentPtr, T) − 1
  W->>W: last_received := max(last_received, T − 1)
  W->>W: process_syncing_tables(last_received)
  W->>S: feedback: nothing pending, flush = T − 1
```

- `GetConsistentChangesResponsePB` carries `safe_time`, the VWAL's safe time after the response.
  An older tserver, or one with `cdcsdk_update_restart_time_when_nothing_to_stream` off, sends
  none, and the walsender then reports `sentPtr − 1`, as upstream.
- A response's safe time covers rows still in pggate's batch, so the walsender adopts it only once
  that batch has been read: when the next response is fetched, or at once for an empty response.
  No signal for the first poll round is needed: until every tablet has been polled the VWAL takes
  nothing from its queue, so the safe time is still the restart time.
- The position is the safe time less 1, because a record may still commit exactly at it.
- Confirming such a position when nothing was sent since the last confirmation writes nothing on
  the publisher: `CalculateRestartLSN` finds no unacknowledged transaction.
- The slot's restart time was used first. It is also a correct bound, but the VWAL moves it at most
  once per `cdcsdk_update_restart_time_interval_secs` (60 s) and only after the client confirmed
  everything sent, so an idle table waited up to a minute for READY, and pull mode, whose peeks
  confirm nothing, couldn't use it at all.

### Table synchronization

```mermaid
stateDiagram-v2
  [*] --> INIT: CREATE / REFRESH
  INIT --> DATASYNC: tablesync
  DATASYNC --> DATASYNC: retry, after the failed copy rolled back
  DATASYNC --> FINISHEDCOPY: copied at snapshot S
  FINISHEDCOPY --> SYNCWAIT: tablesync (shared memory)
  SYNCWAIT --> CATCHUP: apply sets target = max(S + 1, last_received)
  CATCHUP --> SYNCDONE: tablesync reaches target, at X
  SYNCDONE --> READY: apply's last_received >= X
  READY --> [*]
```

On a YB publisher the snapshot name returned by `CREATE_REPLICATION_SLOT` is a hybrid time S,
and the COPY reads at exactly S, so it holds every commit with `commit_ht <= S`: in LSN form,
every commit with `end_lsn <= S + 1`. S + 1 is the tablesync worker's start position. The YB
walsender reports `0/2` as every slot's consistent point, so `libpqrcv_create_slot` parses S from
the snapshot name, refuses a missing or invalid one, and returns S + 1.

On YB, `replorigin_advance(S + 1)` commits in a transaction of its own before the copy starts,
where upstream runs it in the copy's transaction. Under object locking a lock lasts until its
transaction commits, even after the backend releases it, and the advance takes a lock on the
shared `pg_replication_origin`. Inside the copy's transaction that lock would last the whole copy,
and no other table's sync could create its origin, nor any CREATE SUBSCRIPTION finish, anywhere in
the universe. A tablesync worker that restarts after FINISHEDCOPY loads the origin's row and
resumes its catch-up from S + 1, never from 0. A copy that fails leaves the table in DATASYNC; its
retry creates a new slot and moves the origin to that slot's S + 1, backward if need be. From there
the hand-off is upstream's.

```mermaid
sequenceDiagram
  participant A as apply worker
  participant T as tablesync worker
  participant P as publisher
  T->>P: CREATE_REPLICATION_SLOT → snapshot S
  T->>T: advance origin to S + 1, own transaction
  T->>P: COPY at S
  T->>T: commit the copy and FINISHEDCOPY
  T->>T: SYNCWAIT
  A->>T: CATCHUP, target = max(S + 1, last_received)
  T->>P: stream from its slot: commits after S
  T->>T: SYNCDONE at X >= target
  Note over A: skips the table's changes until SYNCDONE,<br/>then applies those with final_lsn >= X
  A->>A: READY once last_received >= X
```

- **Slot name.** `ReplicationSlotNameForTablesync` ends the name with the universe UUID instead
  of `GetSystemIdentifier()`. The universe UUID is the same on every node, never changes, and
  differs between clusters, which is all the suffix is for.
- **Origin.** The tablesync origin's advance commits in its own transaction before the copy, so
  a long copy doesn't hold `pg_replication_origin` and block other tables' copies.
- **Write buffering.** `copy_table()` buffers the COPY's writes, as a client's COPY gets through
  `ProcessUtility`; unbuffered, each row was a waited RPC. 1M narrow rows copy in 8.2 s with
  369 write RPCs, against 7.2 s for a client COPY of the same rows; unbuffered, they ran at about
  1,200 rows/s.
- **Copy mode.** How the COPY commits decides what a failed copy leaves behind, so it decides
  which targets a sync can accept. Layer 4's copy is transactional, as upstream's: no YB code
  cleans up after a failed copy, and the target table needs no checks. Layer 5b adds the
  tablesync fast path, a batched copy, as a performance option, off by default.

| | `transactional` (layer 4; the default) | `batched`, the tablesync fast path (layer 5b) |
|---|---|---|
| Commits | Once, with FINISHEDCOPY, as upstream: `copy_table()` passes `ROWS_PER_TRANSACTION 0`, which also keeps the COPY off the colocated non-transactional path, whose writes a rollback wouldn't undo | Every `yb_default_copy_from_rows_per_transaction` rows (20,000) |
| A failed copy | Rolls back; the retry starts from what the table held before | Leaves rows; a worker that starts in DATASYNC empties the table by a TRUNCATE rewrite (`YbRemovePartialCopy`) before copying again |
| Target table | As upstream: may hold rows, may be shared with another subscription | Must be empty, and replicated into by no other subscription, when the sync enters DATASYNC; CREATE SUBSCRIPTION and REFRESH PUBLICATION refuse otherwise |
| Rows visible during the copy | No | Yes |
| Limits | One distributed transaction holds the whole table and must commit within the publisher's retention (`cdc_intent_retention_ms`, 8 h); the target's lock lasts the copy, as upstream. The size it handles is not measured | The whole copy must still finish within the retention ([limitation 1](#limitations-and-future-work)) |
| For | Upstream's behavior; typical tables | YB-to-YB copies of tables of hundreds of GB, and the base for [fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md)'s parallel copy, whose streams commit separately |

The fast path was built first, as layer 4 (#41216), and moved to its own layer after the TAP suite so
that layer 4 changes little upstream code: its cleanup, its refusals and the locks they need come
to about 380 lines in `tablesync.c` and `subscriptioncmds.c`.

**Choosing the mode (open).** Layer 5b is switched today by a GUC, `yb_tablesync_fast_path`, which
is not safe to ship: the mode must not change between a failed copy and its retry, and a GUC can.
Turned on after a failed transactional attempt, the retry empties the table and deletes the
user's own rows; turned off after a failed batched attempt, the retry copies on top of the partial
rows and fails on duplicate keys every time. Two safe switches are kept open:

| | Per-table storage option | Per-subscription option |
|---|---|---|
| Form | `ALTER TABLE t SET (yb_tablesync_fast_path = on)` on the target, a reloption like `yb_auto_analyze_enabled` | `CREATE SUBSCRIPTION ... WITH (yb_copy_mode = 'batched')`, shaped like upstream's `streaming` or `two_phase` |
| Kept fixed during a sync | ALTER TABLE refuses to set or reset it while the table is in INIT or DATASYNC for any subscription | ALTER SUBSCRIPTION refuses to change it while any of the subscription's tables is in INIT or DATASYNC |
| Granularity | Per table: the fast path's rules (empty target, one subscription, emptied before a retry) apply only to the tables that ask for it; the rest of the subscription copies as upstream | Per subscription: the rules apply to every table it syncs |
| Cost | About 40 lines: the reloption, the ALTER TABLE refusal, the read in `tablesync.c`. No catalog change; pg_dump and backups carry it | A `pg_subscription` column, so a YSQL catalog migration, a new initial catalog snapshot and upgrade and rollback handling; option parsing in CREATE and ALTER, `GetSubscription`, pg_dump. About 100 lines plus the migration |

Rejected: a GUC set per role or database (still changes between attempts), and recording the mode
in `pg_subscription_rel` (a YB marker in `srsublsn` or a new sync state, which bends upstream's
state machine).

### Apply batching

Without batching, apply makes one waited RPC per row write, index entry, lookup and origin progress write,
and commits once per remote transaction. With it, a transaction's writes are buffered in pggate;
consecutive received transactions are grouped into one local REPEATABLE READ transaction, whose
commit writes the origin's progress once, at the batch's last `end_lsn`; and the rows that queued
UPDATEs and DELETEs need are read per lookup window. A window is the messages already received, up
to about one pggate buffer of writes (`ysql_session_max_batch_size` keys); it reads one
`ybctid`-bound scan per table, all sent before any is waited for, with rows capped at 16MB. It
covers only tables the local transaction has already written and that have no apply trigger;
partitioned tables, partitions, and tables without a primary key or with another replica identity
are read one row at a time. A row a lookup doesn't find is reported as missing and the change
skipped, as without batching; the absence is cached for the window, and the batch continues.

The batch has one REPEATABLE READ read point, taken when its local transaction starts. An UPDATE
or DELETE misses a row a local session committed after that point. The one exception is a commit
within `max_clock_skew_usec` (500 ms by default) of the read point, on a tablet the batch first
reads after it: that read raises "Restart read required", and the batch is retried and applies the
change. Windows read at the same read point, so they don't widen the race (limitation 14).

A buffered failure is logged and the worker exits. Every worker applies its first transaction
unbuffered, so a real conflict reports from its change, and its batches then grow 1, 2, 4, … up to
the limit; a failing transaction is reached unbuffered after about log2(position) + 2 restarts.
While a table of the subscription isn't READY, transactions are still buffered but no batch forms:
the batch closes at each COMMIT, and a single buffered transaction's error doesn't make the worker
exit, so it can't restart a copy. The transaction `subskiplsn` names is skipped on its own: the
batch closes at its BEGIN. A tablesync worker buffers its catch-up but never groups it.
Detail: [apply-batching](yb-logical-replication-apply-batching.md); what grouping changes versus
upstream: [apply-batching-semantics](yb-logical-replication-apply-batching-semantics.md).

```mermaid
flowchart TD
  B[BEGIN received] --> J{"can join the open batch?<br/>buffered, shared catalog version unchanged,<br/>within the commit spread, not the skip transaction"}
  J -- no --> C1[close the batch: commit rows + progress] --> O[open a new batch]
  J -- yes --> A[apply into the batch]
  O --> A
  A --> E[COMMIT received]
  E --> L{"txns or delay limit, deferred trigger events,<br/>a table not READY, a TRUNCATE ran,<br/>or tablesync worker? or nothing more queued"}
  L -- yes --> C2[close the batch] --> F[feedback: flush = batch's last end_lsn]
  L -- no --> B
```

Any shared catalog version change closes the batch, so every ANALYZE does too. Only a keepalive
that asks for a reply closes the batch, and only outside a remote transaction; other keepalives
pass, through a window too. A keepalive may advance `last_received` while a batch is open, but
feedback skips the `recvpos` echo while the batch holds transactions, so it reports the last batch
commit, and `ProcessSyncingRelations(last_received)` runs only after the batch closes.

### Pull mode

With `yb_subscription_pull_mode`, the apply worker polls its slot over an ordinary connection
instead of holding a walsender for its whole life. It's a second transport behind the walreceiver
interface; the apply loop, batching and error handling are unchanged. YB publisher with P4 only;
tablesync workers still stream. Detail: [pull-mode](yb-logical-replication-pull-mode.md).

```mermaid
sequenceDiagram
  participant W as apply worker
  participant P as publisher (SQL)
  loop every poll
    W->>P: read current hybrid time H, then pg_logical_slot_peek_binary_changes
    P->>W: rows from the slot's confirmed position, then H as a last row
    W->>W: drop rows below the last end taken (starts at R), apply
    W->>W: H as a keepalive position
    W->>P: pg_logical_slot_get_binary_changes up to flush
  end
```

H is a keepalive position only because of P4: the get/peek loop stops at an empty response once
P1's safe time has reached the call's start, instead of after three empty responses, which could
return nothing while the slot has changes. P4 also lets an idle `get`
move the slot's restart time to that safe time, so an idle pull-mode slot releases retention. The
worker refuses pull mode against a publisher that doesn't advertise P4.

### DDL replication

With `yb_subscription_replicate_ddl`, an insert into the publisher's
`yb_xcluster_ddl_replication.ddl_queue` is applied and then executed in the same local
transaction. Detail: [ddl](yb-logical-replication-ddl.md).

```mermaid
sequenceDiagram
  participant P as publisher
  participant W as apply worker
  participant T as tablesync workers
  participant D as DocDB
  P->>W: BEGIN, rows, INSERT into ddl_queue, COMMIT
  W->>T: wait: every table that started its copy is READY
  W->>W: end catch-up before the DDL
  W->>D: execute the DDL in the apply transaction
  W->>D: commit rows, DDL and progress together
  opt ALTER PUBLICATION added tables
    W->>D: commit any open batch
    W->>W: exit, so the walsender rereads its tables
  end
```

A YB walsender reads its publication's tables only when it starts, so a replayed `ALTER
PUBLICATION` that adds tables makes the apply worker exit after the commit, committing any open
batch first. Open: the walsender may already refresh its table list on an explicit `ALTER
PUBLICATION` (`yb_virtual_wal_client.c`) **[inferred]**, which would leave the restart only a
safety net.

Inside a batch, a replayed DDL is handled as a TRUNCATE (proposed; the old layer ran it in the
middle of a batch). Before running it the worker sends what is buffered, the rest of its transaction is applied unbuffered, and the batch closes at
its commit. A `ddl_queue` INSERT should also end a lookup window (proposed: layer 7 adds it; layer
6 ends a window at it only when it is the table's first change in the local transaction), so rows
read before the DDL never serve a change after it, which a rewrite, TRUNCATE or dropped column
would make stale.

## Correctness

### Failure model

The subscriber must keep its guarantees through:
- an apply or tablesync worker exiting at any point: an ERROR, DISABLE, ALTER, a disconnect, or a
  kill;
- a subscriber node dying, and the subscription moving to another node;
- a network partition between a subscriber node and the rest of its cluster;
- the publisher resending transactions the subscriber already applied, after any reconnect;
- the slot replaced under the subscription (`ALTER SUBSCRIPTION ... SET (slot_name)`, or dropped
  and recreated under its name);
- an idle publisher, for any length of time.

DocDB transactions are assumed atomic and durable, and a YB publisher's VWAL is assumed to emit
commits in strictly increasing hybrid time, shipping everything that shares a commit time as one
transaction.

### G1. One apply worker per subscription

**Invariant 1.1: at most one apply worker per subscription runs in the cluster.** A worker applies
only while it holds the subscription's advisory lock, taken exclusively and scoped to its session,
and DocDB grants an exclusive advisory lock to one session at a time. The launcher's probe is only
an optimization: a stale result can delay a start but can't start a second owner, because the
worker takes the lock itself. The lock outlives a dead holder only until DocDB expires its
session. A partitioned owner whose session expires while its process keeps running isn't stopped
by the lock **[inferred]**; invariant 3.6 keeps it from corrupting data.

**Invariant 1.2: tablesync workers run only on the owner's node.** They're started only by the
apply worker, on its node, and stopped before the lock is released, or by the postmaster restart
that a kill causes. Two tablesync workers for one table would both stream from its sync slot.

**Invariant 1.3: a worker acts on the catalog as of its current transaction.** Other nodes' DDL
reaches it as invalidations, applied whenever it takes a lock, and object locking keeps
subscriber-local DDL on a table from committing while the transaction writes it. A catalog row a
worker writes is read only after it holds the subscription's lock, so the write never undoes
another node's ALTER.

### G2. A change is applied as upstream would apply it

**Invariant 2.1: applying a change leaves the row and its indexes as upstream would.**
- The apply path reads the row first, as upstream does, then deletes the old index entries and
  inserts the new ones for the indexes whose columns changed, which is what heap index
  maintenance does upstream. A column counts as changed unless its stored bytes are identical, so
  an index is never left stale.
- A key change as delete plus insert in one transaction is equivalent to upstream's UPDATE that
  moves the tuple.

**Invariant 2.2: a missing row is reported as upstream reports it.** The read finds whether the
row exists, and upstream's not-found branches report `CT_UPDATE_MISSING` and `CT_DELETE_MISSING`
at upstream's level and count them.

Apply also keeps upstream's race, batched or not. A local session can commit a row after the
apply transaction's lookup missed it, and nothing rechecks the miss at commit: REPEATABLE READ
doesn't read-lock an absent key. So the change is reported as missing and skipped, as on PG. A
batch widens the window, since its lookups read at the batch's read point. Locking each missed key at
commit would close it, but it turns a skipped change into a failed transaction, so it is left to
a layer of its own rather than batching (limitation 14).

### G3. Exactly-once and commit order

Let R be the durable progress of the worker's replication origin.

**Invariant 3.1: R commits atomically with the rows it describes.** The pre-commit write is in the
apply transaction's write buffer, so DocDB commits or aborts both. One worker (G1) applies transactions
in the order the publisher sends them, which is commit order. So after any failure, the rows of
every transaction with `end_lsn <= R` are committed, and no transaction past R has left a row
behind.

**Invariant 3.2: R never moves backward.** The pre-commit write and `replorigin_advance` write
only a larger position; only an explicit `go_backward` advance, as from
`pg_replication_origin_advance`, lowers it. A skipped transaction still commits locally and records
its position.

**Invariant 3.3: a position means the same on every slot.** On a `HYBRID_TIME` slot a
transaction's LSNs are its commit hybrid time, which every slot of the publisher reports alike. So
R, recorded on one node, in one worker lifetime, against one slot, is a valid start point for any
later worker on any node, and for a replaced slot. This holds only on `HYBRID_TIME` slots, which
is why the subscriber creates no other kind, and why the apply worker refuses a `SEQUENCE` slot
attached with `create_slot = false` (`yb_check_slot_lsn_type`): there R would filter the wrong
transactions, silently.

**Invariant 3.4: feedback confirms only what is durable.**
- `flush` is the `end_lsn` of the last local commit, or the keepalive position when nothing is
  pending.
- A keepalive position E promises that no commit with `end_lsn <= E` is still to come on the
  slot (3.5). With nothing pending, every such commit was received and committed locally.
- The transaction being received is never confirmed: every record of it carries its commit LSN,
  and the VWAL counts a transaction confirmed only once its commit LSN is.
- Confirming a keepalive position can move the slot past the last commit, which is correct: there
  is no commit between them.

**Invariant 3.5: a keepalive never runs ahead of a later commit.** The position is the later of
`sentPtr − 1`, which is at or above every commit already sent, and the safe time less 1 of a
response whose rows have all been read. Every transaction committing below that safe time was in
that response or an earlier one, and the VWAL drops any record arriving later that commits below
it. The decoder raises an ERROR if a record ever arrives at or below a position a keepalive
reported.

**Argument.** Take any remote transaction T with `end_lsn` E.
- If the worker stops before T commits locally, T's rows and the origin's advance to E abort
  together (3.1). R < E, so T's commit is not below R and START_REPLICATION doesn't filter it: it
  is applied after the restart, once.
- If T committed locally, R ≥ E (3.1, 3.2). Any later worker, on any node and any slot (3.3),
  starts at R, and T commits at E − 1 < R, so the walsender drops it.
- The publisher never discards a transaction that isn't in DocDB yet (3.4, 3.5), so nothing the
  subscriber still needs is lost.

Order follows: one worker applies in the order received, and every dropped transaction was
committed earlier, in order.

**Invariant 3.6: two owners can't both apply a transaction [inferred].** If a partitioned owner
outlives its lock (1.1), both workers write the same origin's row in every apply transaction.
DocDB lets at most one of two overlapping transactions that write the same row commit; the loser
errors, its worker restarts, and it reads the winner's R.

### G4. Table sync loses and duplicates nothing

**Invariant 4.1: each of a table's commits lands exactly once.** Positions on the tablesync slot
and the apply slot are both commit hybrid times (3.3), so these ranges are disjoint and cover
every commit:

| Commit | Applied by | Why |
|---|---|---|
| `commit_ht <= S` | the COPY | the COPY reads at S |
| `S < commit_ht < X` | the tablesync worker | its slot starts after S, and it reaches SYNCDONE only once its position reaches X |
| `commit_ht >= X` | the apply worker | `should_apply_changes_for_rel` applies the table's changes once it is SYNCDONE and `final_lsn >= X` |

The middle row needs the tablesync worker to have applied everything below X. It reaches X either
by committing a transaction whose `end_lsn` is X, or through a keepalive position X, which
promises nothing below it is still to come on its slot (3.5). `last_received` takes the maximum,
so a keepalive can't pull it below a commit already applied. This is upstream's argument with
byte LSNs. On a `SEQUENCE` slot it fails: the two slots' counters are unrelated.

**Invariant 4.2: the apply worker's position is never behind what it applied.** After a restart
its position starts at R (G3), so it never answers SYNCWAIT with a position below transactions it
already skipped as the tablesync worker's.

**Invariant 4.3: a resumed tablesync worker never catches up from below its copy.** Its origin's
advance to S + 1 commits before the copy starts, so by FINISHEDCOPY the origin is at S + 1; a
worker that restarts after FINISHEDCOPY loads it back and can't reach SYNCDONE at or below S. A
copy that fails restarts from DATASYNC with a new slot and moves the origin to that slot's S + 1.
Either way it never reaches SYNCDONE at or below the copy's S, which would hand the apply
worker a transaction the copy already holds.

**Invariant 4.4: a retry starts from what the table held before the first attempt,** so it neither
duplicates rows nor hits a unique key: a copy that fails rolls back.

**Invariant 4.5: a sync finds its slot from any node.** The name depends only on the
subscription, the table and the universe.

### G5. Batching, pull mode and DDL keep G3

**Batching.** A batch is a contiguous run of remote transactions committed atomically with one
origin advance, so 3.1 and 3.2 hold per batch and G3's argument is unchanged. While a batch is open
its transactions are pending, so `flush` stays at the last closed batch, and a keepalive is taken
only between batches. Grouping does change some apply semantics; the most serious is that an
UPDATE or DELETE can miss a row that a local session committed after the batch's read point, which
is then reported as missing and skipped, as an unbatched miss is. The full list is in
[apply-batching-semantics](yb-logical-replication-apply-batching-semantics.md).

**Pull mode.** A peek always starts at the slot's confirmed position, so START_REPLICATION's
filtering isn't available; the transport drops every row below the end of the last transaction it
handed to apply, starting at R, and G3 holds with that check alone. This is the one place the
subscriber checks R itself. `get` consumes only up to `flush`. H is read before the peek, and with
P4 a peek returns every commit made before it started, so every transaction ending at or before H
is in the result or already confirmed; a poll cut short by its row limit reports no H.

**DDL replication.** The DDL runs in the apply transaction, so it, the rows around it and the
origin's progress commit or roll back together, and a committed DDL is filtered like any
transaction below R. Replayed DDL and table sync don't interleave:
- a copy starts only once the apply worker has passed the copy's snapshot;
- a DDL runs only when no table that has started its copy is short of READY;
- catch-up never crosses a DDL.

## Alternatives considered

**Supporting `SEQUENCE` slots.** A `SEQUENCE` slot's LSNs are counters the VWAL recomputes from
the slot's restart point on every reconnect: stable for a resent transaction, but meaningless on
another slot. Supporting them needs a second position tracked beside the LSN (commit hybrid
times), raw commit times from the publisher (`ysql_yb_use_commit_time_ht_in_replication`) to
recognize a resent transaction, a slot-type check before every resume, and a full resend on every
restart. Progress recorded on one slot also silently dropped a new slot's first transactions.
`HYBRID_TIME` slots remove all of that and let upstream's LSN logic run unchanged. Nothing makes
`SEQUENCE` the better choice for a subscriber.

**A subscriber-owned progress table.** An earlier design had the apply worker upsert
`(subid, relid) → end_lsn` in its own table and skip resent transactions on BEGIN. It works, but it
duplicates what upstream's origins already do, adds exactly-once code to `worker.c` and
`tablesync.c`, and needs its own cleanup on REFRESH and DROP. Persisting the origin instead keeps
upstream's restart path: START_REPLICATION from the origin's progress, with nothing to skip.

**Keeping progress in a catalog.** A column of `pg_subscription` or `pg_subscription_rel` would be
written by every apply commit. That makes every apply transaction also write the system catalog,
and a catalog write either bumps the catalog version, invalidating every backend's caches, or
needs the non-DDL path on every commit. An ordinary table in `yb_system` is written in the same
transaction as the rows and buffered with them.

**Keeping a commit hybrid time beside the LSN.** The old design tracked `commit_ht` in the
progress row and in shared memory (`yb_last_commit_ht`, shown in `pg_stat_subscription`), and took
the safe time from the keepalive's timestamp field. With `HYBRID_TIME` slots the LSN already is
the hybrid time, so the parallel tracking, its catalog migration, and the heuristics for seeding it
after a restart go away.

**Choosing the owner through the master.** A master-assigned owner would need new master state, an
RPC, and failure detection for workers. The advisory lock already gives exclusive ownership and is
released when its session dies, and every node's launcher can probe it cheaply.

**Stopping a remote owner from DROP.** DROP could signal the owner's node to stop its workers. That
needs a cross-node signal path; requiring DISABLE first uses the invalidation that every owner
already acts on.

**Supporting both DDL modes.** Without transactional DDL and object locking, a worker needs a
separate DDL transaction for TRUNCATE with its own error recovery, a loop that catches up on DDL
committed between its catalog check and its write, catalog-version reporting so that CREATE INDEX
waits for it, and the removal of a leftover origin when a copy is retried. Upstream's lock
assertions also don't hold, because a lock isn't recorded locally. Object locking gives upstream's
lock semantics, so all of that goes away; it is the release default.

**Tablesync slot names.**
- No suffix: two subscriber clusters on one publisher routinely have the same subscription and
  table OIDs, so their slots would collide, which is what upstream's suffix prevents.
- The subscription's name or slot name: both can change, after which the name can't be recomputed
  for cleanup, and neither is unique across clusters.
- Storing the creating node's identifier or the slot name with the table's sync state: a catalog
  change and an upgrade path for an identity the cluster already has.
- A 64-bit hash of the universe UUID: it saves 12 characters and hides which cluster a leftover
  slot belongs to.

**xCluster instead of a subscriber.** xCluster replicates DocDB changes from YugabyteDB to
YugabyteDB. It can't receive from PostgreSQL, and it doesn't offer PostgreSQL's publication model
or subscriber tables that differ from the publisher's.

The batching, DDL and fast-copy docs each list their own rejected alternatives.

## Compatibility

- **Enabling.** Set `yb_enable_pg_subscription` as the gflag `ysql_yb_enable_pg_subscription`, not
  only through `ysql_pg_conf_csv`: the master reads the gflag to create the origin progress
  table, and without it workers stop with an error.
- **Subscriber requirements.** Transactional DDL (`ysql_yb_ddl_transaction_block_enabled`),
  object locking (`enable_object_locking_for_table_locks`) and invalidation messages
  (`ysql_yb_enable_invalidation_messages`), the release defaults. Debug builds default the first
  two to off, so the tests turn them on. Object locking must also be global: not before the
  `yb_enable_global_object_locking_infra` AutoFlag is promoted at upgrade finalize, and not with
  `disable_global_object_locks`; transactional DDL is off whenever object locking isn't global.
  CREATE SUBSCRIPTION refuses without all of them, and apply workers start only once all of them
  hold (`TestPgSubscriptionGlobalObjectLocks`).
- **Turning transactional DDL off with subscriptions present.** Workers don't start, and DDL that
  writes `pg_subscription_rel` fails with "logical replication subscriptions require transactional
  DDL": dropping a subscribed table, DROP SUBSCRIPTION while it has tables, and a publication
  refresh that adds or removes one. Turn it back on to run them. Other ALTER SUBSCRIPTION forms
  still work, so a subscription can be disabled meanwhile.
- **Output plugin.** New subscriptions on a YB publisher create `yboutput` slots; a PG publisher
  keeps `pgoutput`. Existing subscriptions keep their slots.
- **Publisher requirements.**
  - A YB publisher must allow LSN types (`ysql_yb_allow_replication_slot_lsn_types`, an AutoFlag
    that is on in new clusters).
  - It must send the VWAL safe time as the keepalive position (P1). An older publisher
    sends its send position, as upstream does, and a table then reaches READY only after the
    next write.
  - Pull mode needs P4, which the publisher advertises as a GUC; without it the worker refuses
    pull mode.
  - The LSN-type GUC and gflag can disagree **[inferred]**: with the gflag off,
    `CREATE_REPLICATION_SLOT` was seen to fail ("invalid lsn_type 0") rather than fall back.
- **Rollback.** Origin progress is never checkpointed, and `StartupReplicationOrigin` removes a
  checkpoint file left by an older binary, so a rolled-back binary can't load stale progress.
- **Unreleased.** No subscriber has been released, so there is no migration: a sync in flight when
  a node picks up the new slot name, or a `SEQUENCE` slot from an earlier build, is not carried
  over.

### Configuration

Subscriber GUCs, all `PGC_SIGHUP` unless noted:

| Setting | Default | Purpose |
|---|---|---|
| `yb_enable_pg_subscription` (gflag `ysql_yb_enable_pg_subscription`) | off | Enables the subscriber; the gflag also makes the master create the origin progress table |
| `yb_subscription_takeover_probe_interval_ms` | 60000 | How often a launcher re-probes a subscription another node owns |
| `yb_subscription_apply_buffer_writes` | on | Buffer a transaction's writes; off also turns batches and lookup windows off |
| `yb_subscription_apply_batch_max_txns` | 100 | Batch limit; 1 = commit per remote transaction |
| `yb_subscription_apply_batch_max_delay_ms` | 100 | Batch age, checked at each remote COMMIT |
| `yb_subscription_apply_batch_max_commit_spread_ms` | 120000 (also the maximum) | Bounds how far a row's commit time may skew from its own transaction's; checked at BEGIN |
| `yb_subscription_pull_mode` | off | Read at worker start |
| `yb_subscription_pull_interval_ms` | 1000 | Idle poll interval |
| `yb_subscription_pull_max_changes` | 10000 | Changes per poll; 0 = no limit |
| `yb_subscription_replicate_ddl` (SUSET) | off | Replay `ddl_queue` inserts as DDL |
| `yb_test_subscription_skip_feedback` (SUSET, test only) | off | Send no feedback, so a restart is resent everything |

Copy mode (layer 5b): `transactional` (default) or `batched`, today by the GUC
`yb_tablesync_fast_path` (off); the shipped switch is open, see
[Table synchronization](#table-synchronization).

Publisher settings:

| Setting | Purpose |
|---|---|
| `ysql_yb_allow_replication_slot_lsn_types` | Lets the subscriber create `HYBRID_TIME` slots |
| `ysql_yb_publish_ddl_queue` | Lets `ddl_queue` into the stream; must match on masters and tservers |
| `yb_xcluster_ddl_replication.capture_for_logical_replication` (per database) | Capture DDL for a subscriber rather than an xCluster target |
| `yb_enable_replication_slot_query_api` | Required by pull mode |
| P4's flag (AutoFlag, visible as a GUC; name to be chosen) | Required by pull mode |

## Testing strategy

Each guarantee is checked by Java regress tests (`java/yb-pgsql`, `TestPgSubscription*`), which
CI runs. Most subscribe one database of a MiniCluster to another database on the same cluster;
the multi-node tests run on a three-node MiniCluster. They run with
`yb_enable_read_committed_isolation` on, as yugabyted and YugabyteDB Anywhere set it; a few classes
keep the default (off), so apply is tested at both levels. Each implementation layer brings the tests
for what it adds. pg_regress (`yb.orig.subscription`) covers syntax only, because it can't wait for
asynchronous apply.

| Guarantee | Java tests | Gaps |
|---|---|---|
| G1 ownership, catalog freshness | `TestPgSubscriptionLifecycleMultiNode` (one worker across nodes, tablesync stopped on apply exit, failover, cross-node ALTER, DISABLE and REFRESH, `disable_on_error` keeping another node's ALTER, no worker without invalidation messages), `TestPgSubscriptionLifecycle`, `…CatalogRefresh`, `…LegacyDdlMode` (CREATE SUBSCRIPTION refused), `…GlobalObjectLocks` (refused, and no worker, while object locking is only local) | A partition; a lost lock; a slow-exiting owner |
| G2 apply path | `TestPgSubscription` (a REPLICA IDENTITY FULL lookup uses the secondary index), `…ApplyChecks`, `…IndexBuild`, `…PartitionUpdate`, `…SecondaryIndex` (an UPDATE writes only the indexes whose columns changed), `…SkipTransaction`, `…SubscriberOnlyColumn`, `…YbOutputChange` (the subscriber's own slot is `yboutput`), `…CommitTimestamp` (no origin reports for YB rows), `…ApplyReadTime` and `…ApplyReadTimeReadCommitted` (a write to a just-committed row doesn't conflict), `…WorkerKilledInCommit` (a worker killed while its COMMIT is in flight exits with FATAL, not counted as an apply error) | — |
| G3 exactly-once, feedback | `TestPgSubscriptionApplyProgress` (resent transactions applied once, repeated restarts, DROP removes the origin's row), `…HybridTime` (slots are `HYBRID_TIME`, restart resumes from the origin's progress, feedback never passes a transaction being received or the local commit), `…FailoverExactlyOnce` (about 15,000 rows across a node kill, with and without feedback), `…DrainFeedback` (a drain longer than `wal_sender_timeout` keeps its walsender and logs no error), `…ProgressTableMissing` (no apply without the progress table), `…OriginProgressMixedNodes` (origins created or dropped on a node with subscriptions off) | Two owners at once (3.6) |
| P1 keepalive contract | `TestPgReplicationSlot.testHybridTimeKeepaliveCarriesSafeTime` (positions pass an idle publisher's hybrid time within seconds, with nothing acknowledged and no restart-time override, and never go back); C++ `cdcsdk_consumption_consistent_changes-test` (`TestGetConsistentChangesIncludesSafeTime`: the safe time moves while idle; `TestSafeTimeNotAheadOfUnsentRows`: a response's safe time isn't reported before its rows are read) | — |
| G4 table sync | `TestPgSubscriptionLifecycle.testTableSyncWithCopyData`, `testTableSyncRetriesAfterCopyFailure` (a failed copy rolls back, and the retry syncs exactly the publisher's rows), `testCopyDoesNotHoldOriginCatalog` (another table reaches READY, and a CREATE SUBSCRIPTION returns, during a copy), `…HybridTime` (READY on an idle publisher; a sync that fails after its copy resumes from S + 1 and applies every row once), `…LifecycleMultiNode.testCrossNodeDropDropsTablesyncSlot`, `…NoUniverseUuid` | A restart in SYNCWAIT or CATCHUP; a commit at exactly S, which a test can't arrange (argued in 4.1) |
| G5 batching, pull mode, DDL | `TestPgSubscriptionApplyBuffered`, `…ApplyBatching` (deferred trigger events close the batch), `…ApplyBatchLookups`, `…ApplyBatchTablesync`, `…TapBatch{Change,Default,Full}` (TAP 231–236, 239, 240), `…ApplyBatchStress`, `…ApplyBatchStressNoPipelining`, `…FailoverExactlyOnceBatched` | Pull mode and DDL replication need Java tests |
| G2–G5 end to end | The consistency tests (layer 5c): `…Consistency{Types,Indexes,Shapes,Colocated}` and `…Txn{SameRow,MultiTable,Truncate,Subtransactions,RandomWorkload,RandomWorkloadRestart}`. Each runs a workload, then compares rows and indexes with the publisher's, per replica identity and with write buffering on and off. Each has a `*PgPublisher` variant against a stock PostgreSQL server | CI has no PostgreSQL server (limitation 12) |

The drain benchmark behind the batching numbers will be its own change.

Known failing tests:
- `testCrossNodeRefreshRemovingTables` trips a relcache in-progress assertion in assert builds
  (#39366), so it runs only in release builds until that fix lands.

## Limitations and future work

1. **A long table sync goes quiet on the publisher.** The tablesync slot isn't polled during the
   COPY or in SYNCWAIT. Once both outlast `cdc_intent_retention_ms` (8 h by default), its first
   `START_REPLICATION` fails with "Cannot add tablet … unqualified for stream", and the worker
   restarts every 5 s without the table reaching READY. The apply worker also sends no feedback
   while it waits for SYNCDONE, so a catch-up longer than `wal_sender_timeout` makes the publisher
   drop it once.
2. **A COPY restarts from scratch** whenever its apply worker exits. A parallel copy by key range
   ([fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md) phase 1b) is design only,
   and builds on the tablesync fast path (layer 5b).
3. **A REFRESH that removes a syncing table** fails on every node while no apply worker runs.
4. **Origin progress assumes one publisher.** It survives `ALTER SUBSCRIPTION ... CONNECTION` to
   another cluster, whose positions it is then compared with, as on PG **[inferred]**.
5. **A replayed table rewrite applies the table's rows twice.** A YB publisher streams the rows its
   rewrite (`ALTER COLUMN TYPE`) copied as INSERTs in the DDL's transaction, ahead of the queue
   row, and the subscriber's replay of the rewrite copies them again. Needs P2.
6. **`origin = none` doesn't filter on a YB publisher.** `yb_decode.c` sets each change's
   `origin_id` from the record but never calls `FilterByOrigin`, the only way into pgoutput's
   origin filter, so two-way replication loops. Needs P3 (#41577).
7. **Pull mode needs P4**, which goes in with layer 8. Until then the subscriber refuses pull mode.
8. **No conflict reports** for `insert_exists` or `update_exists` (#34102).
9. **Takeover after a node dies waits for DocDB** to release the dead session's lock, then for
   the survivor's next probe, at most `yb_subscription_takeover_probe_interval_ms` (60 s) later.
   A three-node MiniCluster took over within 20 s of a node kill.
10. **A concurrent probe reads as owned elsewhere.** If another node's launcher found the lock free
    at the same moment and keeps failing to start a worker, for example with its worker slots
    full, this node waits a probe interval before taking over.
11. **No `update_origin_differs` or `delete_origin_differs` reports for YB tables**, until DocDB
    can give the commit time and origin of a stored row's write.
12. **CI most likely runs nothing against a PostgreSQL publisher.** The `*PgPublisher` consistency tests
    start a stock PostgreSQL server and skip when none is installed, and the test image has none
    **[inferred]**; they pass on a machine with PostgreSQL 16. The TAP wrappers start two YB
    clusters, so files that need a PostgreSQL publisher (200, 201, 271) are run by hand. TODO:
    install PostgreSQL in the CI image, preferably PG19, because 036–038 use PG19 publisher
    features.
13. **By default a copy is one transaction.** A large table's copy is one large distributed
    transaction, which must commit within the publisher's retention. One million small rows copy in
    8.2 s on one node; larger sizes are not measured. The tablesync fast path (layer 5b) lifts that, for an empty target only.
14. **Apply skips a row committed after its lookup missed it**, reporting `update_missing` or
    `delete_missing` as upstream does ([Invariant 2.2](#g2-a-change-is-applied-as-upstream-would-apply-it)).
    A buffered transaction, and so a batch, has one read point, so the window grows from one
    change's lookup to the transaction's age, and with batching to the batch's: up to
    `max_delay_ms` plus one remote transaction. YB's read restart retries the batch only for a
    row committed within `max_clock_skew_usec` of the read point, on a tablet not read before
    that. Lookup windows read at the same read point and don't widen it. Locking missed keys at commit (`yb_lock_missed_row`) is kept for
    a separate PR: branch `feature-stack/yb-logical-replication/09b-missed-row-lock` on the
    devserver, written on the old layer 6's lookup runs, to be redone on lookup windows.
15. **Switching to a publication newer than the slot's restart time can stop replication.** A YB
    publisher looks the publication up as of that time (`InitVirtualWal`) and fails with
    `publication "..." does not exist` on every walsender start. The slot then can't advance, so
    retrying doesn't help. The error is deliberate and applies to every client of these slots; PG 15
    also looks publications up as of the change it decodes. A caught-up slot usually passes, as its
    restart time follows closely; a lagging one doesn't, and pull mode, which looks the publication
    up on every poll, fails more often. Until the publisher can skip a publication that doesn't exist
    yet (P6), create it, wait for `yb_restart_commit_ht` to pass that moment, then switch
    **[not tested]**.
16. **A YB publisher doesn't send TRUNCATE** (#29674). Rows truncated on the publisher stay on the
    subscriber, without an error. Needs P5; layer 7 replays TRUNCATE as DDL until then.
17. **Updates and deletes can be lost after a rewrite of a table without a primary key.** A replica
    identity set with `ALTER TABLE` is lost when a TRUNCATE or a type change creates a new DocDB
    table, which takes the cluster default (#35978, fix in #39718). The slot then lists both
    identities for one table, and `YBClient::GetCDCStream` reports either. If that is FULL while the
    new table sends CHANGE records, an UPDATE or DELETE arrives without an old row, matches nothing,
    and is only logged as `update_missing` or `delete_missing`. If it is CHANGE, the worker exits
    with an error, and loses the change once a restart reads FULL. Workaround: a primary key, or
    `ysql_yb_default_replica_identity` set to FULL before the table is created. #39718 fixes this
    for an identity set before the slot is created. One set later never reaches that slot, and after
    a TRUNCATE either identity can still be reported.
18. **New tables in a shared tablet** (a colocated database or a tablegroup) hit two publisher bugs.
    If the slot is older than the first table there, that table never becomes pollable and
    replication stops for good. In other cases the first rows of a new table can be skipped without
    an error, most likely because the tserver's cached table list for the stream is older than the
    table **[inferred]**. Workaround: publish one table there before creating the slot, and don't
    write to a new table for its first seconds.
19. **Partitions added later aren't streamed** when the publication names the partitioned table
    (#40512). `FOR ALL TABLES` streams them.
20. **A tablet split can end the walsender with an error** when it reads the split before the
    master lists the children (#30985). The apply worker reconnects and no rows are lost, but the
    exit counts as an apply error, so `disable_on_error` disables the subscription.
21. **A REFRESH that removes a table which has just finished its copy** can make the apply worker
    exit once with "subscription relation ... does not exist". It restarts, but the exit counts as
    an apply error, so `disable_on_error` disables the subscription. The logic is upstream's.
22. **A walsender can use a stale partition list.** Dropping a partitioned table that a publication
    names crashes the walsender on every reconnect. A walsender that is behind can also skip the
    rows of partitions created or attached since, after another table is rewritten. Fixed in
    layer 7's branch; the fix is independent of it and can go to master alone.
23. **A YB publisher node serves five streams by default** (`cdc_max_virtual_wal_per_tserver`).
    Every walsender that is streaming holds one, tablesync's included. One more fails with "max
    capacity reached for VirtualWAL" and its worker keeps restarting. Raise the flag to cover the
    subscriptions and concurrent table syncs connected to a node, and `max_replication_slots` (10 by
    default) to cover the slots. In pull mode only a running poll holds one, so polls fail when more
    of them overlap than the flag allows. The subscriber has PG's own limits,
    shared by apply and tablesync workers on a node: 4 `max_logical_replication_workers` and 10
    `max_active_replication_origins` by default.

## Miscellaneous

### The TAP suite

**What it is.** Upstream PostgreSQL's subscription TAP tests, ported as
`src/test/subscription/t/yb.port.*`, plus YugabyteDB tests numbered 200 and up (`yb.orig.*`), run
against an external YB subscriber and an external PG or YB publisher. `src/lint/yb_ported_tap_test.pl`
requires every hunk that differs from upstream to carry a "yb" line. The harness in
`src/postgres/src/test/yb_subscription` maps each node name a test creates to a database on one of
the two clusters (`YbSubscriptionCommon.pm`), so tests that create several nodes run without a
local initdb. On a YB publisher, `wait_for_catchup` polls the slot's `yb_restart_commit_ht` until
it passes the publisher's hybrid time at the call. The restart time is the only position the
publisher persists, and while idle it moves at most once per
`cdcsdk_update_restart_time_interval_secs`, so the TAP wrappers set that to 1 s; without it every
catch-up waits up to a minute. Workers don't need it: they follow the keepalive's safe time.

**Why it exists.** Upstream's own suite is the most direct evidence that the subscriber keeps
upstream's user-visible behavior, and it was the fastest way to drive end-to-end scenarios during
development: a worker killed with a batch open, killed repeatedly while draining, a sync resumed
on another node, a slot changed between types, two-way replication, and long quiet windows during
a sync.

**Why it isn't the regress suite.**
- CI collects only JUnit results, and the TAP suite needs two external clusters, Perl's
  `IPC::Run`, `ysqlsh` and `yb-ts-cli`.
- A full run takes about 105 minutes.
- A failure in one `.pl` file covers many unrelated subtests, which makes it a poor signal for any
  one change.

**How it is adopted in Java.** Each guarantee that the TAP suite established gets a Java test
that checks the same invariant on a MiniCluster, in the layer that adds it. For layer 3 that is
done:

| TAP scenario | Java test |
|---|---|
| A subscription creates `HYBRID_TIME` slots (257, 258) | `TestPgSubscriptionHybridTime.testSlotsAreHybridTime` |
| A restarted worker resumes from its durable progress (206) | `testRestartResumesFromProgressRow` |
| Feedback never confirms past a local commit or a transaction being received (257) | `testConfirmedFlushNeverPassesProgress`, `testFeedbackNotPastTransactionBeingReceived` |
| No row lost or duplicated when the worker moves to another node (206 with extra nodes) | `TestPgSubscriptionFailoverExactlyOnce` |
| Transactions resent after a restart are applied once (232, 235) | `TestPgSubscriptionApplyProgress` |

Batching has Java tests (G5), and its TAP files (`yb.orig.231`–`240`) go in with layer 6. Pull mode
and DDL replication still rely on TAP and need Java tests. The TAP suite itself goes in as layer 5,
with JUnit wrappers that run each `.pl` file as one test case against two MiniClusters, once per
publisher replica identity (`TestPgSubscriptionTapChange`, `…Default`, `…Full`), so its results
reach CI as compatibility evidence rather than as any layer's regress tests. Files whose YB failures
are known (`KNOWN_FAILURES`: 003, 013, 027, 030, 031, 037, 100) are skipped whole; assertions that
fail for a known cause inside a running file are TODO blocks that name it.

**Future work on the harness.**
- `ExternalNode` hand-copies `psql`, `safe_psql`, `background_psql`, `poll_query_until` and the
  wait helpers from `PostgreSQL::Test::Cluster`. TODO: subclass `PostgreSQL::Test::Cluster` and
  override only the connection string, host and port, `installed_command` (`psql` → `ysqlsh`),
  `init`, `start` and `stop` (as no-ops), `config` and `wait_for_catchup`.
- Each test node is a database on a shared cluster, so the harness suffixes database names per node
  and rewrites test SQL to use them. TODO: one cluster per test node, which removes both.

## Appendix: implementation plan

```mermaid
flowchart LR
  L1[1 lifecycle] --> L2[2 apply path]
  L2 --> L3[3 HYBRID_TIME positions,<br/>exactly-once]
  P1[P1 publisher:<br/>safe time in keepalives] --> L3
  L3 --> L4[4 tablesync] --> L5[5 TAP suite] --> L5b[5b tablesync fast path] --> L5c[5c consistency tests] --> L6[6 batching]
  L5 -.-> B[drain benchmark]
  L6 --> L7[7 DDL replication]
  L7 --> L8[8 pull mode]
  P2[P2 publisher:<br/>skip rewrite rows] -.-> L7
  P4[P4 publisher:<br/>complete peek] --> L8
```

The PRs form one GitHub stack in the order above. Each layer is stacked on the one before it, 8 on
7, and brings its own Java tests; layer 5's TAP suite also runs on every layer above it. Layers 1
to 5c are a complete subscriber with its tests, without batching; layer 6 and above are performance
and features.

| # | Change | Design sections | PR | Status |
|---|---|---|---|---|
| 1 | Apply worker lifecycle; CREATE SUBSCRIPTION refuses without transactional DDL, cluster-wide object locking and invalidation messages | [Ownership and lifecycle](#ownership-and-lifecycle) | #40415 | In review |
| 2 | Apply path into YB relations; apply tests under DEFAULT, FULL and CHANGE | [Applying a change](#applying-a-change-to-docdb) | #40416 | In review |
| 3 | `HYBRID_TIME` positions, durable origin progress, `yboutput` slots, drain feedback | [Positions](#positions), [Durable progress](#durable-progress-and-restart), [Feedback](#feedback-and-an-idle-publisher) | #41064; carries P1 | In review; needs #41020 merged first |
| 4 | Tablesync: slot names, a buffered copy in one transaction, origin advance before the copy | [Table synchronization](#table-synchronization) | #41865, for #40893 and #40894 | In review |
| 5 | TAP suite and JUnit wrappers | [The TAP suite](#the-tap-suite) | #40898, for #40892 | In review |
| 5b | Tablesync fast path: a batched copy, with a failed copy emptied before its retry; a performance option | [Table synchronization](#table-synchronization) | #41216, for #40894 | In review |
| 5c | Consistency tests: transactional consistency of the applied data under concurrent and random workloads, with YB and PostgreSQL publishers | — | #41284, for #40892 | In review |
| 6 | Apply batching: buffered writes, batches, lookup windows | [Apply batching](#apply-batching) | #40901, for #40895 | In review |
| 7 | DDL replication | [DDL replication](#ddl-replication) | Draft #40903 | Being reworked onto layer 6 locally |
| 8 | Pull mode | [Pull mode](#pull-mode) | Draft #40902 | Being reworked onto layer 7 locally, with P4 |
| — | Drain benchmark | — | — | Done; [results](yb-logical-replication-apply-batching.md#results) |
| — | Lock a missed key at commit, so a late local row fails the transaction instead of being skipped | limitation 14 | — | Separate PR, on layer 6; devserver branch `feature-stack/yb-logical-replication/09b-missed-row-lock`, to be redone on lookup windows |
| — | Fast tablesync copy (design only) | [fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md) | Draft #40900, to be replaced by local branch `claude/fast-tablesync-copy-phase1b` | Design; builds on layer 5b |
| P1 | VWAL safe time as the keepalive position | [Feedback](#feedback-and-an-idle-publisher) | #41020 against master | In review; also the first commit of #41064 |
| P2 | Skip the rows a table rewrite copies (#31636) | limitation 5 | — | Publisher, later |
| P3 | Filter by origin (#41577) | limitation 6 | — | Publisher; done locally, no PR yet |
| P4 | A get/peek call returns everything committed before it, by P1's safe time; an idle `get` moves the restart time | [pull-mode](yb-logical-replication-pull-mode.md#publisher-change-p4-a-call-returns-what-was-committed-before-it) | — | Written locally with layer 8, being tested |
| P5 | Send TRUNCATE to subscribers (#29674) | limitation 16 | — | Publisher; done locally, no PR yet; needs #39718 merged first |
| P6 | Skip a publication that is newer than the slot's restart time | limitation 15 | — | Publisher; done locally, no PR yet; needs the CDC team's agreement |

Each layer will get its own explanation doc, describing its code and how it reaches the design
above.
