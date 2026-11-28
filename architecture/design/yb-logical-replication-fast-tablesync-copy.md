# Fast initial table copy for a logical replication subscription (YSQL subscriber)

Status: phase 1a implemented; phases 1b and 2 are design only. No throughput has been measured
yet; section 9 lists what was read from the code but not confirmed by a run.

## 1. Problem

`CREATE SUBSCRIPTION ... WITH (copy_data = true)` starts one tablesync worker per table. The worker
creates a slot on the publisher, copies the table as of the slot's snapshot with `COPY ... TO
STDOUT` piped into `CopyFrom()`, then catches up from the slot (`tablesync.c`,
`LogicalRepSyncTableStart` / `copy_table`).

Upstream runs the copy in the transaction that also moves the table to FINISHEDCOPY, so an
interrupted copy rolls back and a retry starts on a clean table. One distributed transaction
holding a whole table is not practical on YugabyteDB at the target size (YugabyteDB to YugabyteDB,
tables of hundreds of GB), and one stream per table is too slow for it. The copy also has a
deadline: the tablesync slot is created before the copy and not consumed until catch-up, so the
publisher retains WAL, intents and history for the whole copy (`cdc_intent_retention_ms`,
`cdc_wal_retention_time_secs`, 8 hours by default).

### What the code does today

The copy is already not one transaction. `copy_table()` passes no options, so `CopyFrom()` takes
`yb_default_copy_from_rows_per_transaction` (20000). The checks that fall back to a single
transaction are `IsTransactionBlock()`, `YbIsBatchedExecution()` and `HasNonRITrigger()`; a
background worker after `StartTransactionCommand()` is in `TBLOCK_STARTED`, which is not a
transaction block. So the copy calls `YBCommitTransactionIntermediate()` every 20000 rows, and:

- a copy interrupted after the first batch leaves rows behind. The state is still DATASYNC, the
  retry drops the slot and the origin and copies the whole table again: a duplicate key error on
  every attempt for a table with a primary key, silently duplicated rows for a table without one
  (the hidden `ybrowid` is generated on the subscriber);
- the origin created inside that transaction is committed by the first intermediate commit, which
  is why the retry path already drops a stale origin;
- a table with any user trigger does take the single-transaction path, even when the trigger
  does not fire under `session_replication_role = replica`, because `HasNonRITrigger()` does not
  look at `tgenabled`.

`t/220_yb_tablesync_copy_retry.pl` in `src/test/yb_subscription` reproduces it: with a copy made
to fail after its first batches, the tables with a primary key never sync and the one without ends
up with 9000 rows for the publisher's 5000.

So cleaning up a failed copy is a correctness fix first and a speed enabler second.

## 2. Goals and plan

- An interrupted copy never leaves a table that a retry cannot recover.
- The copy of one table can use more than one stream.
- No node-local state: a retry can run on any node.
- The user's own rows are never truncated.

| Phase | Scope |
|---|---|
| 1a | Clean copy into an empty table: 20000-row batches, truncate at the start of a retry. A non-empty table is refused. |
| 1b | Parallel copy of one table by key range, with the same batches and the same truncate. |
| 2 | Support for a table that already has rows. |

Non-goals: changing the publisher's `COPY TO`, pre-splitting the target table to match the
publisher, binary copy format (upstream added it in PG16; orthogonal), resuming a failed copy
instead of restarting it.

## 3. Phase 1a: clean copy into an empty table

### State machine

The only change to the states is what DATASYNC means: "the table was empty when its sync started,
so everything in it belongs to the copy". No new `srsubstate` value is needed.

1. txn: check that the table (every leaf, for a partitioned table) is empty, with a `LIMIT 1`
   scan. If it is not, raise an error and stay in INIT. Otherwise state -> DATASYNC. Commit.
2. publisher: `BEGIN ... REPEATABLE READ`, `CREATE_REPLICATION_SLOT ... USE_SNAPSHOT`.
3. txn: create the origin and advance it to the snapshot position; copy in 20000-row batches;
   publisher `COMMIT`; state -> FINISHEDCOPY. Commit.

A worker that starts and finds DATASYNC drops the publisher slot and the origin (existing code),
truncates the table if it has rows, and continues from step 2. A crash during or after the
truncate just repeats it. Checking for rows first means a retry that never wrote anything, such as
one that could not reach the publisher, does not cost a DDL.

**Refusing a non-empty table.** The error names the table and tells the user to truncate it or to
use `copy_data = false`. The worker is the authority, because rows can appear after the
subscription is created, but a background worker failing every `wal_retrieve_retry_interval` is a
poor way to report a mistake. So `CREATE SUBSCRIPTION` and `ALTER SUBSCRIPTION ... REFRESH
PUBLICATION` with `copy_data = true` make the same check and fail in the user's session.

Upstream TAP tests 004, 024, 026 and 029 copy into a table that holds rows, mostly to make a sync
fail on a duplicate key. Their copies in `src/test/yb_subscription/t` insert the row after the
subscription is created, or empty the table first, until phase 2.

**Local writes during the sync.** Rows a user inserts into the table between the emptiness check
and READY are truncated if the copy is retried. Upstream keeps them. This is a documented
restriction: the relation lock cannot be held across the copy's transactions.

### Write path

Unchanged: a distributed transaction per `yb_default_copy_from_rows_per_transaction` rows. Each
batch is atomic, so rows and their secondary index entries always agree; readers see a growing
prefix of the table until it is done.

A table with a user trigger keeps COPY's existing fallback to one transaction. That is correct
without a truncate (the copy rolls back, and the retry finds the table empty) and it is right for
a trigger that fires in replica role, whose effects on other tables a truncate could not undo. It
is needlessly slow for a trigger that does not fire; making the fallback look at `tgenabled` is a
later refinement.

### Cleaning up: when

At the start of the next attempt, and nowhere else. Not on failure: a crashed or killed worker
cannot clean up, the retry may be on another node, and the error path (aborted transaction, lost
connection, `proc_exit`) is a bad place to run a DDL. One path that always runs is easier to get
right than a best-effort one plus a fallback.

Consequence: between a failure and the retry, and for as long as the subscription stays disabled,
the table shows a partial copy. If the subscription is dropped, or the table is removed by
`ALTER SUBSCRIPTION ... REFRESH`, while in DATASYNC, the partial rows stay; the command should
warn and name the table (open decision 2). A later subscription then refuses that table until the
user truncates it.

### Cleaning up: how

TRUNCATE by rewrite, not DELETE and not the in-place truncate.

- `TRUNCATE` with `yb_enable_alter_table_rewrite` (the default) gives the table and each secondary
  index a new DocDB table and drops the old ones at commit. The cost does not depend on the row
  count: a create and a drop per table and index on the master, and a non-breaking catalog
  version bump. It runs only on the failure path.
- DELETE of every row is a second full write pass plus tombstones that slow every later scan
  until compaction.
- The in-place truncate (`YbUnsafeTruncate`) keeps the DocDB table but is not transactional, is
  rejected in a transaction block when transactional DDL is on, and is the legacy path.

It is a DDL, treated like the replicated TRUNCATE in `apply_handle_truncate`: it joins the
transaction when DDL transaction blocks are enabled and runs as a separate DDL transaction
otherwise, with `YB_DDL_MODE_VERSION_INCREMENT`. Effects:

- `AccessExclusiveLock` on the table and its indexes. It waits for local readers, and for the
  apply worker's current remote transaction if that transaction touched the relation map entry
  (the apply worker opens the relation with `RowExclusiveLock` before deciding to skip it);
- every backend of the database refreshes its catalog cache. The apply worker and the other
  tablesync workers do so at their next step (the refresh added for subscriber-local DDL);
- a local statement in flight against the old DocDB table fails and is retried by the usual
  schema-mismatch handling.

The cleanup needs its own entry point rather than `ExecuteTruncateGuts()` as it stands:

- No foreign key check and no cascade. `ExecuteTruncateGuts()` rejects truncating a table that
  another table references (always in assert builds, with RESTRICT otherwise). Foreign keys are
  not enforced for a replica-role load, the referencing table may already hold rows from its own
  sync, and those rows must stay.
- No truncate triggers and no sequence restart.
- Keep the tablet splits. `TRUNCATE` creates the new DocDB table with
  `yb_copy_split_options = false`, which would throw away the splits the first attempt built up.
  The cleanup copies the current split points.

A table that is itself published from this cluster is not cleaned up: the retry fails with an
error that tells the user to truncate it. The rewrite would put a new DocDB table under the
publication's slots, and what their subscribers then receive has not been established (open
decision 4). Such a table still syncs normally when its copy does not fail.

## 4. Phase 1b: parallel copy by key range

Batches make the copy restartable; they do not make one stream fast. The stream is serial in the
tablesync backend (parse, form the tuple, build index entries) and in the publisher's scan, while
pggate already sends the per-tablet write batches concurrently.

The target publisher is YugabyteDB, where the slot's snapshot is a hybrid time S. Any connection
can read at S, so the ranges do not have to share the leader's session.

- The leader tablesync worker creates the slot, gets S, and splits the table into K ranges:
  slices of `yb_hash_code()` for a hash-sharded key, tablet split points for a range-sharded one.
- K copy helpers each open a publisher connection, read at S, and run `COPY (SELECT ... WHERE
  <range i>) TO STDOUT` into their own `CopyFrom()` with the same 20000-row batches.
- The leader sets FINISHEDCOPY when every helper has finished, and does the catch-up alone, from
  the one slot, as today.
- Any helper failing fails the leader. The state is still DATASYNC, so the next attempt truncates
  and starts over. Cleanup needs nothing beyond phase 1a.
- Helpers hold no state of their own and exit with their leader, which exits with its apply
  worker (section 7).

Across tables, `max_sync_workers_per_subscription` (default 2) already runs several tablesync
workers; it and the helper count share the worker pool.

Not settled (open decision 3): whether helpers are background workers with a limit of their own;
how a helper pins its read to S (an exported snapshot, which `CREATE_REPLICATION_SLOT ...
EXPORT_SNAPSHOT` supports behind `yb_enable_pg_export_snapshot`, or the hybrid time directly); the
choice of K. A PostgreSQL publisher needs the exported snapshot held open by the leader and a
different way to cut ranges; it keeps the single stream until then.

**Measure before building.** A script can run this shape with no product change: create the slot,
run K pipes of `COPY (SELECT ... WHERE yb_hash_code(...) BETWEEN lo AND hi) TO STDOUT` at the
snapshot into `COPY FROM`, then `CREATE SUBSCRIPTION ... WITH (copy_data = false, create_slot =
false)`. It shows how throughput scales with K and where one stream is bound.

## 5. Phase 2: a table that already has rows

Upstream copies into a non-empty table and keeps its rows. Phase 2 restores that without ever
truncating them:

- A table that is not empty at the check in step 1 is copied in one transaction
  (`ROWS_PER_TRANSACTION 0`), as upstream does. A failure rolls back and leaves exactly the
  user's rows.
- It stays in INIT until that transaction commits FINISHEDCOPY. DATASYNC keeps its phase 1
  meaning, so the retry rule "DATASYNC and rows present means truncate" never sees the user's
  rows, and no new state value is needed. Nothing outside tablesync distinguishes INIT from
  DATASYNC: the other readers of `srsubstate` only test for READY and SYNCDONE.
- A retry from INIT drops a leftover slot and origin first, as the DATASYNC retry does today.
- A node still running phase 1 that meets such a table refuses it. It never truncates it, so a
  mixed-version cluster is safe without a flag.

What it costs: one distributed transaction for the whole table, with no key-range parallelism (the
ranges cannot share a transaction). It is slow, and a large table may not complete at all. A
duplicate key against an existing row fails every attempt, as upstream. For a large non-empty
table the practical answer may be an explicit option by which the user consents to the truncate
and gets the phase 1 path (open decision 5).

## 6. Snapshot and slot alignment

Unchanged, and independent of how many streams write the rows:

- The publisher transaction is REPEATABLE READ and `CREATE_REPLICATION_SLOT ... USE_SNAPSHOT`
  ties it to the slot. On a YugabyteDB publisher the snapshot is a hybrid time S, returned as the
  snapshot name; the origin starts at S; the slot streams transactions that commit after S, and a
  commit at exactly S belongs to the copy (the comparison is strict).
- The copy is correct if, when the state becomes FINISHEDCOPY, the table holds exactly the
  publisher's rows as of S. The copy starts on an empty table and writes each source row once.
  With K ranges, every range reads at the same S and the ranges partition the key space. The
  hybrid times at which the subscriber stores the rows do not matter.
- FINISHEDCOPY is committed with the last batch, or after every helper has committed its last
  batch. A crash before that leaves DATASYNC: truncate and copy again.
- A failed attempt never reuses its slot or snapshot. The retry drops the slot, truncates, and
  takes a new slot with a new S'. Nothing from the old attempt survives to be repeated, and
  nothing between S and S' is lost because the new copy reads at S'.
- The apply worker does not touch the table before SYNCDONE (`should_apply_changes_for_rel`), so
  it cannot interleave with the copy or the truncate.

## 7. Multi-node

A tablesync worker exits when its apply worker does (`YbExitIfNoApplyWorker`, and the apply
worker's exit callback), and the launcher on whichever node next owns the subscription starts a
new one. Everything the retry needs is in `pg_subscription_rel`, the slot name is derived from the
subscription and relation oids, and the origin is recreated.

Exclusion between two tablesync workers for one table is the ownership layer's job. The rewrite
adds defence in depth: a write from a worker that should no longer be running targets the dropped
DocDB table and fails. It is not a guarantee, since a stale worker that has not written yet is not
fenced.

## 8. Schema features

| Feature | Behaviour | Notes |
|---|---|---|
| Secondary indexes | supported | Maintained per row, in the row's batch. The truncate rewrites them. A unique index that exists only on the subscriber and is violated fails every attempt after a partial copy and a truncate: upstream's retry loop at a higher price. `disable_on_error` stops it. |
| Triggers | one transaction | COPY's existing fallback; see section 3. |
| Foreign keys | supported | Not enforced in replica role, during the copy or the apply. Cleanup truncates the one table, no check, no cascade. |
| Partitioned target | supported | One `pg_subscription_rel` row for the root. The emptiness check and the truncate cover every leaf. A root with a leaf that has its own `pg_subscription_rel` row is refused, since truncating the root would take the leaf's synced rows. |
| Colocated | supported | One tablet bounds the throughput; phase 1b helps little. |
| No primary key | supported | The case that silently duplicates today. |
| Row filter, column list, generated columns | supported | They change the publisher's query only. |
| Published from this cluster | supported; a failed copy is not cleaned up | Section 3. Only publications are detected, not a CDC stream or xCluster on the table. |

## 9. Read from the code, not yet confirmed by a run

Each is a test or a check at the start of implementation:

1. What `YBCommitTransactionIntermediate()` does to DDL state merged into the transaction by the
   origin creation when transactional DDL is on.
2. That the truncated table is created with the current split points when tablets have split
   since creation. `YbRelationSetNewRelfileNode()` says so; no test splits a tablet.
3. Whether a slot left unconsumed for longer than `cdc_intent_retention_ms` expires, and whether
   the publisher keeps history at S readable for a copy that long. If the slot expires, the copy
   has a hard deadline.
4. Other connections can read at the slot's snapshot (phase 1b).
5. A retry on another node. The state it needs is all in the catalog, but the TAP harness has a
   one-node subscriber, so nothing exercises it yet.

## 10. Measuring the gain

Baseline before any change, then each step, on the same data:

- Tables: (a) narrow rows, hash primary key, no secondary index; (b) the same with two secondary
  indexes; (c) range primary key starting as one tablet; (d) colocated; (e) many small tables, to
  expose the fixed cost per table (slot creation, worker start, catch-up hand-off).
- Metrics: time from `CREATE SUBSCRIPTION` to every table READY, split into slot creation, copy
  and catch-up from log timestamps; rows/s and MB/s during the copy
  (`pg_stat_progress_copy`); CPU of the tablesync backend, the tservers and the publisher's
  walsender.
- Reference points: a plain `COPY FROM` of the same data into the same table is the ceiling for
  one stream; K parallel pipes (section 4) are the ceiling for phase 1b.
- Failure path: kill the worker at 50% and time the truncate and the path to READY, against the
  number of indexes and tablets.

The shared 8-core development machine gives relative numbers at 1 to 10 million rows. Absolute
numbers at the target scale need a multi-node RF3 cluster (open decision 6).

## 11. Alternatives rejected or deferred

| Alternative | Why not |
|---|---|
| One transaction for every copy | Upstream-identical, but unusable at the target size and cannot be parallelised. Kept only for phase 2. |
| A new `srsubstate` value marking a non-atomic copy | Needed only if empty and non-empty tables share DATASYNC. Refusing non-empty tables in phase 1 and keeping them in INIT in phase 2 avoids it, and with it an upgrade hazard: an older node that does not know the value. |
| Truncate on failure | A crashed worker cannot; the retry may be elsewhere; DDL in an error path. |
| DELETE instead of TRUNCATE | A second full write pass and tombstones. |
| In-place (unsafe) truncate | Not transactional, legacy, no fencing of stale writers. |
| Always truncate before the copy | Destroys rows upstream preserves. |
| Load into a shadow DocDB table and swap it in | Nothing visible until done and no cleanup of the live table, but a DDL and a catalog version bump on every table sync instead of only on failure, and its own orphan cleanup. |
| Idempotent retry with upserts and no truncate | Rows deleted on the publisher between the two snapshots would survive. Does nothing for a table without a primary key. |
| Resume from the last copied key | Needs the same snapshot again, so the old slot and its history kept across the failure, and an ordered copy. Could come later; restart is enough first. |
| Drop secondary indexes for the copy and backfill after | DDL on the user's indexes, readers lose them, unique violations surface late. |
| Non-transactional writes (deferred) | Skips intents, so it is faster per stream, but a row and its index entries are no longer atomic and nothing detects a conflict with a local writer. Revisit if the numbers after phase 1b still fall short. |
| Blind writes, skipping the primary key existence read (deferred) | Silent data loss unless the subscriber's key is provably unique in the source. Only if measured. |

## 12. Open decisions

1. Whether phase 1 needs a feature flag. It changes two behaviours of an unreleased feature: a
   non-empty table is refused, and a DATASYNC retry truncates.
2. A partial copy left behind when the subscription is dropped or disabled, or the table leaves
   it: warn and name the table (proposed), or truncate.
3. Phase 1b: helpers as background workers and their limit, how a helper reads at S, the choice
   of K, and whether the script measurement runs first (proposed).
4. Tables that are also published from the subscriber: today a failed copy of one is left for
   the user to truncate. Whether the rewrite is safe under a publication's slots, and how to
   detect a CDC stream or xCluster on the table, are both unchecked.
5. Phase 2: the one-transaction copy alone (proposed), or also an option by which the user
   consents to truncating a non-empty table.
6. Where the target-scale measurement runs, and the threshold that counts as fast enough.
