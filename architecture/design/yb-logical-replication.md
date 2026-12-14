# Logical replication into a YugabyteDB subscriber

`CREATE SUBSCRIPTION` on a YugabyteDB cluster, receiving from a PostgreSQL or YugabyteDB
publisher. This doc follows the subscriber in the order it is built and reviewed, one layer at a
time. Each layer states what it adds, how it works, and why it is correct: the invariants it
keeps, the argument that they hold, where the argument depends on something outside the layer,
and which tests check it. Feature-level detail for the later layers lives in linked docs.

Code is cited by function name. **[inferred]** marks a claim read from the code but not confirmed
by a run or a test. **[target]** marks behavior that a layer is being rebuilt to have and that
the code on the integration branch does not have yet.

## Contents

- [Background](#background): what upstream assumes that YugabyteDB breaks, the architecture, and
  positions.
- [Layer 1: apply worker lifecycle](#layer-1-apply-worker-lifecycle)
- [Layer 2: apply path into YB relations](#layer-2-apply-path-into-yb-relations)
- [Layer 3: HYBRID_TIME positions and exactly-once](#layer-3-hybrid_time-positions-and-exactly-once)
- [Layer 4: table synchronization](#layer-4-table-synchronization)
- [Layer 5: TAP tests](#layer-5-tap-tests)
- [Layer 6: apply batching](#layer-6-apply-batching)
- [Layer 7: pull mode](#layer-7-pull-mode)
- [Layer 8: DDL replication](#layer-8-ddl-replication)
- [Publisher changes](#publisher-changes): P1 to P3.
- [Correctness summary](#correctness-summary), [Configuration](#configuration),
  [Testing](#testing).

## Layers and status

```mermaid
flowchart LR
  L1[1 lifecycle] --> L2[2 apply path]
  L2 --> L3[3 HYBRID_TIME positions,<br/>exactly-once]
  L2 --> L4[4 tablesync]
  L3 <-. may depend .-> L4
  P1[P1 publisher:<br/>safe time in keepalives] --> L3
  L3 --> L5[5 TAP tests]
  L4 --> L5
  L5 --> L6[6 batching] --> L7[7 pull mode] --> L8[8 DDL replication]
  P2[P2 publisher:<br/>skip rewrite rows] -.-> L8
  P3[P3 publisher:<br/>filter by origin] -.-> L5
```

| Layer | What it adds | Regress tests (Java) | Status |
|---|---|---|---|
| 1 | One apply worker per subscription across the cluster; takeover; catalog freshness | `TestPgSubscriptionLifecycle`, `…LifecycleMultiNode` | PR #40415, in review |
| 2 | Applying changes to DocDB relations | `TestPgSubscription` and 7 more classes | PR #40416, in review |
| 3 | `HYBRID_TIME` slots only; durable progress; skipping resent transactions | `TestPgSubscriptionApplyProgress`, `…HybridTime`, `…FailoverExactlyOnce` | Being rebuilt from the old layers 3–5 |
| 4 | Tablesync: slot names, a failed copy emptied before retry | `TestPgSubscriptionLifecycle` (copy retry) | Code on the integration branch |
| 5 | TAP harness and the upstream suite against YB, run as JUnit | the TAP tests themselves | Code on side branches |
| 6 | Apply batching | none yet | Code on the integration branch |
| 7 | Pull mode | none yet | Code on the integration branch |
| 8 | DDL replication | none yet | Code on the integration branch |

Every layer brings its own Java regress tests, which run a subscription from one database to
another on a MiniCluster. pg_regress (`yb.orig.subscription`) covers syntax only, because it
can't wait for asynchronous apply. The TAP tests are a separate layer.

**State of the code.** The integration branch (`claude/subscription-design-doc-0b546a`) has every
layer, built on the old layering. Its layer 3 still supports `SEQUENCE` slots and tracks hybrid
times beside LSNs. Where that matters, this doc describes the rebuilt layer 3 and marks it
**[target]**. The old layer 4 (`pg_stat_subscription.yb_last_commit_ht`) is dropped.

## Background

### What upstream assumes that YugabyteDB breaks

The apply loop and protocol handling are upstream's. Each layer changes them where one of these
assumptions fails:

| Upstream assumption | Why it fails on YB | Layer |
|---|---|---|
| Catalogs and invalidation are node-local; workers learn of `ALTER SUBSCRIPTION` and of each other's `pg_subscription_rel` changes through sinval | Catalogs are cluster-wide, invalidation is driven by catalog version, and a receiver drops another backend's messages unless they pass a filter | 1 |
| One node runs every worker | Every node runs a launcher that sees every subscription | 1 |
| Rows have a `ctid`, and the heap maintains indexes | Rows are addressed by `ybctid`; DocDB row writes don't maintain PostgreSQL secondary indexes | 2 |
| Origin progress is durable through WAL and checkpoints | No local WAL; nothing local records how far a worker applied, and a worker can move to another node | 3 |
| The publisher's LSN is a byte position that every slot shares | A YB slot's LSNs are counters per slot (`SEQUENCE`) or commit hybrid times (`HYBRID_TIME`); only hybrid times mean the same on every slot | 3 |
| A table's sync slot is named after the node's system identifier | Every YB node has its own `pg_control` | 4 |

### Architecture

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
      PR[(pg_yb_subscription_progress)]
      LK{{advisory lock<br/>per subscription}}
      CAT[(pg_subscription,<br/>pg_subscription_rel)]
    end
    M[master] -. creates .-> PR
  end
  PGW -- stream --> AW
  YBW -- "stream; keepalive position = safe time" --> AW
  SQLB -- poll --> AW
  AW -- "rows + progress, one transaction" --> UT
  AW -- same transaction --> PR
  TS -- "COPY, catch-up" --> UT
  AW -. holds .- LK
  LB -. probes .- LK
  LA -. read .- CAT
  LB -. read .- CAT
```

| Component | Role | Layer |
|---|---|---|
| Launcher | One per node. Starts an apply worker for each enabled subscription whose lock no other node holds. | 1 |
| Advisory lock | A session-scoped YB advisory lock keyed on the subscription OID in an internal database. Being cluster-wide is what makes ownership single. | 1 |
| Apply worker | One per subscription across the cluster. Streams or polls from the publisher, applies changes to DocDB, and drives table sync. | 1, 2 |
| `yb_system.pg_yb_subscription_progress` | Durable progress per worker: `(subid, relid) → end_lsn`. `relid = 0` is the apply worker. Created by the master. | 3 |
| VWAL safe time | A hybrid time at or below which a YB publisher has sent every commit. Carried as the keepalive position (P1). | 3, P1 |
| Tablesync workers | One per table being synced, only on the apply worker's node. Each copies its table at a snapshot, then catches up from its own slot. | 1, 4 |

### Positions

On a `HYBRID_TIME` slot every record of a transaction carries the transaction's commit hybrid
time as its LSN: BEGIN's `final_lsn` is `commit_ht` and COMMIT's `end_lsn` is `commit_ht + 1`.
A commit hybrid time is the same on every slot of the publisher, so positions from different
slots, nodes and worker lifetimes compare directly. That is why layer 3 supports only
`HYBRID_TIME` slots: it lets the subscriber run upstream's LSN logic unchanged against both
publisher types.

| Position | What it is | PG publisher | YB publisher, `HYBRID_TIME` slot |
|---|---|---|---|
| `final_lsn` (BEGIN) | Where the transaction's commit record starts | WAL byte position | `commit_ht` |
| `end_lsn` (COMMIT) | Where the commit record ends | WAL byte position | `commit_ht + 1` |
| keepalive position | `walEnd` of a keepalive: nothing that ends at or before it is still to come | WAL send position | VWAL safe time − 1 (P1) **[target]** |
| `last_received` | Highest position received, from data and keepalives | as upstream | as upstream **[target]** |
| progress row `end_lsn` | `end_lsn` of the last transaction committed locally | durable on YB | durable on YB |
| `srsublsn` / `relstate_lsn` | A table's sync position in `pg_subscription_rel` | LSN | hybrid time, in the same LSN form |

Right after connecting, the worker reads the publisher's `version()` and whether it allows LSN
types, in one query (`YbQueryPublisher`). It refuses to start if it can't read the version,
because a YB publisher mistaken for PG would fail silently.

---

## Layer 1: apply worker lifecycle

**Adds:** at most one apply worker per subscription across the cluster, takeover by another node,
and workers that see catalog changes made on other nodes. No upstream protocol or apply logic
changes.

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
    W->>P: connect, read version()
    W->>P: START_REPLICATION
    W->>W: apply loop
  end
```

The launcher's probe (`YbProbeSubscriptionOwnedElsewhere`) is a no-wait acquire followed by an
immediate release, so it never holds the lock. A probe that finds the lock held is cached, and
the subscription is not probed again for `yb_subscription_takeover_probe_interval_ms` (60 s).
That bounds how long a takeover takes. The worker still takes the lock itself
(`yb_acquire_subscription_lock`), because two launchers can both see it free. The loser of that
race exits after three attempts.

Origin memory is per node, and origin IDs are reused, so a worker never trusts the origin it
finds: it clears it before `replorigin_session_setup`. The origin is advanced in memory at each
local commit (`RecordTransactionCommit`, YB branch) and never checkpointed.
`StartupReplicationOrigin` removes any checkpoint file an older binary left, so a rollback can't
load stale progress. At this layer a worker therefore starts from the slot's confirmed position;
layer 3 gives it a durable start point.

### Takeover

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
  B->>D: take lock
  B->>B: start streaming
```

When the owner exits normally or with an ERROR (DISABLE, ALTER, an apply error, disconnect),
`yb_apply_worker_onexit` stops the node's tablesync workers *before* releasing the lock. It
doesn't run on a signal kill, which restarts the postmaster and so kills the tablesync workers
too. A tablesync worker also exits on its own when no apply worker owns the subscription on its
node (`YbExitIfNoApplyWorker`). When the owner's node dies, the lock is freed when DocDB expires
the dead session **[inferred: the expiry path is outside the subscriber code]**.

### Catalog freshness

Three mechanisms keep workers current with catalog changes made on other nodes:

- **Re-read on idle.** An idle worker re-reads its subscription every
  `yb_subscription_reread_interval_ms` (10 s), skipping it while the shared catalog version is
  unchanged. The launcher, `maybe_reread_subscription` and tablesync state polling refresh their
  catalog snapshot before reading.
- **Sinval.** Subscription catcache messages, and a whole-catalog flush of `pg_subscription` or
  `pg_subscription_rel`, pass the cross-process filter (`YbIsCrossProcessInvalMessage`). This
  restores upstream's tablesync → apply coordination. In per-database catalog version mode,
  `SICleanupQueue` resets a lagging logical replication worker rather than drop one of these
  messages. Other lagging backends are not reset: a reset would fail their open transaction,
  while a missed subscription message only leaves a cache entry stale.
- **Before each transaction.** `begin_replication_step` invalidates the catalog snapshot and
  checks the shared catalog version, then catches up again if DDL committed in between. A
  background worker never runs PostgresMain's per-statement check, so without this it would keep
  writing with a schema from before a subscriber-local ADD COLUMN or TRUNCATE.

Catalog writes are split by who has to act on them. Writes only the writer's node consumes, or
that happen inside DDL that already bumps the version, are plain DML
(`YB_BEGIN_NON_DDL_SYS_TABLE_WRITE`): `pg_subscription_rel` state and the `subskiplsn` reset.
Writes other nodes must act on bump the catalog version: `DisableSubscription`, so the owner exits
through its re-read, and `UpdateTwoPhaseState`, because a later worker on any node reads
`two_phase`.

`DROP SUBSCRIPTION` requires a disabled subscription, unlike PG. DROP can only stop workers on its
own node and then drops the slot with WAIT, so it would hang if the owner ran elsewhere. Disabled,
the owner exits through the re-read and the WAIT covers it. A REFRESH that removes a table still
syncing must stop that table's tablesync worker, so it runs only on the owner's node and fails
fast elsewhere. Removing a READY or SYNCDONE table works from any node.

### Correctness

**Invariant 1.1: at most one apply worker per subscription runs in the cluster.**
- A worker applies only while it holds the subscription's advisory lock, taken exclusively and
  scoped to its session. DocDB grants an exclusive advisory lock to one session at a time, so two
  workers can't both hold it.
- The launcher's probe is only an optimization: a stale probe result can delay a start, but can't
  start a second owner, because the worker takes the lock itself.
- What this relies on: the lock outlives its holder only until DocDB expires a dead session. A
  partitioned owner whose session expires while the process keeps running is not stopped by
  layer 1 **[inferred]**. Layer 3 closes that window for data (invariant 3.4).

**Invariant 1.2: tablesync workers run only on the owner's node.**
- They're started only by the apply worker, on its node.
- On a normal or ERROR exit the apply worker stops them before releasing the lock, so no other
  node can start an owner while they run. On a signal kill the postmaster restart takes them
  down. `YbExitIfNoApplyWorker` covers a tablesync worker that outlives its apply worker any other
  way.
- This matters because two tablesync workers for one table would both stream from the same sync
  slot.

**Invariant 1.3: a worker acts on the catalog as of its current transaction.** Each transaction
starts with a fresh catalog snapshot and a version check, and DDL that commits in between is
caught up. Between transactions, a missed invalidation only delays a re-read by at most the
re-read interval.

**Known gaps** (open findings on PR #40415, being fixed):
- After DISABLE then ENABLE, a node that cached "owned elsewhere" may not start a worker until the
  entry is pruned, which only happens while the subscription is disabled.
- A concurrent probe from another launcher reads as "owned elsewhere", so if that launcher can't
  launch, this node waits a full probe interval.
- REASSIGN OWNED rewrites `pg_subscription.subowner` without bumping the catalog version unless
  `yb_always_increment_catalog_version_on_ddl` is on.

**Tests:** `TestPgSubscriptionLifecycleMultiNode` (`testOnlyOneApplyWorkerAcrossNodes`,
`testApplyExitStopsTablesyncWorkers`, `testApplyWorkerFailsOverAfterNodeKill`, cross-node ALTER,
DISABLE and REFRESH), `TestPgSubscriptionLifecycle`. Not covered: a network partition, a lost lock,
a slow-exiting owner.

**Limitations:**
- A REFRESH that removes a syncing table fails on every node while no apply worker runs.
- #39366: a relcache in-progress assertion trips in assert builds when a REFRESH run on another
  node removes tables. `testCrossNodeRefreshRemovingTables` runs only in release builds until it
  lands.

---

## Layer 2: apply path into YB relations

**Adds:** `ExecSimpleRelationInsert`, `ExecSimpleRelationUpdate` and `ExecSimpleRelationDelete`
branch to a YB implementation for YB relations. The upstream apply code around them is unchanged.

```mermaid
flowchart TD
  C[change from the publisher] --> K{"relation has a PK, and no<br/>secondary index, old-row trigger,<br/>CHECK or stored generated column?"}
  K -- yes --> U{"UPDATE that changes the key,<br/>leaves a NOT NULL column unsent,<br/>or targets a partitioned table?"}
  U -- no --> B["blind write: ybctid from the sent key columns;<br/>DocDB reports rows affected"]
  U -- yes --> R
  K -- no --> R["read the row: PK index, or upstream's rules<br/>(usable index under REPLICA IDENTITY FULL, else seq scan)"]
  R --> KC{key changed?}
  KC -- yes --> DI["delete + insert (YBCExecuteUpdateReplace)"]
  KC -- no --> W["write the sent columns;<br/>update only the indexes whose columns changed"]
  B --> M{row missing?}
  W --> M
  M -- yes --> LOG["upstream's LOG report and<br/>update_missing / delete_missing counter"]
```

- **Write without a read when possible.** If nothing needs the stored row, the `ybctid` is
  derived from the key columns the publisher sent and the row is written blind
  (`YbApplyCanSkipLocalFetch`, `YbReplUpdateNeedsLocalRow`). A blind write asks DocDB how many
  rows it touched, which costs a synchronous write but no read.
- **Lookup.** No dirty-snapshot wait and no tuple lock. `REPLICA IDENTITY USING INDEX` is rejected
  (#1124), so the primary key is the only index-based identity.
- **UPDATE** writes only the columns the publisher sent, so subscriber-only columns keep their
  values. Secondary index entries are removed and inserted by the apply path itself.
- **Conflicts.** A replicated INSERT or UPDATE that hits an existing key fails with DocDB's
  duplicate-key error and retries as on PG, without upstream's `insert_exists`/`update_exists`
  report or counter (#34102).
- **Error context.** Workers keep the PG error context on DocDB errors
  (`yb_keep_docdb_error_context`). It names the failing change and carries the finish LSN that
  `ALTER SUBSCRIPTION ... SKIP` needs. The SKIP check against node-local origin progress is
  skipped on YB.
- **TRUNCATE** (only a PG publisher sends one) runs in DDL mode, joining the apply transaction when
  DDL in a transaction block is enabled.

### Correctness

**Invariant 2.1: applying a change leaves the row and its indexes as upstream would.**
- *Blind write.* Taken only when no part of the write depends on the stored row: no secondary
  index to maintain, no trigger or constraint that reads the old row, no stored generated column,
  and, for UPDATE, every NOT NULL column supplied and the key unchanged. Writing the sent columns
  at the `ybctid` derived from the key then produces the same row as upstream's
  read-modify-write.
- *Read path.* With a read, the apply path maintains secondary indexes itself, deleting the old
  entries and inserting the new ones for the columns that changed, which is what the heap's index
  maintenance does upstream.
- *Key change.* A delete plus insert in one transaction is equivalent to upstream's UPDATE that
  moves the tuple.

**Invariant 2.2: a missing row is reported as upstream reports it.** Both the read path and the
blind write learn whether a row was found (rows affected), so `CT_UPDATE_MISSING` and
`CT_DELETE_MISSING` are reported at upstream's level and counted.

**Invariant 2.3: each remote transaction is applied in one local transaction.** The rows of a
remote transaction commit or abort together, as upstream.

**What this layer doesn't give:** exactly-once. Origin progress is in memory only (layer 1), so a
restarted worker starts from the slot's confirmed position and is resent everything after it. A
resent INSERT then fails on a duplicate key until it is skipped. Layer 3 fixes this.

**Tests:** `TestPgSubscription` (17 tests), `…ApplyChecks`, `…CatalogRefresh`, `…IndexBuild`,
`…PartitionUpdate`, `…SecondaryIndex`, `…SkipTransaction`, `…SubscriberOnlyColumn`,
`…YbOutputChange`. The TRUNCATE in DDL mode and the key-changing UPDATE are covered only by TAP
runs against a PG publisher (010, 200).

**Limitations:**
- No conflict reports for `insert_exists` or `update_exists` (#34102).
- Without DDL in a transaction block, a TRUNCATE mixed with DML is not applied atomically.

---

## Layer 3: HYBRID_TIME positions and exactly-once

**Adds:** `HYBRID_TIME` slots for a YB publisher, a durable progress row written in the apply
transaction, a restart point read from that row, and a skip for transactions the publisher
resends. Needs P1 for progress on an idle publisher. This is the layer being rebuilt; the
differences on the integration branch are listed at the end.

### Slots

The subscriber creates `HYBRID_TIME` slots, for the subscription and for table sync, on a YB
publisher. It refuses to run on a YB slot of any other type, including one given with
`create_slot = false` **[target]**: a `SEQUENCE` slot's LSNs are counters that the VWAL recomputes
from the slot's restart point on every reconnect, so a position recorded on one slot or one
connection means nothing on another. The publisher must allow LSN types
(`ysql_yb_allow_replication_slot_lsn_types`, an AutoFlag that is on in new clusters).

### The progress row

`yb_system.pg_yb_subscription_progress` is an ordinary YSQL table in the internal `yb_system`
database, keyed by `(subid, relid)` and holding the `end_lsn` of the last transaction committed
locally. The master creates it in a background task when `ysql_yb_enable_pg_subscription` is set
(`YsqlManager::SubscriptionProgressBgTask`). Only superusers can read it. Postgres reaches it the
way LISTEN/NOTIFY reaches `pg_yb_notifications`, through a hand-built relation flagged
`belongs_to_yb_system_db` (`yb_progress_relation`), so its write is buffered with the applied rows
instead of costing a round trip.

```mermaid
sequenceDiagram
  participant P as publisher
  participant W as apply worker
  participant D as DocDB
  P->>W: BEGIN (final_lsn = commit_ht)
  W->>W: begin_replication_step
  P->>W: INSERT / UPDATE / DELETE
  W->>W: buffer row and index writes
  P->>W: COMMIT (end_lsn = commit_ht + 1)
  W->>W: upsert progress (subid, relid, end_lsn) into the same buffer
  W->>D: commit: rows and progress together
  W->>W: advance origin in memory, store_flush_position
  W->>P: feedback: flush = end_lsn of the last local commit
```

The row is written from the commit path, inside the transaction being committed
(`yb_record_applied_xact`), as an upsert, and only when the new position is past the stored one.
It is deleted with its scope: a tablesync worker's row when its table goes READY, the rows of
tables a REFRESH removes, all rows on DROP, and a table's row when a replicated DDL drops the
table.

### Restart

```mermaid
sequenceDiagram
  participant W as apply worker (any node)
  participant D as DocDB
  participant P as publisher
  W->>D: read progress row → R
  W->>W: origin := R
  W->>P: START_REPLICATION from R
  P-->>P: drop transactions with end_lsn <= R
  P->>W: BEGIN of a transaction still resent
  alt final_lsn < R (applied before the restart)
    W->>W: skip through the subskiplsn path
    W->>P: commit still acknowledged
  else
    W->>W: apply
  end
```

A restarted worker on any node sets its origin to the row's `end_lsn` R before it starts
streaming (`7dbf871da4d`), so the walsender drops what was already applied. Whatever still
arrives is checked in `apply_handle_begin` by `yb_xact_already_applied`: a transaction whose
`final_lsn` is below R was applied before the restart and is skipped through the `subskiplsn`
path, so its commit is still acknowledged. With `HYBRID_TIME` slots the test is the same against
both publisher types **[target]**.

### Feedback and an idle publisher

`send_feedback` reports `write` as the last position received, and `flush` and `apply` as the
`end_lsn` of the last transaction committed locally, as upstream. When nothing is pending, upstream
reports the received position as flushed too; on a YB publisher that is the keepalive position.

A YB publisher's position between transactions is the VWAL safe time. With P1 the walsender sends
it as the keepalive's position on `HYBRID_TIME` slots **[target]**, so upstream's `last_received`
advances on an idle publisher. That position drives the tablesync hand-off (layer 4) and feedback.
The VWAL sends a keepalive only after a complete poll round with no records
(`YBCPollRoundCompleteWithNoRecords`). Its value is the VWAL safe time once the batch has been
handed to decoding, and otherwise the commit time of the last decoded record, minus 1 either way
(`YBCGetVirtualWalSafeTime`).

```mermaid
sequenceDiagram
  participant V as VWAL
  participant S as walsender
  participant W as apply worker
  V->>S: empty response, poll round complete, safe time T
  S->>W: keepalive, position T − 1
  W->>W: last_received := max(last_received, T − 1)
  W->>W: process_syncing_tables(last_received)
  W->>S: feedback: nothing pending, flush = T − 1
```

### Correctness

Exactly-once rests on four invariants. Let R be the progress row's `end_lsn`.

**Invariant 3.1: R commits atomically with the rows it describes.** The upsert is in the apply
transaction's write buffer, so DocDB commits or aborts both. After any crash, the rows of every
transaction with `end_lsn <= R` are committed, and no transaction past R has left a row behind.
This needs the single worker to apply transactions in publisher commit order, which it does: one
worker, and the VWAL emits commits in strictly increasing hybrid time, shipping everything that
shares a commit time as one transaction.

**Invariant 3.2: R never moves backward.** The upsert writes only a larger position. A
transaction that is skipped still commits locally and records its position.

**Invariant 3.3: a position means the same on every slot.** On a `HYBRID_TIME` slot a transaction's
LSNs are its commit hybrid time, which every slot of the publisher reports alike. So R, recorded
on one node, in one worker lifetime, against one slot, is a valid start point for any later
worker on any node, and for a slot replaced with `ALTER SUBSCRIPTION ... SET (slot_name)` or
dropped and recreated. Refusing `SEQUENCE` slots is what makes this hold: on one, R would filter
the wrong transactions, silently.

*Argument.* Take any remote transaction T with `end_lsn` E.
- If the worker stops before T commits locally, T's rows and the row's advance to E abort together
  (3.1). R < E, so T is neither filtered at START_REPLICATION nor skipped on BEGIN: it is applied
  after the restart, once.
- If T committed locally, R ≥ E (3.1, 3.2). A restart starts at R, so the walsender drops T; if it
  resends T anyway, T's `final_lsn` < E ≤ R and the BEGIN check skips it.
- Feedback never confirms past the last local commit, so the publisher can't discard a transaction
  that is not yet in DocDB (3.5).

**Invariant 3.4: two owners can't both apply a transaction [inferred].** If a partitioned owner
outlives its lock (invariant 1.1), both workers upsert the same `(subid, 0)` row in their apply
transactions. DocDB's write-write conflict detection lets at most one of two overlapping
transactions commit; the loser errors, restarts, and reads the winner's R. The argument relies on
every apply transaction writing the row, which 3.1 already requires.

**Invariant 3.5: feedback confirms only what is durable.**
- `flush` is the `end_lsn` of the last local commit, or the keepalive position when nothing is
  pending.
- A keepalive position T − 1 promises that no commit with `end_lsn <= T − 1` is still to come on
  the slot. With nothing pending, every such commit was received and committed locally.
- The transaction being received is never confirmed: every record of it carries its commit LSN,
  and the VWAL counts a transaction confirmed only once its commit LSN is (TAP 257).
- Confirming the keepalive position can move the slot past the last commit. That is correct:
  there is nothing between them.

**Invariant 3.6 (P1): a keepalive never runs ahead of a later record.** The VWAL raises its safe
time for a batch before any of the batch's rows are sent, so the walsender uses it only once the
batch has been handed to decoding. The decoder raises an ERROR if a record ever commits at or
below a keepalive already sent.

**What R is not:** it isn't tied to a publisher. It survives `ALTER SUBSCRIPTION ... CONNECTION`
to another cluster, whose hybrid times it is then compared with **[inferred]**. Untested.

**Tests:**
- `TestPgSubscriptionApplyProgress`: resend skip, repeated restarts, DROP removes the row.
- `TestPgSubscriptionHybridTime`:
  - slots are `HYBRID_TIME`;
  - a `SEQUENCE` slot is refused (ignored until the rebuild);
  - a restart resumes from the row;
  - feedback never passes a transaction being received;
  - `confirmed_flush_lsn` never passes the row (552 samples, idle included);
  - a table reaches READY on an idle publisher.
- `TestPgSubscriptionFailoverExactlyOnce`: about 15,000 rows across a node kill, with and without
  feedback, exactly matching the publisher.
- TAP 204, 232, 235, 257, 258 (layer 5).

Not covered: two owners at once (3.4); a progress row carried to another publisher.

**Degrades when:** the progress table is missing (the GUC is on but the gflag isn't, so the master
never created it). Then a WARNING is logged once per process, nothing is recorded or skipped, and
apply is at-least-once.

**On the integration branch** (old layers 3–5, until the rebuild lands):
- `SEQUENCE` slots are accepted; a worker on one resumes from the slot's confirmed position and
  relies on the BEGIN check alone.
- The worker tracks `yb_remote_commit_ht` and `yb_last_commit_ht` beside LSNs, takes the VWAL
  safe time from the keepalive's timestamp field, and seeds its position from the row's
  `commit_ht` column.
- The BEGIN check against a YB publisher compares commit hybrid times, which needs
  `ysql_yb_use_commit_time_ht_in_replication` on the publisher.
- `pg_stat_subscription.yb_last_commit_ht` exists, with its catalog migration.

---

## Layer 4: table synchronization

**Adds:** tablesync slot names that every node agrees on, and a failed copy emptied before it is
retried. The hand-off itself is upstream's, made correct on YB by layer 3's positions.

### States

```mermaid
stateDiagram-v2
  [*] --> INIT: CREATE / REFRESH
  INIT --> DATASYNC: tablesync, table must be empty
  DATASYNC --> DATASYNC: retry, partial copy removed
  DATASYNC --> FINISHEDCOPY: copied at snapshot S
  FINISHEDCOPY --> SYNCWAIT: tablesync (shared memory)
  SYNCWAIT --> CATCHUP: apply sets target = max(S + 1, apply position)
  CATCHUP --> SYNCDONE: tablesync reaches target, at X
  SYNCDONE --> READY: apply position >= X
  READY --> [*]
```

| State | Written by | Stored in |
|---|---|---|
| INIT | CREATE / REFRESH | catalog |
| DATASYNC, FINISHEDCOPY, SYNCDONE | tablesync worker | catalog |
| SYNCWAIT | tablesync worker | shared memory |
| CATCHUP | apply worker | shared memory |
| READY | apply worker, after dropping the table's origin and progress row | catalog |

### Hand-off

On a YB publisher the snapshot name returned by `CREATE_REPLICATION_SLOT` is a hybrid time S, and
the COPY reads at exactly S, so it holds every commit with `commit_ht <= S`. In LSN form that is
every commit with `end_lsn <= S + 1`, which is the tablesync worker's start position
**[target: the integration branch uses S and a strict comparison instead]**.

```mermaid
sequenceDiagram
  participant A as apply worker
  participant T as tablesync worker
  participant P as publisher
  T->>P: CREATE_REPLICATION_SLOT → snapshot S
  T->>T: advance origin to S + 1, own transaction
  T->>P: COPY at S
  T->>T: FINISHEDCOPY, then SYNCWAIT
  A->>T: CATCHUP, target = max(S + 1, last_received)
  T->>P: stream from its slot: commits after S
  T->>T: SYNCDONE at X >= target
  Note over A: skips the table's changes until SYNCDONE,<br/>then applies those with final_lsn >= X
  A->>A: READY once last_received >= X
```

- **Slot name.** `ReplicationSlotNameForTablesync` ends the name with the universe UUID instead
  of `GetSystemIdentifier()`. A per-node suffix made a sync that moved nodes look for a slot that
  was never created and retry forever, and made DROP or REFRESH from another node leave the slot
  behind on the publisher. The universe UUID is the same on every node, never changes, and differs
  between clusters, which is all the suffix is for.
- **Origin.** The tablesync origin's advance commits in its own transaction before the copy. With
  object locking, a long copy would otherwise hold `pg_replication_origin` and block other
  tables' copies (TAP 252).
- **Failed copy.** The COPY commits every `yb_default_copy_from_rows_per_transaction` rows, so a
  failed copy leaves rows behind. A table must be empty when its sync enters DATASYNC, so a worker
  that starts in DATASYNC removes everything in it before copying again (`YbRemovePartialCopy`). A
  published table is left for the user to truncate. See
  [fast-tablesync-copy](yb-logical-replication-fast-tablesync-copy.md).

### Correctness

**Invariant 4.1: each of a table's commits lands exactly once.** Positions on the tablesync slot
and the apply slot are both commit hybrid times (invariant 3.3), so the three ranges below are
disjoint and cover every commit:

| Commit | Applied by | Why |
|---|---|---|
| `commit_ht <= S` | the COPY | the COPY reads at S |
| `S < commit_ht < X` | the tablesync worker | its slot starts after S; it stops at SYNCDONE once its position reaches X |
| `commit_ht >= X` | the apply worker | `should_apply_changes_for_rel` applies the table's changes once SYNCDONE and `final_lsn >= X`, as upstream |

The middle row needs the tablesync worker to have applied everything below X. It reaches X either
by committing a transaction whose `end_lsn` is X, or through a keepalive position X, which promises
that nothing below it is still to come on its slot (3.5). Upstream takes the maximum, so a
keepalive can't pull its position back below a commit it applied.

This is the argument upstream makes with byte LSNs. On YB it holds only because the two slots
share positions. On a `SEQUENCE` slot the apply worker's and the tablesync worker's counters are
unrelated, which is why the integration branch had to hand off on hybrid times beside the LSNs.

**Invariant 4.2: the apply worker's position is never behind what it applied.** After a restart
its position starts at the progress row's R (layer 3), so it never answers SYNCWAIT with 0 while it
has skipped the table's transactions since S as the tablesync worker's.

**Invariant 4.3: a copy starts on an empty table.** DATASYNC requires an empty table, and a retry
removes the previous attempt's rows first, so a retry neither duplicates rows nor hits a unique
key.

**Invariant 4.4: a sync finds its slot from any node.** The name depends only on the
subscription, the table and the universe.

**Tests:** `TestPgSubscriptionLifecycle.testTableSyncWithCopyData`,
`testTableSyncRetriesAfterCopyFailure`; TAP 205, 206 (slot name, a sync resumed on another node),
207, 220, 221, 252. Java coverage is still needed for slot names and for reading progress inside
a transaction.

**Limitations:**
- **A tablesync worker resumed from FINISHEDCOPY forgets its copy's snapshot.**
  `yb_reset_origin_progress` zeroes its origin, so its catch-up target is only the apply worker's
  position. TAP 207 reproduces it as a TODO; it is tracked in #40435.
- **A long sync goes quiet on the publisher.** The tablesync slot isn't polled during the COPY or
  in SYNCWAIT, and once both outlast `cdc_intent_retention_ms` (8 h by default) its first
  `START_REPLICATION` fails with "Cannot add tablet … unqualified for stream". The worker then
  restarts every 5 s and the table never reaches READY. The apply worker also sends no feedback
  while it waits for SYNCDONE, so a catch-up longer than `wal_sender_timeout` makes the publisher
  drop it once. TAP 270 holds each window and fails (TODO).
- **A COPY restarts from scratch** whenever its apply worker exits. Fast copy phases 1b and 2 are
  design only.

---

## Layer 5: TAP tests

**Adds:** the harness that runs upstream's subscription suite, plus YB tests 200 and up, against
a YB subscriber, and a JUnit wrapper that runs each `.pl` file as a test case so CI collects the
results.

```mermaid
flowchart LR
  J[JUnit: TestPgSubscriptionTap<br/>one test per .pl] --> PL[prove: t/NNN_*.pl]
  PL --> EN[ExternalNode<br/>init/start/stop are no-ops]
  EN -- "node name → database" --> PUBC[(publisher cluster<br/>PG or YB)]
  EN -- "node name → database" --> SUBC[(YB subscriber cluster)]
  PUBC -- replication --> SUBC
```

- The tests run against an external subscriber (`YB_SUBSCRIBER_CONNSTR`) and publisher
  (`PG_PUBLISHER_CONNSTR`). The publisher's type is read from `SELECT version()`, and tests that
  need one type skip on the other.
- `SubscriptionCommon.pm` maps each node name to a database on one of the two clusters, so tests
  that create more nodes (030, 100) run without a local initdb.
- `start_yb_clusters.sh` starts YB-to-YB clusters. `SUB_JOIN_ADDRS` adds subscriber nodes,
  `PULL=1` runs every apply worker in pull mode, and `EXTRA_PG_CONF` adds settings.
- The JUnit wrapper starts two single-node MiniClusters. A test that fails only in its TODO counts
  as a pass. Known failures are skipped unless `YB_TAP_RUN_KNOWN_FAILURES=1`.

**What it proves.** The upstream suite checks that YB keeps upstream's user-visible behavior; the
200-series checks the YB-specific invariants of layers 1–4 and 6–8 end to end, often under a
restart or a kill. A TAP pass is evidence for an invariant, not a regress test for its layer: each
layer carries its own Java tests.

**Limitations:**
- 022 and 038 need a local initdb that the harness can't simulate.
- Known failures: 003, 013, 020, 027, 031, 037; 207 (layer 4); 030 (P3); 100's UNLOGGED section,
  which then needs REPLICA IDENTITY USING INDEX, unsupported by design.
- The full suite takes about 105 minutes, one JVM per test. CI needs `IPC::Run`, `ysqlsh` and
  `yb-ts-cli`.

---

## Layer 6: apply batching

**Adds:** apply without one waited RPC per row, index entry, lookup and progress row, and one
commit per remote transaction. Detail: [apply-batching](yb-logical-replication-apply-batching.md)
and [apply-batching-semantics](yb-logical-replication-apply-batching-semantics.md).

- A transaction's writes are buffered in pggate.
- Consecutive received transactions are grouped into one local REPEATABLE READ transaction with
  one progress row, carrying the batch's last `end_lsn`.
- The rows that queued UPDATEs and DELETEs need are read in one round trip per run.
- Tablesync workers buffer but never group.
- After a failure, the first transaction runs unbuffered so a real conflict reports from its
  change, and batches then grow 1, 2, 4, … up to the limit.
- Batching is off when the progress table is missing.

```mermaid
flowchart TD
  B[BEGIN received] --> J{"can join the open batch?<br/>buffered, no breaking catalog change"}
  J -- no --> C1[close the batch: commit rows + progress] --> O[open a new batch]
  J -- yes --> A[apply into the batch]
  O --> A
  A --> E[COMMIT received]
  E --> L{"limit reached: txns, bytes,<br/>delay, commit spread?<br/>or nothing more available"}
  L -- yes --> C2[close the batch] --> F[feedback: flush = batch's last end_lsn]
  L -- no --> B
```

### Correctness

**Invariant 6.1: a batch is a contiguous run of remote transactions committed atomically with
one progress row.** Invariants 3.1–3.2 then hold per batch, and the exactly-once argument of
layer 3 is unchanged: after a failure, either the whole batch and its R are committed, or none of
it is, and the batch is resent and reapplied.

**Invariant 6.2: feedback and positions don't run ahead of an open batch.**
- While a batch is open its transactions are pending, so `flush` stays at the last closed batch.
- A keepalive position is taken only when no batch is open; the transport reports "nothing
  available" first so the batch closes.

**Invariant 6.3: grouping keeps upstream's apply semantics except the listed divergences.** The
most serious: an UPDATE or DELETE can miss a row a local session committed after the batch's read
point. The missing-row recheck turns that into a batch failure. Deferred FKs enabled ALWAYS are
checked once per batch, and transaction-scoped state spans the batch. TAP 234 pins each divergence
as a TODO.

**Tests:** TAP 231–239, 255. No Java tests yet; this layer needs them.

**Limitations:** TAP 231 test 2 fails: a 2000-row transaction takes 2001 write RPCs, where fewer
than 200 are expected. TAP 234's TODO 28 passes while 20–27 still fail, which hasn't been looked
into.

---

## Layer 7: pull mode

**Adds:** with `yb_subscription_pull_mode`, the apply worker polls its slot over an ordinary
connection instead of holding a walsender for its whole life. It's a second transport behind the
walreceiver interface; the apply loop, batching and error handling are unchanged. YB publisher
only; tablesync workers still stream. Detail: [pull-mode](yb-logical-replication-pull-mode.md).

```mermaid
sequenceDiagram
  participant W as apply worker
  participant P as publisher (SQL)
  loop every poll
    W->>P: read current hybrid time H, then pg_logical_slot_peek_binary_changes
    P->>W: rows from the slot's confirmed position, then H as a last row
    W->>W: apply (skip on BEGIN what the row covers)
    W->>P: pg_logical_slot_get_binary_changes up to flush
  end
```

### Correctness

**Invariant 7.1: exactly-once without a start point.** A peek always starts at the slot's
confirmed position, so START_REPLICATION's filtering is not available. Everything at or below R
that is returned again is skipped on BEGIN (`final_lsn < R`), so layer 3's argument holds with
the BEGIN check alone.

**Invariant 7.2: the slot is confirmed only up to a local commit.** `get` consumes only up to the
flush position, which is the last local commit.

**Invariant 7.3: the poll's hybrid time is a valid keepalive.** H is read before the peek starts.
A peek returns every commit made before it started, which needs the publisher fix that makes a
call return what was committed before it, so every commit at or before H is in the result. A poll
cut short by its row limit reports no H.

**Tests:** TAP 240, 259; `PULL=1` runs the whole suite in pull mode. No Java tests yet.

**Limitations:** a transaction with no output, such as a DDL, is confirmed only by the next
confirmation of a later row, and on an idle publisher the slot holds retention until then.

---

## Layer 8: DDL replication

**Adds:** with `yb_subscription_replicate_ddl`, an insert into the publisher's
`yb_xcluster_ddl_replication.ddl_queue` is applied and then executed in the same local
transaction. Detail: [ddl](yb-logical-replication-ddl.md) and, design only,
[ddl-multi-database](yb-logical-replication-ddl-multi-database.md).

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
  W->>D: commit: rows, DDL and progress together
  opt ALTER PUBLICATION added tables
    W->>D: commit any open batch
    W->>W: exit, so the walsender rereads its tables
  end
```

### Correctness

**Invariant 8.1: a replayed DDL commits with its rows and its progress, and is never rerun.** The
DDL runs in the apply transaction, so it, the rows around it and the progress row commit or roll
back together (layer 3). After a restart, a committed DDL's transaction is at or below R and is
skipped; an uncommitted one left nothing behind and is replayed.

**Invariant 8.2: replayed DDL and table sync don't interleave.**
- A copy starts only once the apply worker has passed the copy's snapshot.
- A DDL runs only when no table that has started its copy is short of READY.
- Catch-up never crosses a DDL.

**Invariant 8.3: following a publication change loses nothing.** A YB walsender reads its
publication's tables only when it starts, so a replayed `ALTER PUBLICATION` that adds tables makes
the apply worker exit after the commit. It commits any batch it kept open first; exiting with it
open replayed the batch until a DDL ended one (TAP 255).

**Tests:** TAP 250, 251, 253 (PG only), 254, 255, 256. No Java tests yet. Not covered: DDL replay
on a multi-node subscriber.

**Limitations:** a replayed table rewrite (`ALTER COLUMN TYPE`) applies the table's rows twice. A
YB publisher streams the rows its rewrite copied as INSERTs in the DDL's transaction, ahead of the
queue row, and the subscriber's replay of the rewrite copies them again (TAP 256, TODO; P2).

---

## Publisher changes

These are publisher fixes the subscriber depends on. They belong to CDC and are reviewed apart
from the subscriber layers.

| | Change | Needed by | Status |
|---|---|---|---|
| P1 | VWAL safe time over the CDC protocol (`GetConsistentChangesResponsePB.safe_time`, `poll_round_complete`), sent as the keepalive *position* on `HYBRID_TIME` slots | layer 3 (idle publisher), layer 4 (READY on an idle publisher) | On the integration branch the safe time is in the keepalive's timestamp field; moving it to the position is part of the rebuild **[target]** |
| P2 | Skip the rows a table rewrite copies (#31636) | layer 8 | Later |
| P3 | Filter by origin, so `origin = none` works | two-way replication (TAP 030) | TODO |

**P1's contract** (invariants 3.5, 3.6): a keepalive position E on a slot means that no commit
with `end_lsn <= E` is still to come on that slot.
- `poll_round_complete` becomes true once the VWAL has polled every tablet queue at least once,
  and stays true. Before that, a safe time could still move backward, so no keepalive is sent.
- The value is exclusive: the safe time minus 1.

**P3.** `yb_decode.c` sets each change's `origin_id` from the record but never calls
`FilterByOrigin`, the only way into pgoutput's origin filter. A YB publisher therefore streams
changes that a subscription applied, and two-way replication loops: TAP 030 dies at its first
catch-up, with one side's worker restarting on a duplicate key.

---

## Correctness summary

| Invariant | Layer | Mechanism | Java tests | TAP tests | Coverage |
|---|---|---|---|---|---|
| One apply worker per subscription; tablesync only on its node | 1 | `yb_acquire_subscription_lock`, `YbProbeSubscriptionOwnedElsewhere`, `yb_apply_worker_onexit`, `YbExitIfNoApplyWorker` | `TestPgSubscriptionLifecycleMultiNode` | — | Partial: no partition or lost lock |
| Workers see other nodes' catalog changes | 1 | re-read, sinval filter, `begin_replication_step` | `TestPgSubscriptionLifecycle*`, `…CatalogRefresh` | — | Partial: `…CatalogRefresh` doesn't start a cluster |
| A change leaves the row and indexes as upstream would | 2 | `YbApplyCanSkipLocalFetch`, YB branches of `ExecSimpleRelation*` | `TestPgSubscription`, `…SecondaryIndex`, `…SubscriberOnlyColumn` | 200, 010 | Good |
| Progress is atomic with the rows and monotonic | 3 | `yb_record_applied_xact` | `…ApplyProgress`, `…HybridTime` | 204, 250 | Good |
| Exactly-once across restart, slot change and takeover | 3 | progress row, START_REPLICATION from R, `yb_xact_already_applied` | `…ApplyProgress`, `…HybridTime`, `…FailoverExactlyOnce` | 204, 232, 235, 257, 258 | Good; two owners at once untested |
| Feedback never confirms past a local commit | 3 | `send_feedback`, `store_flush_position` | `…HybridTime` | 230, 232, 257 | Good |
| A keepalive never runs ahead of a record | P1 | `YBCGetVirtualWalSafeTime`, `poll_round_complete` | `TestPgReplicationSlot` | 240 | Good |
| Tablesync hand-off loses and duplicates nothing | 4 | S + 1 start, upstream SYNCDONE / READY on shared positions | `…Lifecycle.testTableSyncWithCopyData`, `…HybridTime` (idle READY) | 205, 206, 257 | Partial: 207 fails; no restart in SYNCWAIT or CATCHUP |
| A failed copy is removed before retry | 4 | `YbRemovePartialCopy` | `testTableSyncRetriesAfterCopyFailure` | 220, 221 | Good |
| A batch is contiguous and atomic with one progress row | 6 | `yb_close_batch` | — | 231–239, 255 | Partial: no cross-table order check |
| Pull mode confirms only local commits and keeps exactly-once | 7 | peek / get up to flush, BEGIN skip | — | 240, 259 | Partial |
| A replayed DDL commits with its rows and is ordered against sync | 8 | `YbExecuteReplicatedDdl`, `YbSyncTablesBeforeDdl`, `YbEndCatchupBeforeDdl` | — | 250, 251, 253, 254, 256 | Partial: rewrite applied twice; no multi-node test |

Nothing tests:
- the progress row's deletion on REFRESH;
- an apply restart while a table is in SYNCWAIT or CATCHUP;
- pull mode against streaming as a differential test;
- DDL replay on a multi-node subscriber;
- two owners applying at once (invariant 3.4).

## Configuration

Enable with `yb_enable_pg_subscription` on the subscriber, set as the gflag
`ysql_yb_enable_pg_subscription`, not only through `ysql_pg_conf_csv`: the master reads the gflag
to create the progress table.

Subscriber GUCs, all `PGC_SIGHUP` unless noted:

| Setting | Default | Layer | Purpose |
|---|---|---|---|
| `yb_enable_pg_subscription` (gflag `ysql_yb_enable_pg_subscription`) | off | 1 | Enables the subscriber; the gflag also makes the master create the progress table |
| `yb_subscription_reread_interval_ms` | 10000 | 1 | Idle re-read of the subscription |
| `yb_subscription_takeover_probe_interval_ms` | 60000 | 1 | How often a launcher re-probes a subscription another node owns |
| `yb_subscription_use_yboutput` (USERSET; set it in config, not per session) | off | 2 | Create slots with `yboutput`; needed for replica identity CHANGE |
| `yb_subscription_apply_buffer_writes` | on | 6 | Buffer a transaction's writes |
| `yb_subscription_apply_batch_max_txns` | 100 | 6 | Batch limit; 1 = commit per remote transaction |
| `yb_subscription_apply_batch_max_bytes` | 4MB | 6 | Batch limit |
| `yb_subscription_apply_batch_max_delay_ms` | 100 | 6 | Batch limit |
| `yb_subscription_apply_batch_max_commit_spread_ms` | 120000 | 6 | Bounds how far a row's commit time may skew from its own transaction's |
| `yb_subscription_apply_batch_recheck_missing` | on | 6 | Recheck rows a batched lookup didn't find |
| `yb_subscription_apply_batch_deferred_checks` | batch | 6 | `transaction` runs deferred checks at each remote commit |
| `yb_subscription_apply_prefetch_max_rows` | 65536 | 6 | Batched lookups; 0 turns them off |
| `yb_subscription_pull_mode` | off | 7 | Read at worker start |
| `yb_subscription_pull_interval_ms` | 1000 | 7 | Idle poll interval |
| `yb_subscription_pull_max_changes` | 10000 | 7 | Changes per poll; 0 = no limit |
| `yb_subscription_replicate_ddl` (SUSET) | off | 8 | Replay `ddl_queue` inserts as DDL |
| `yb_test_subscription_skip_feedback` (SUSET, test only) | off | 3 | Send no feedback, so a restart is resent everything |

Publisher settings:

| Setting | Layer | Purpose |
|---|---|---|
| `ysql_yb_allow_replication_slot_lsn_types` | 3 | Lets the subscriber create `HYBRID_TIME` slots, which layer 3 requires |
| `ysql_yb_publish_ddl_queue` | 8 | Lets `ddl_queue` into the stream; must match on masters and tservers |
| `yb_xcluster_ddl_replication.capture_for_logical_replication` (per database) | 8 | Capture DDL for a subscriber rather than an xCluster target |
| `yb_enable_replication_slot_query_api` | 7 | Required by pull mode |

The publisher's LSN-type GUC and gflag can disagree **[inferred]**: with the gflag off,
`CREATE_REPLICATION_SLOT` was seen to fail ("invalid lsn_type 0") rather than fall back. Untested
from the subscriber.

## Testing

- **Java** (`java/yb-pgsql`, `TestPgSubscription*`). Runs on a MiniCluster, with the publisher a
  different database on the same cluster. `TestPgSubscriptionLifecycleMultiNode` and
  `TestPgSubscriptionFailoverExactlyOnce` use several nodes. These are each layer's regress tests.
- **TAP** (`src/postgres/src/test/yb_subscription`): layer 5; see the directory's README for flags
  and the skip list.
- **C++** (`src/yb/integration-tests/cdcsdk_consumption_consistent_changes-test.cc`): P1's safe
  time monotonicity and the `poll_round_complete` signal.
- **Benchmark** (`src/postgres/src/test/yb_subscription/bench`): the drain benchmark behind the
  batching numbers.

Failing tests not listed under a layer:
- TAP 020 expects a publisher error message that exists only in the test.
- Java `TestPgSubscriptionCatalogRefresh` and `…IndexBuild` never start a cluster: they turn off
  `ysql_yb_ddl_transaction_block_enabled`, and a dependent flag check aborts the master.
- Java `TestPgSubscriptionLifecycleMultiNode.testApplyWorkerFailsOverAfterNodeKill` passes its
  failover check, then the cluster restart hits a tserver shutdown crash.
