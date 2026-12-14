# Logical replication into a YugabyteDB subscriber

`CREATE SUBSCRIPTION` on a YugabyteDB cluster, receiving from a PostgreSQL or YugabyteDB
publisher. This doc describes the subscriber as a whole: how its workers are placed and owned,
how a change reaches DocDB, how progress is made durable, and how initial table sync hands off
to streaming apply. Feature-level detail lives in the six linked docs ([Feature layers](#feature-layers)).

Code is cited by function name. Claims marked **[inferred]** were read from the code and have
not been confirmed by a run or a test.

## Scope and status

Implemented:

- Apply and tablesync workers writing to DocDB, from a PostgreSQL publisher (`pgoutput`) or a
  YugabyteDB publisher (`pgoutput`, or `yboutput` with `yb_subscription_use_yboutput`).
- One apply worker per subscription across the cluster, with takeover by another node.
- Durable apply progress and exactly-once apply across restarts and takeover.
- Hybrid-time positions for a YugabyteDB publisher, including progress while it is idle.
- `HYBRID_TIME` LSN slots on a YugabyteDB publisher, so progress survives a slot change.
- Apply batching, pull mode, DDL replication and fast tablesync copy phase 1a.

Enable with `yb_enable_pg_subscription` on the subscriber. Set it as the gflag
`ysql_yb_enable_pg_subscription`, not only through `ysql_pg_conf_csv`: the master reads the
gflag to create the progress table, and without the table the subscriber falls back to
at-least-once ([Durable progress](#durable-progress-and-exactly-once)). Against a YugabyteDB
publisher, exactly-once also needs `ysql_yb_use_commit_time_ht_in_replication` on the publisher,
and `HYBRID_TIME` slots need `ysql_yb_allow_replication_slot_lsn_types` there
([Slot LSN type](#slot-lsn-type)).

| Layer | What it adds | Design doc |
|---|---|---|
| 1 | Worker lifecycle and single ownership across nodes | this doc |
| 2 | Apply path for YB relations | this doc |
| 3 | VWAL safe time on the publisher; hybrid-time positions on the subscriber | this doc |
| 4 | `pg_stat_subscription.yb_last_commit_ht` | this doc |
| 5 | Durable progress; skipping resent transactions | this doc |
| 6 | TAP harness for the upstream suite against YB | [Testing](#testing) |
| 7 | Tablesync fixes: slot naming, resume position | this doc |
| 8 | Fast tablesync copy, phase 1a | [fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md) |
| 9 | Apply batching | [apply-batching](yb-logical-replication-apply-batching.md), [semantics](yb-logical-replication-apply-batching-semantics.md) |
| 10 | Pull mode | [pull-mode](yb-logical-replication-pull-mode.md) |
| 11 | DDL replication | [ddl](yb-logical-replication-ddl.md), [multi-database](yb-logical-replication-ddl-multi-database.md) |

Two changes sit on top of layer 11 and are not in a layer yet:
- `HYBRID_TIME` slots ([Slot LSN type](#slot-lsn-type)).
- A replayed publication change commits its open batch before the worker restarts (DDL
  replication in [Feature layers](#feature-layers)).

## What upstream assumes that YugabyteDB breaks

The apply loop and protocol handling are upstream's. The YB changes sit where these five
assumptions fail.

1. **Catalogs and invalidation are node-local.** PG workers learn about `ALTER SUBSCRIPTION` and
   about each other's `pg_subscription_rel` state changes through sinval. In YB the catalogs are
   cluster-wide, invalidation is driven by catalog version, and a receiver drops another
   backend's messages unless they pass a filter.
2. **One node runs all workers.** Every YB node runs a launcher that sees every subscription.
   Without coordination, every node would start an apply worker.
3. **Rows have a `ctid`, and the heap maintains indexes.** YB rows are addressed by `ybctid`.
   DocDB row writes don't maintain PostgreSQL secondary indexes.
4. **Origin progress is durable through WAL.** PG writes the origin's position into the commit
   record and checkpoints it. YB has no local WAL, so nothing local records how far a worker
   has applied.
5. **The publisher has a byte LSN to order on.** A YB slot's LSNs are whatever its LSN type
   makes them: counters the virtual WAL (VWAL) recomputes from the slot's restart point on every
   reconnect (`SEQUENCE`), or commit hybrid times (`HYBRID_TIME`). Only hybrid times mean the
   same on every slot.

## Architecture

```mermaid
flowchart LR
  subgraph PUB[Publisher]
    direction TB
    PGW[PG walsender]
    YBW[YB walsender] --> VWAL[virtual WAL<br/>safe_time] --> CDC[CDC service]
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
      PR[(pg_yb_subscription_progress)]
      LK{{advisory lock<br/>per subscription}}
      CAT[(pg_subscription,<br/>pg_subscription_rel)]
    end
    M[master] -. creates .-> PR
  end
  PGW -- stream --> AW
  YBW -- stream, keepalive safe_time --> AW
  SQLB -- poll --> AW
  AW -- rows + progress, one txn --> UT
  AW -- same txn --> PR
  TS -- COPY, catch-up --> UT
  AW -. holds .- LK
  LB -. probes .- LK
  LA -. read .- CAT
  LB -. read .- CAT
```

| Component | Role |
|---|---|
| Launcher | One per node. Starts an apply worker for each enabled subscription whose lock no other node holds. |
| Apply worker | One per subscription across the cluster. Holds the subscription's advisory lock, streams or polls from the publisher, applies changes, and drives table sync. |
| Tablesync workers | One per table being synced, only on the apply worker's node. Each copies its table at a snapshot, then catches up from its own slot. |
| Advisory lock | A session-scoped YB advisory lock keyed on the subscription OID in an internal database. Being cluster-wide is what makes ownership single. |
| `yb_system.pg_yb_subscription_progress` | Durable progress per worker: `(subid, relid) → (commit_ht, end_lsn)`. `relid = 0` is the apply worker. Created by the master. |
| VWAL safe time | A hybrid time at or below which a YB publisher has sent every transaction. Carried in keepalives. |

## Positions

Every handoff below compares two positions. Which value counts as "the position" depends on the
publisher.

| Name | What it is | PG publisher | YB publisher |
|---|---|---|---|
| `end_lsn` | Commit end position from the COMMIT message | WAL byte position; stable | `HYBRID_TIME` slot: `commit_ht + 1`, the same on every slot. `SEQUENCE` slot: VWAL counter, stable for a resent transaction but per slot |
| `commit_ht` | Commit hybrid time from BEGIN/COMMIT | — | Raw hybrid time if the publisher has `ysql_yb_use_commit_time_ht_in_replication`; otherwise a timestamp that loses the logical part |
| keepalive time | Timestamp field of a keepalive | Wall clock | VWAL safe time − 1 (below) |
| `yb_last_commit_ht` | The worker's applied position, in shared memory and in `pg_stat_subscription.yb_last_commit_ht` | NULL | Max of committed `commit_ht`, keepalive time, and the durable progress row at start. Never moves backward. |
| `srsublsn` / `relstate_lsn` | A table's sync position in `pg_subscription_rel` | LSN | Hybrid time: the copy's snapshot, then the catch-up end |
| progress row | `(commit_ht, end_lsn)` of the last transaction committed locally | `commit_ht = 0` | Both set |

Every record of a transaction on a `HYBRID_TIME` slot carries its commit hybrid time as its LSN
(BEGIN's `final_lsn` is `commit_ht`, COMMIT's `end_lsn` is `commit_ht + 1`). The subscriber's
own comparisons don't depend on the slot type: they use `commit_ht` and VWAL safe time, which
both slot types carry. What depends on it is where a slot can resume
([Slot LSN type](#slot-lsn-type)) and what feedback may confirm
([Feedback](#what-the-subscriber-confirms)).

For a YB publisher, the position passed to the tablesync state machine
(`ProcessSyncingRelations`) is `yb_last_commit_ht`. For a PG publisher it is `last_received`,
as upstream. Right after connecting, the worker reads the publisher's `version()` and whether it
allows LSN types, in one query (`YbQueryPublisher`). It refuses to start if it can't read the
version: a YB publisher mistaken for PG fails silently.

`yb_last_commit_ht` moves only on COMMIT and on keepalives, never on a data message's
`send_time`. The walsender puts the VWAL safe time in `send_time`, and that can be ahead of the
record being applied. Taking it would let a table reach READY before a transaction it belongs to
had committed.

## Lifecycle and single ownership

### Starting an apply worker

```mermaid
sequenceDiagram
  participant L as launcher (any node)
  participant W as apply worker
  participant D as DocDB
  participant P as publisher
  L->>L: refresh catalog snapshot, list subscriptions
  L->>D: probe advisory lock (no wait, release at once)
  alt held by another node
    L-->>L: re-probe after takeover_probe_interval
  else free
    L->>W: start worker
    W->>D: take advisory lock (exclusive, session), 3 tries 1 s apart, else exit
    W->>W: clear the origin in memory
    W->>P: connect, SELECT version()
    W->>D: read progress row (subid, 0)
    W->>P: slot's LSN type
    W->>W: origin := end_lsn if the slot is HYBRID_TIME (or the publisher is PG)
    W->>P: START_REPLICATION from the origin (pull: prepare peek / get)
    W->>W: seed yb_last_commit_ht from the row's commit_ht
    W->>W: apply loop
  end
```

The launcher's probe (`YbProbeSubscriptionOwnedElsewhere`) is a no-wait acquire followed by an
immediate release, so it never holds the lock. A probe that finds the lock held is cached, and
the subscription is not probed again for `yb_subscription_takeover_probe_interval_ms` (60 s).
That bounds how long a takeover takes. The worker still takes the lock itself
(`yb_acquire_subscription_lock`), because two launchers can both see it free. The loser of that
race exits after three attempts.

Origin memory is per node, and origin IDs are reused. So the apply worker never trusts the
origin it finds: it clears the origin before `replorigin_session_setup`, and once connected
advances it to the progress row's `end_lsn` where the slot allows (`yb_apply_start_position`).
The origin is then advanced in memory at each local commit (`RecordTransactionCommit`, YB
branch). It is never checkpointed: `StartupReplicationOrigin`
removes any checkpoint file an older binary left, so a rollback can't load stale progress.

### Takeover

When the owner exits normally or with an ERROR (DISABLE, ALTER, an apply error,
disconnect), `yb_apply_worker_onexit` stops the node's tablesync workers *before* releasing the
lock. It doesn't run on a signal kill, which restarts the postmaster. If it released first, another node could start a second tablesync worker for a table whose
first worker still held its slot. A tablesync worker also exits on its own when no apply worker
owns the subscription on its node (`YbExitIfNoApplyWorker`). When the owner's node dies, the
lock is freed when DocDB expires the dead session **[inferred: the expiry path is outside the
subscriber code]**.

The new owner resumes from the progress row in DocDB. That row, not the node-local origin, is
why a takeover doesn't re-apply transactions.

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
  B->>D: take lock, read progress row
  B->>B: resume after the last committed transaction
```

### Catalog freshness

Three mechanisms keep workers current with catalog changes made on other nodes:

- **Re-read on idle.** An idle worker re-reads its subscription every
  `yb_subscription_reread_interval_ms` (10 s). It skips the re-read while the shared catalog
  version is unchanged. The launcher, `maybe_reread_subscription` and tablesync state polling
  refresh their catalog snapshot before reading.
- **Sinval.** Subscription catcache messages, and a whole-catalog flush of `pg_subscription` or
  `pg_subscription_rel`, pass the cross-process filter (`YbIsCrossProcessInvalMessage`). This
  restores the upstream tablesync → apply coordination. In per-database catalog version mode,
  `SICleanupQueue` resets a lagging logical replication worker rather than drop one of these
  messages. Other lagging backends are not reset: a reset would fail their open transaction,
  while a missed subscription message only leaves a cache entry stale.
- **Before each transaction.** `begin_replication_step` invalidates the catalog snapshot and
  checks the shared catalog version before starting a transaction. It catches up again if DDL
  committed in between. A background worker never runs PostgresMain's per-statement check,
  so without this step it would keep writing with a schema from before a subscriber-local ADD
  COLUMN or TRUNCATE.

Catalog writes are split by who has to act on them:

- **DML** (`YB_BEGIN_NON_DDL_SYS_TABLE_WRITE`): writes only the writer's node consumes, or that
  happen inside DDL that already bumps the version. These are `pg_subscription_rel` state and
  the `subskiplsn` reset. The `subskiplsn` reset must commit with the skipped transaction's
  origin advance.
- **Version-bumping**: writes other nodes must act on. `DisableSubscription` has to make the owner
  exit through the re-read. `UpdateTwoPhaseState` is needed because a later worker, possibly on
  another node, reads `two_phase`.

### DROP and REFRESH

- `DROP SUBSCRIPTION` requires a disabled subscription, unlike PG. DROP can only stop workers on
  its own node, then drops the slot with WAIT, so it would hang if the owner ran elsewhere.
  Disabled, the owner exits through the re-read and the WAIT covers it.
- A REFRESH that removes a table still syncing has to stop that table's tablesync worker. It
  therefore runs only on the owner's node, and fails fast elsewhere. Removing a READY or
  SYNCDONE table works from any node.

## Applying a change to DocDB

`ExecSimpleRelationInsert`, `ExecSimpleRelationUpdate` and `ExecSimpleRelationDelete` branch to a
YB implementation for YB relations. The upstream apply code around them is unchanged.

- **Write without a read when possible.** If the relation has a primary key and nothing needs
  the stored row, the `ybctid` is derived from the key columns the publisher sent, and the row is
  written blind. `YbApplyCanSkipLocalFetch` requires a read when the relation has secondary
  indexes, old-row triggers, check constraints or stored generated columns.
  `YbReplUpdateNeedsLocalRow` requires one when the UPDATE changes the key, leaves a NOT NULL
  column unsupplied, or targets a partitioned table.
- **Lookup.** When the row must be read, the lookup is on the primary key index, or follows
  upstream's rules for tables without one (a usable index under REPLICA IDENTITY FULL, or a
  sequential scan). There is no dirty-snapshot wait and no tuple lock. `REPLICA IDENTITY USING
  INDEX` is rejected (#1124), so the primary key is the only index-based identity.
- **UPDATE.** A key-changing UPDATE runs as delete plus insert (`YBCExecuteUpdateReplace`). Any
  other UPDATE writes only the columns the publisher sent, so subscriber-only columns keep their
  values. Secondary index entries are removed and inserted by the apply path itself. After a
  read, only the indexes whose columns changed are touched.
- **Conflicts.** A replicated INSERT or UPDATE that hits an existing key fails with DocDB's
  duplicate-key error and retries as on PG. There is no `insert_exists`/`update_exists` report or
  counter (#34102). An UPDATE or DELETE that finds no row is logged and counted as upstream does.
  A blind write asks DocDB how many rows it touched, which costs a synchronous write but no read.
- **Error context.** Workers keep the PG error context on DocDB errors
  (`yb_keep_docdb_error_context`). It names the failing change and carries the finish LSN that
  `ALTER SUBSCRIPTION ... SKIP` needs.
- **TRUNCATE** (only a PG publisher sends one) runs in DDL mode. It joins the apply transaction
  when DDL in a transaction block is enabled.

## Durable progress and exactly-once

### The progress row

`yb_system.pg_yb_subscription_progress` is an ordinary YSQL table in the internal `yb_system`
database:

```
(subid oid, relid oid, commit_ht bigint, end_lsn pg_lsn,
 PRIMARY KEY ((subid, relid) HASH))
```

The master creates it in a background task when `ysql_yb_enable_pg_subscription` is set
(`YsqlManager::SubscriptionProgressBgTask`). Only superusers can read it. Postgres reaches it the
way LISTEN/NOTIFY reaches `pg_yb_notifications`: through a hand-built relation flagged
`belongs_to_yb_system_db` (`yb_progress_relation`). As a result the row write is buffered with
the applied rows instead of costing a round trip.

The row is written from the commit path, inside the transaction being committed
(`yb_record_applied_xact`), as an upsert, and only when the new position is past the stored one.
So the row commits or aborts with the rows it describes. With batching, one row is written per
batch, carrying the batch's last commit.

```mermaid
sequenceDiagram
  participant P as publisher
  participant W as apply worker
  participant D as DocDB
  P->>W: BEGIN (final_lsn, commit_ht)
  W->>W: begin_replication_step
  P->>W: INSERT / UPDATE / DELETE
  W->>W: buffer row and index writes
  P->>W: COMMIT (end_lsn)
  W->>W: upsert progress (subid, relid, commit_ht, end_lsn) into the same buffer
  W->>D: commit: rows and progress together
  W->>W: advance origin in memory, store_flush_position
  W->>P: feedback: flush = last locally committed end_lsn
```

The row is deleted along with its scope:
- a tablesync worker's row when the apply worker marks the table READY;
- the rows of removed tables in REFRESH;
- all of the subscription's rows in DROP;
- a table's row when a replicated DDL drops the table.

### Resend after a restart

A worker that restarts on any node is resent every transaction the publisher hadn't been told was
flushed. Two layers keep them from being applied twice:

```mermaid
sequenceDiagram
  participant W as apply worker (restarted)
  participant D as DocDB
  participant P as publisher
  W->>D: read progress row
  W->>W: origin := end_lsn (HYBRID_TIME slot or PG publisher)
  W->>P: START_REPLICATION from origin (SEQUENCE: the slot's confirmed position)
  P-->>P: filter transactions at or before the start point
  P->>W: BEGIN of a transaction still resent
  W->>W: yb_xact_already_applied?
  alt applied before the restart
    W->>W: skip through the subskiplsn path
    W->>P: commit still acknowledged
  else new
    W->>W: apply
  end
```

1. **Filtering on the publisher.** On a `HYBRID_TIME` slot, or from a PG publisher, the
   progress row's `end_lsn` becomes the start point, so the walsender filters what was already
   applied. A `SEQUENCE` slot starts from its own confirmed position instead
   ([Slot LSN type](#slot-lsn-type)). Pull mode has no start point: a peek always starts at the
   slot's confirmed position.
2. **Skipping on BEGIN.** Whatever still arrives is checked in `apply_handle_begin` by
   `yb_xact_already_applied`. Against PG the test is BEGIN's `final_lsn` below the row's
   `end_lsn`. Against YB it is BEGIN's commit time at or below the row's `commit_ht`. This works because the VWAL ships everything that
   shares a commit time as one transaction, so commit hybrid time strictly increases. A matching
   transaction is skipped through the `subskiplsn` path, so its commit is still acknowledged.

### Slot LSN type

The progress row outlives the slot it was recorded against: it survives `ALTER SUBSCRIPTION ...
SET (slot_name)` and a slot dropped and recreated under the same name. So the apply worker
resumes from the row's `end_lsn` only when that LSN means the same on whatever slot it uses
now:

| Slot | Resumes from | Resent after a restart |
|---|---|---|
| PG publisher | `end_lsn` (a WAL position) | Nothing the row covers |
| YB, `HYBRID_TIME` | `end_lsn` (`commit_ht + 1`) | Nothing the row covers; a new slot starts past the old one's progress |
| YB, `SEQUENCE` | The slot's confirmed position | Everything since that position, skipped on BEGIN |

A `SEQUENCE` slot can't start at another slot's counter: the walsender would drop the new slot's
transactions until its counter passed it, silently. A counter recorded on a `SEQUENCE` slot is
below every hybrid time, so as a `HYBRID_TIME` slot's start point it filters nothing. The
worker reads the type from `pg_replication_slots.yb_lsn_type` when it starts. A publisher
without the column only has `SEQUENCE` slots.

The subscriber creates `HYBRID_TIME` slots, for the subscription and for table sync, when the
publisher allows LSN types (`ysql_yb_allow_replication_slot_lsn_types`, an AutoFlag that is on in
new clusters). It reads that from `current_setting` before creating a slot
(`YbQueryPublisher`); otherwise the slot is `SEQUENCE`. The type is not a subscription option
or GUC:
- Nothing makes `SEQUENCE` the better choice. It costs a resend on every restart, and it leaves
  exactly-once to the BEGIN check alone, which needs commit hybrid times from the publisher.
- No subscriber has been released that a change of default could surprise.
- A user who wants a `SEQUENCE` slot creates one and uses `create_slot = false`. Either type is
  detected and works.

### When exactly-once degrades

These conditions silently fall back to at-least-once, and a resent INSERT then fails on a
duplicate key until it is skipped:

| Condition | Effect |
|---|---|
| No progress table (the GUC is on but the gflag isn't, so the master never created it) | WARNING once per process. Nothing is recorded or skipped. Batching is off. |
| YB publisher without `ysql_yb_use_commit_time_ht_in_replication` | WARNING once. No skip on BEGIN, no progress row written. The worker resumes from the slot's confirmed position. |

## Feedback and progress on an idle publisher

### What the subscriber confirms

`send_feedback` reports `write` as the last position received, and `flush` and `apply` as the
end LSN of the last transaction committed locally. Transactions in an open batch are received
but not committed, so the publisher never discards something the subscriber could still lose.
Nor is the transaction being received: on a `HYBRID_TIME` slot every record of it carries its
commit LSN, and the VWAL counts a transaction confirmed once its commit LSN is (TAP 257). During a
long drain the worker also confirms between transactions every `wal_receiver_status_interval`,
so the walsender doesn't time out (TAP 230). It sends nothing while it waits for a table's
catch-up, which a long sync can make time out (limitation 3). There is no hybrid-time field in
feedback: hybrid time progress exists only on the subscriber.

### VWAL safe time on a YB publisher

A YB publisher's position between transactions is the VWAL safe time. The pieces:

- `GetConsistentChangesResponsePB` carries `safe_time` and `poll_round_complete`.
  `poll_round_complete` becomes true once the VWAL has polled every tablet queue at least once,
  and stays true. Before that, a safe time could still move backward.
- The walsender sends a keepalive for a logical slot only when the last response was empty and
  the poll round is complete (`YBCPollRoundCompleteWithNoRecords`).
- The keepalive carries `YBCGetVirtualWalSafeTime()`. This is the VWAL safe time once the batch
  has been handed to decoding, and otherwise the commit time of the last decoded record, minus 1
  either way. Both values are exclusive. A batch raises the VWAL safe time before any of its rows
  are sent, so using it early could let a subscriber mark a table READY before a transaction
  already in its copy arrived, and then apply that transaction twice. The decoder raises an
  ERROR if a record ever commits at or below a keepalive already sent.
- The subscriber takes a keepalive's time into `yb_last_commit_ht` only when no batch is open.

This is what lets a table reach READY, and `pg_stat_subscription.yb_last_commit_ht` advance,
while nothing is being written on the publisher. Against a PG publisher the column is NULL.

## Table synchronization

### States

```mermaid
stateDiagram-v2
  [*] --> INIT: CREATE / REFRESH
  INIT --> DATASYNC: tablesync, table must be empty
  DATASYNC --> DATASYNC: retry, partial copy removed
  DATASYNC --> FINISHEDCOPY: copied at snapshot S
  FINISHEDCOPY --> SYNCWAIT: tablesync (shared memory)
  SYNCWAIT --> CATCHUP: apply sets target = max(S, apply position) (shared memory)
  CATCHUP --> SYNCDONE: tablesync reaches target
  SYNCDONE --> READY: apply position >= SYNCDONE position
  READY --> [*]
```

| State | Written by | Stored in |
|---|---|---|
| INIT | CREATE / REFRESH | catalog |
| DATASYNC, FINISHEDCOPY, SYNCDONE | tablesync worker | catalog |
| SYNCWAIT | tablesync worker | shared memory |
| CATCHUP | apply worker | shared memory |
| READY | apply worker, after dropping the table's origin and progress row | catalog |

### Hand-off on hybrid times

For a YB publisher the snapshot name returned by `CREATE_REPLICATION_SLOT` is a hybrid time S.
It is parsed into the tablesync worker's start position. The COPY reads at exactly S, so every
transaction with `commit_ht <= S` is in the copy.

```mermaid
sequenceDiagram
  participant A as apply worker
  participant T as tablesync worker
  participant P as publisher
  T->>P: CREATE_REPLICATION_SLOT → snapshot S
  T->>T: advance origin, own transaction
  opt replicate_ddl
    T->>A: wait until apply position >= S
  end
  T->>P: COPY at S
  T->>T: FINISHEDCOPY, then SYNCWAIT
  A->>T: CATCHUP, target = max(S, yb_last_commit_ht)
  T->>P: stream from its slot, apply this table's commits > S
  T->>T: SYNCDONE at position X >= target
  Note over A: skips the table's changes until SYNCDONE,<br/>then applies those with commit_ht > X
  A->>A: READY once yb_last_commit_ht >= X
```

Each transaction lands exactly once:
- `commit_ht <= S`: in the copy.
- `S < commit_ht <= X`: applied by the tablesync worker.
- `commit_ht > X`: applied by the apply worker.

The apply worker's comparison in `should_apply_changes_for_rel` is strict (`X < commit_ht`)
against a YB publisher and `<=` against an LSN, as upstream.

A restarted apply worker has applied no commit yet in its new process, so it would answer
SYNCWAIT with 0. It seeds `yb_last_commit_ht` from its progress row's `commit_ht`. That value is
exact: a transaction whose changes were all skipped for a syncing table still commits locally and
is recorded. Without the seed, a tablesync worker resumed from FINISHEDCOPY would finish at 0,
while the apply worker had already skipped the table's transactions since S as the tablesync
worker's to apply. Nobody would apply them.

### Slots, origins and retries

- **Slot name.** `ReplicationSlotNameForTablesync` ends the name with the universe UUID instead
  of `GetSystemIdentifier()`. Every YB node has its own `pg_control`, so a per-node suffix would make
  a sync that moved nodes look for a slot that was never created, and DROP or REFRESH from
  another node leave the slot behind on the publisher. The universe UUID is the same on every
  node, never changes, and differs between clusters, which is what the suffix exists for.
- **Origin.** The tablesync origin's advance commits in its own transaction before the copy. With
  object locking, a long copy would otherwise hold `pg_replication_origin` and block other tables'
  copies (TAP 252).
- **Failed copy.** The COPY commits every `yb_default_copy_from_rows_per_transaction` rows, so a
  failed copy leaves rows behind. A table must be empty when its sync enters DATASYNC, so a worker
  that starts in DATASYNC removes everything in it before copying again. A published table is left
  for the user to truncate. See [fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md).

## Feature layers

**Apply batching** ([apply-batching](yb-logical-replication-apply-batching.md)). Without
batching, the apply worker made one waited RPC per row write, index entry, lookup and progress
row, and committed once per remote transaction. Batching buffers a transaction's writes in
pggate. It groups consecutive received transactions into one local REPEATABLE READ transaction
with one progress row, and reads the rows that queued UPDATEs and DELETEs need in one round trip
per run. Tablesync workers buffer but never group. After a failure, the first transaction runs
unbuffered so a real conflict reports from its change, and batches then grow 1, 2, 4, … up to the
limit. Batching is off when the progress table is missing.

**Batching semantics** ([apply-batching-semantics](yb-logical-replication-apply-batching-semantics.md)).
Lists, most severe first, what grouping keeps and what it changes versus upstream's
one-transaction-per-remote-transaction apply. The most serious: an UPDATE or DELETE can miss a
row a local session committed after the batch's read point, which the missing-row recheck turns
into a batch failure. Other changes: deferred FKs enabled ALWAYS are checked once per batch, and
transaction-scoped state spans the batch. TAP 234 pins each divergence as a TODO.

**Pull mode** ([pull-mode](yb-logical-replication-pull-mode.md)). With
`yb_subscription_pull_mode`, the apply worker polls its slot over an ordinary connection with
`pg_logical_slot_peek_binary_changes`, and confirms with `pg_logical_slot_get_binary_changes` up
to its flush position. It does not hold a walsender for its whole life. It's a second transport
behind the walreceiver interface. The apply loop, batching and error handling are unchanged.
Polls are pipelined. The poll reads the publisher's hybrid time before peeking, and that time
plays the keepalive's role. YB publisher only. Tablesync workers still stream.

**DDL replication** ([ddl](yb-logical-replication-ddl.md)). With
`yb_subscription_replicate_ddl`, an insert into the publisher's
`yb_xcluster_ddl_replication.ddl_queue` is applied and then executed in the same local
transaction. The DDL, the rows around it and the progress row therefore commit or roll back
together. Three rules keep replayed DDL and table sync apart:
- a copy starts only once the apply worker has passed the copy's snapshot;
- a DDL runs only when no table that has started its copy is short of READY;
- catch-up never crosses a DDL.

A replayed `ALTER PUBLICATION` that adds tables makes the apply worker exit after the commit,
since a YB walsender reads its publication's tables only when it starts. The worker commits any
batch it kept open first; exiting with it open replayed the batch until the DDL ended one
(TAP 255).

**DDL across databases and global objects**
([ddl-multi-database](yb-logical-replication-ddl-multi-database.md)). Design only. Covers which
worker runs each database's DDL and in what order, and how roles and other cluster-wide objects
would be captured and replayed.

**Fast tablesync copy**
([fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md)). Phase 1a is implemented:
a clean copy into an empty table, and a failed copy removed by rewrite before a retry. Phase 1b,
a parallel copy by key range, and phase 2, a table that already has rows, are design only.

## Correctness claims and coverage

| Claim | Mechanism | Tests | Coverage |
|---|---|---|---|
| At most one apply worker per subscription in the cluster; tablesync workers only on its node | `worker.c:yb_acquire_subscription_lock`, `launcher.c:YbProbeSubscriptionOwnedElsewhere`, `worker.c:yb_apply_worker_onexit`, `tablesync.c:YbExitIfNoApplyWorker` | Java `TestPgSubscriptionLifecycleMultiNode` (`testOnlyOneApplyWorkerAcrossNodes`, `testApplyExitStopsTablesyncWorkers`) | Partial: no partition, lost lock or slow-exiting owner |
| Exactly-once across an apply worker restart | `worker.c:yb_record_applied_xact`, `yb_apply_start_position`, `yb_xact_already_applied` | TAP 204, 232 (killed with a batch open), 235 (killed 3× while draining), 240 (pull), 257 (`HYBRID_TIME`), 258 (`SEQUENCE`), 259 (pull, `HYBRID_TIME`); Java `TestPgSubscriptionApplyProgress` | Full for a YB publisher; for PG, 204 rewinds the origin by hand |
| Exactly-once across a slot change | `worker.c:yb_apply_start_position` | TAP 258 (SET `slot_name` between and across types, a slot recreated under its name, `create_slot = false`), 259 (pull) | Full for a YB publisher |
| Exactly-once across takeover by another node | Same; progress is in DocDB | TAP 206 with `SUB_JOIN_ADDRS` (tablesync rows only); Java failover tests check a worker restarts, not the data | Weak |
| Publisher commit order; a batch is a contiguous run committed atomically | single apply worker; `worker.c:yb_close_batch` | TAP 232, 235 (final state), 236, 241 | Partial: no cross-table order check |
| Progress is atomic with the applied rows, never moves backward, and goes with its scope | `worker.c:yb_record_applied_xact`, `yb_apply_progress.c`, deletions listed above | TAP 204, 250 (DDL rolled back with its progress); Java `TestPgSubscriptionApplyProgress` (DROP) | Partial: REFRESH deletion untested |
| Feedback never confirms past a local commit | `worker.c:send_feedback`, `store_flush_position`; pull `get` up to flush | TAP 232, 230, 257 (inside a transaction); 270 (a long sync, failing) | Partial: fails during a sync (limitation 3) |
| Tablesync hand-off loses and duplicates nothing | `tablesync.c:LogicalRepSyncTableStart` (S), `worker.c:should_apply_changes_for_rel`, `yb_set_last_commit_ht`, progress-row seed | TAP 205, 206, 257; Java `TestPgSubscriptionLifecycle.testTableSyncWithCopyData` | Partial: 207 fails (limitation 1); no restart in SYNCWAIT or CATCHUP |
| Progress advances on an idle YB publisher; a keepalive never runs ahead of a later record | `cdcsdk_virtual_wal.cc` (`poll_round_complete`), `yb_virtual_wal_client.c:YBCGetVirtualWalSafeTime`, `walsender.c:WalSndKeepaliveIfNecessary` | C++ `TestGetConsistentChangesIncludesSafeTime`, `…PollRoundCompleteSignal`; Java `TestPgReplicationSlot.testKeepaliveSafeTimeViaPgRecvLogical`, `TestPgSubscription.testApplyProgressHybridTimeIsReported`; TAP 240 | Full (N/A for PG) |
| Batching keeps upstream apply semantics except the listed divergences | see the semantics doc | TAP 231–239, 255 (a publication follow commits its batch) | Full; 234's TODOs pin the divergences |
| A replayed DDL commits with its rows and progress, isn't rerun, and is ordered against table sync | `yb_apply_ddl.c:YbExecuteReplicatedDdl`, `tablesync.c:YbSyncTablesBeforeDdl`, `YbEndCatchupBeforeDdl` | TAP 250, 251, 253 (PG only), 254, 256 (inside an open batch) | Partial: a rewrite is applied twice (limitation 6); no multi-node test |
| A failed copy is removed before retry; a non-empty target is refused | `tablesync.c:YbRemovePartialCopy`, `yb_logicalrep_check_table_is_empty` | TAP 220, 221; Java `testTableSyncRetriesAfterCopyFailure` | Full |

Nothing tests:
- the progress row's deletion on REFRESH;
- apply-stream exactly-once across a takeover;
- an apply restart while a table is in SYNCWAIT or CATCHUP;
- pull mode against streaming as a differential test;
- DDL replay on a multi-node subscriber.

## Known limitations and open items

1. **A tablesync worker resumed from FINISHEDCOPY forgets its copy's snapshot.**
   - `yb_reset_origin_progress` zeroes the origin, so the catch-up target is only the apply
     worker's position.
   - If the apply worker hasn't committed anything, that position is 0. The table then goes
     READY, and the apply worker re-applies transactions the copy already holds: duplicates
     without a primary key, a stuck duplicate-key error with one.
   - TAP 207 reproduces it as a TODO. Only a YB publisher is tested, but nothing in the path is
     specific to one.
2. **The progress row assumes one publisher.** It survives `ALTER SUBSCRIPTION ... CONNECTION`
   to another cluster, whose hybrid times it is then compared with, as a start position and on
   BEGIN **[inferred]**. Untested.
3. **A long table sync goes quiet on the publisher.** TAP 270 holds each window past a lowered
   bound, and all three fail (TODO):
   - The tablesync slot isn't polled during the COPY or in SYNCWAIT. Once the two outlast
     `cdc_intent_retention_ms` (8 h by default), its first `START_REPLICATION` fails with
     "Cannot add tablet … unqualified for stream". Every retry reuses the slot, so the worker
     restarts every 5 s and the table never reaches READY.
   - The apply worker waits for SYNCDONE (`wait_for_table_state_change`) without reading its
     stream or sending feedback. A catch-up longer than `wal_sender_timeout` makes the publisher
     drop it. The worker restarts once and nothing is lost.
   - Related, seen only at a lowered retention: `ALTER PUBLICATION ... ADD TABLE` fails the same
     way for a table that existed when the stream was created and went unpolled longer than the
     retention, and the apply worker restart-loops.
4. **A pull-mode slot can hold its checkpoint.**
   - A transaction with no output, such as a DDL, is confirmed only by the next confirmation of a
     later row.
   - On an idle publisher the slot holds retention, and the tablets' explicit checkpoint doesn't
     advance until then ([pull-mode](yb-logical-replication-pull-mode.md#why-peek-and-confirming-with-get)).
5. **#39366.** A relcache in-progress assertion trips in assert builds when a REFRESH run on
   another node removes tables. Its fix is not in this series.
   `TestPgSubscriptionLifecycleMultiNode.testCrossNodeRefreshRemovingTables` runs only in release
   builds until it lands.
6. **A replayed table rewrite applies the table's rows twice.** A YB publisher streams the rows
   its rewrite (`ALTER COLUMN TYPE`) copied as INSERTs in the DDL's transaction, ahead of the
   queue row, and the subscriber's replay of the rewrite copies them again. TAP 256 shows it as a
   TODO. Buffered writes are not the problem: pggate sends them before each DocDB schema change
   in transactional DDL mode (`PgSession::SetupPerformOptionsForDdl`), and 256 checks that an
   added column, a rewrite and a drop each see the rows written before them in the batch.
7. **No conflict reports** for `insert_exists` or `update_exists` (#34102).
8. **REFRESH that removes a syncing table** fails on every node while no apply worker runs.
9. **Fast copy phases 1b and 2** are design only.
10. **The publisher's LSN-type GUC and gflag can disagree [inferred].** The subscriber asks for a
    `HYBRID_TIME` slot when `yb_allow_replication_slot_lsn_types` is on. With the gflag off,
    `CREATE_REPLICATION_SLOT` was seen to fail ("invalid lsn_type 0") rather than fall back.
    Untested from the subscriber.
11. **TODO: `origin = none` doesn't filter on a YB publisher.** `yb_decode.c` sets each change's
    `origin_id` from the record but never calls `FilterByOrigin`, the only way into pgoutput's
    origin filter, so a YB publisher streams changes that a subscription applied. Two-way
    replication loops: TAP 030 dies at its first catch-up, with A's worker restarting on a
    duplicate key. It's a publisher fix, outside the subscriber stack; 030's later sections, the
    conflict checks included, run only after it.
12. **Failing tests with either slot type.**
    - TAP 231 test 2: a 2000-row transaction takes 2001 write RPCs, where fewer than 200 are
      expected.
    - TAP 020 expects a publisher error message that exists only in the test.
    - Upstream ports 003, 013, 027, 031, 037 and 038 fail some subtests.
    - TAP 234's TODO 28 passes, while its siblings 20–27 still fail; the TODO is stale or the
      case no longer pins a divergence. Not looked into.
    - Java `TestPgSubscriptionCatalogRefresh` and `…IndexBuild` never start a cluster: they turn
      off `ysql_yb_ddl_transaction_block_enabled`, and a dependent flag check aborts the master.
    - Java `TestPgSubscriptionLifecycleMultiNode.testApplyWorkerFailsOverAfterNodeKill` passes
      its failover check, then the cluster restart hits a tserver shutdown crash.

## Configuration

Subscriber GUCs, all `PGC_SIGHUP` unless noted:

| Setting | Default | Purpose |
|---|---|---|
| `yb_enable_pg_subscription` (gflag `ysql_yb_enable_pg_subscription`) | off | Enables the subscriber. The gflag also makes the master create the progress table. |
| `yb_subscription_reread_interval_ms` | 10000 | Idle re-read of the subscription |
| `yb_subscription_takeover_probe_interval_ms` | 60000 | How often a launcher re-probes a subscription another node owns |
| `yb_subscription_use_yboutput` (USERSET; set it in config, not per session) | off | Create slots with `yboutput`; needed for replica identity CHANGE |
| `yb_subscription_apply_buffer_writes` | on | Batching phase 1 |
| `yb_subscription_apply_batch_max_txns` | 100 | Batch limit; 1 = commit per remote transaction |
| `yb_subscription_apply_batch_max_bytes` | 4MB | Batch limit |
| `yb_subscription_apply_batch_max_delay_ms` | 100 | Batch limit |
| `yb_subscription_apply_batch_max_commit_spread_ms` | 120000 | Bounds how far a row's commit time may skew from its own transaction's |
| `yb_subscription_apply_batch_recheck_missing` | on | Recheck rows a batched lookup didn't find |
| `yb_subscription_apply_batch_deferred_checks` | batch | `transaction` runs deferred checks at each remote commit |
| `yb_subscription_apply_prefetch_max_rows` | 65536 | Batched lookups; 0 turns them off |
| `yb_subscription_pull_mode` | off | Read at worker start |
| `yb_subscription_pull_interval_ms` | 1000 | Idle poll interval |
| `yb_subscription_pull_max_changes` | 10000 | Changes per poll; 0 = no limit |
| `yb_subscription_replicate_ddl` (SUSET) | off | Replay `ddl_queue` inserts as DDL |
| `yb_test_subscription_skip_feedback` (SUSET, test only) | off | Send no feedback, so a restart is resent everything |

Publisher settings:

| Setting | Purpose |
|---|---|
| `ysql_yb_use_commit_time_ht_in_replication` | Raw hybrid commit times; needed for exactly-once against a YB publisher |
| `ysql_yb_allow_replication_slot_lsn_types` | Lets the subscriber create `HYBRID_TIME` slots; otherwise they are `SEQUENCE` |
| `ysql_yb_publish_ddl_queue` | Lets `ddl_queue` into the stream; must match on masters and tservers |
| `yb_xcluster_ddl_replication.capture_for_logical_replication` (per database) | Capture DDL for a subscriber rather than an xCluster target |
| `yb_enable_replication_slot_query_api` | Required by pull mode |

## Testing

- **TAP** (`src/postgres/src/test/yb_subscription`). Runs the upstream subscription suite,
  plus YB tests 200 and up, against an external YB subscriber
  (`YB_SUBSCRIBER_CONNSTR`) and an external publisher (`PG_PUBLISHER_CONNSTR`).
  - The publisher's type is read from `SELECT version()`, and tests that need one type skip on
    the other.
  - `start_yb_clusters.sh` starts YB-to-YB clusters. `SUB_JOIN_ADDRS` adds subscriber nodes
    (only 206 uses them), `PULL=1` runs every apply worker in pull mode, and `EXTRA_PG_CONF`
    adds settings.
  - Batching is on by default, so the upstream ports also run batched.
  - See the directory's README for flags and the skip list.
- **Java** (`java/yb-pgsql`, `TestPgSubscription*`). Runs on a MiniCluster, with the publisher
  a different database on the same cluster. `TestPgSubscriptionLifecycleMultiNode` uses several
  nodes for ownership and failover.
- **C++** (`src/yb/integration-tests/cdcsdk_consumption_consistent_changes-test.cc`). Covers
  safe time monotonicity and the `poll_round_complete` signal.
- **Benchmark** (`src/postgres/src/test/yb_subscription/bench`). The drain benchmark behind the
  batching numbers.
