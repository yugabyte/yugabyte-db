# DDL replication for logical replication subscribers

Status: proof of concept. Phases 1 to 3 are implemented and tested (see [Phases](#phases)).
Sections marked **Later** are not part of the proof of concept.

## Problem

A YugabyteDB subscriber (`CREATE SUBSCRIPTION`, apply and tablesync workers writing to DocDB)
replicates rows only. A schema change on the publisher has to be repeated by hand on the
subscriber, and until it is, the apply worker stops at the first row that no longer fits
("missing replicated column"), which can be long after the DDL and gives no hint of the cause.

xCluster automatic mode already replicates DDL between universes. The proof of concept uses its
capture unchanged and replaces everything after capture, because the two systems order and apply
changes differently.

## Decisions in brief

| Question | Decision |
|---|---|
| Publisher | YugabyteDB first. The subscriber sees only a row in a table, so a PostgreSQL publisher needs a capture script later and no subscriber change. |
| Capture | The existing `yb_xcluster_ddl_replication` extension in its source role, switched on by a database setting that also records what the subscriber cannot replay instead of rejecting it. No new extension. |
| Carrier | The extension's `ddl_queue` table, published like any other table. No pgoutput or virtual WAL change; a flag lifts the table's exclusion from CDC streams. |
| Ordering | The row is written in the DDL's own transaction, so it arrives at the DDL's commit position in the single apply stream. |
| Executor | The leader apply worker, inside the apply transaction. |
| Exactly once | The DDL commits atomically with the apply progress row; `replicated_ddls` is the second guard and the manual override. |
| Enabling | GUCs only. No new SQL syntax and no catalog change. |
| Scope | Whole database under a `FOR ALL TABLES` publication: what xCluster's capture queues. |
| Index builds | Non-concurrent, inside the apply transaction. Online builds are **Later**. |
| Rewrites | Replayed like any other DDL. That the publisher does not stream the rows a rewrite copies is assumed; it is a separate project. |
| Failure | An apply error at the DDL's position (retry, or `disable_on_error`). The operator fixes the subscriber, or runs the DDL by hand and marks that one entry applied. |

## What carries over from xCluster, and what does not

Carried over: the whole source side of `src/postgres/yb-extensions/yb_xcluster_ddl_replication/`.
The ProcessUtility hook saves the exact text of one statement, event triggers decide what to
record, and `ddl_command_end` inserts one row into `ddl_queue` in the DDL's transaction. Also the
idea that a queue row with no matching row in `replicated_ddls` is still to be run.

Not carried over is the target side, `xcluster_ddl_queue_handler.cc`, because logical replication
does not share its assumptions:

| xCluster assumes | Logical replication | Consequence here |
|---|---|---|
| The target's DocDB tables are the source's: same OIDs, relfilenodes, colocation ids, enum label OIDs. | Relations are matched by schema-qualified name; the subscriber's storage is its own. | The OID maps in the payload are ignored. `yb_xcluster_set_next_oid_assignments` is not called. |
| Data arrives as bytes, so a DDL's effect on data (a rewrite, a default, a `USING` expression) is never evaluated twice. | The subscriber executes the DDL and computes those values itself. | Only immutable expressions give the same data on both sides. See [Rewrites and expressions](#rewrites-and-expressions). |
| Each tablet is polled independently and DML can be applied before the DDL it follows. The handler waits for the namespace safe time and holds it at each DDL. | One apply worker applies transactions in commit order. | The queue row's position in the stream is the ordering. No safe-time batch, no separate handler. Tablesync workers are the one exception. |
| The target is read-only for DDL. | The subscriber is writable and may differ: extra columns, other indexes. | A replayed DDL can fail legitimately. It must fail loudly and be resumable. |
| The whole database is replicated. | A publication can cover some tables, columns or rows. | The proof of concept requires `FOR ALL TABLES`. Partial publications are **Later**. |
| Same roles, tablespaces and version on both sides. | Not guaranteed. | Missing roles and tablespaces fail the replay. `default_tablespace` from the payload is not applied. |
| Index backfill on the target reads at the source DDL's commit time, or is skipped because the source replicates the backfill writes. | The subscriber's index is built from the subscriber's own table. | No backfill time is passed. See [Index builds](#index-builds). |

## Design

### Capture on the publisher

`CREATE EXTENSION yb_xcluster_ddl_replication` in the publisher database, then switch on its
capture for logical replication there:

```sql
ALTER DATABASE db SET yb_xcluster_ddl_replication.capture_for_logical_replication = on;
ALTER TABLE yb_xcluster_ddl_replication.ddl_queue REPLICA IDENTITY DEFAULT;
```

with `ysql_yb_publish_ddl_queue=true` on the masters and tservers (see
[Carrier and ordering](#carrier-and-ordering)).

The library is already in `shared_preload_libraries`. From then on every supported DDL inserts
`(ddl_end_time, query_id, yb_data)` into `ddl_queue`, and into the publisher's own
`replicated_ddls`. The replica identity is set because the cluster default can be `CHANGE`, which
pgoutput rejects, and that failure looks like a hang (see the harness README).

What the subscriber uses from `yb_data`, as xCluster writes it today:

| Field | Use |
|---|---|
| `version` | Stop on a value other than 1. |
| `query` | The text of exactly one statement. |
| `command_tag` | Logs only. The subscriber classifies from its own parse of `query`. |
| `user`, `schema` | Role and `search_path` head for the replay. |
| `variables` | Applied, except `default_tablespace`. |
| `new_rel_map` | `rel_name`, `rel_namespace`, `is_index` of created relations: table membership and index names. OIDs and colocation ids are ignored. |
| `manual_replication` | Entry is not executed. |
| `unsupported` | Written only by the logical replication capture. The subscriber stops on the entry. |

The capture is xCluster's source role (`FetchReplicationRole()` makes the database a source) with
three differences, because a logical subscriber stops loudly where an xCluster target cannot:

- **A statement the subscriber cannot replay runs anyway.** Where xCluster's capture raises an
  error (a command tag outside its lists, a `DROP` of an unsupported object class, temporary and
  permanent objects in one statement, an extension script that runs more than pass-through
  statements), the statement goes ahead and its entry carries `unsupported` with the reason. The
  subscriber stops there; see [Failure and recovery](#failure-and-recovery).
- **Non-immutable expressions are caught.** At `ddl_command_start`, before the statement runs, an
  `ALTER TABLE` is checked for an added column whose default is not immutable (including the type's
  default, `serial` and identity columns) and for an `ALTER COLUMN TYPE ... USING` expression that
  is not immutable. Each side would fill existing rows with its own values, so the entry is
  `unsupported`. The check is conservative: a stable function such as `now()` counts. It runs
  before the statement because a `USING` expression only resolves against the old column types.
  Implicit casts and materialized-view queries are not checked.
- **Publication commands are queued.** See [Publications](#publications).

A database that is also an xCluster automatic-mode source or target ignores the setting: xCluster's
stricter rules win and its queue serves both. ANALYZE is not captured for logical replication.
`TEST_replication_role_override = 'SOURCE'` still gives xCluster's capture as it is.

**Later:** the publications each created table belongs to, with partial publications.

Roles, tablespaces and databases are global objects; event triggers do not fire for them, so they
are never captured and must be managed on both sides.

### Carrier and ordering

The extension must exist on the subscriber before it exists on the publisher, because a published
table that is missing locally stops the apply worker.

`ddl_queue` is not published by default. The master leaves both extension tables out of every
CDC stream (`IsInternalTableToBeExcludedFromCDCSDKStream`, ca8ad82a753/D53455), and the walsender
drops them from a slot's table list and from `FOR ALL TABLES`
(`yb_is_internal_table_to_be_excluded_from_cdc`, 0f5b541e852/#38227), because connectors have no
use for them. `ysql_yb_publish_ddl_queue` (off by default) lets `ddl_queue` through in both
places; `replicated_ddls` stays excluded. It must be set on masters and tservers alike: a slot
that asks for a table the master left out fails to stream.

Nothing else changes on the publisher's replication path. The queue row is an ordinary insert in
the DDL's DocDB transaction, so:

- It has the DDL's commit time. The virtual WAL orders by commit time, so every transaction
  committed before the DDL is delivered before it and was decoded with the old schema, and every
  later one after it with the new schema.
- For a transaction that mixes DDL and DML, slots created with
  `ysql_yb_enable_replication_slot_transactional_ddl` order records inside the transaction by
  `record_time` and `write_id` and decode each row with the catalog as of that point. The queue
  row is written at `ddl_command_end`, so it falls after the rows written before the DDL and
  before the rows written after it.
- pgoutput sends a new Relation message before the next change to an altered table, as it already
  does.

### Execution on the subscriber

Enabled by a GUC, `yb_subscription_replicate_ddl` (off by default, superuser only), set for the
database or in the configuration file so that the workers and the session that creates the
subscription agree. Like the rest of the subscriber, it assumes transactional DDL
(`ysql_yb_ddl_transaction_block_enabled`, the release default).

The leader apply worker recognizes `yb_xcluster_ddl_replication.ddl_queue` by the remote
relation's name. On an insert into it, after inserting the row into the local `ddl_queue`:

1. Unless the entry is an `ANALYZE`, make sure no table is in the middle of its synchronization
   ([DDL and tablesync](#ddl-and-tablesync)). This can end the worker instead of returning.
2. If the key is in the local `replicated_ddls`, do nothing more.
3. Stop on an unknown `version`. Record an entry that is `manual_replication`, or an `ANALYZE`
   (queued for xCluster's auto analyze), without running it.
4. Parse `query`. It must be exactly one utility statement whose node type is on the supported
   list. The check uses the parse tree, not `command_tag`, because the row is input from another
   system.
5. Adjust the parse tree where replay must differ (below).
6. Set `search_path`, the captured variables and the role for this statement only; execute it
   with `ProcessUtility` as a non-top-level statement; reset.
7. Insert the key into `replicated_ddls`.
8. Add created tables to the subscription (below).

Updates and deletes on the queue are applied to the local table and nothing is executed. Tablesync
workers never execute a queue row.

All of this is inside the apply transaction; `apply_handle_truncate` already joins a DDL to it the
same way. The worker runs with `session_replication_role = replica`, so the extension's event
triggers do not fire for a replayed DDL.

Parse-tree adjustments:

- `CREATE INDEX`: see [Index builds](#index-builds). The index name is set from `new_rel_map`, so
  a derived name cannot differ on a subscriber that has other indexes, and a later `DROP INDEX`
  by name still matches.
- `CREATE TABLE AS` and `SELECT INTO` run `WITH NO DATA`: the rows arrive in the stream.
- `REFRESH MATERIALIZED VIEW CONCURRENTLY` and `DROP INDEX CONCURRENTLY` run non-concurrently.

### Exactly once

- Normal case: the DDL, the `replicated_ddls` row, the local queue row, any DML of the same
  publisher transaction and the `pg_yb_subscription_progress` row commit in one DocDB transaction.
  If a later row of the transaction fails, the DDL rolls back with it and runs again on the
  retry. A restarted worker resumes from the progress row, after that transaction.
- If the progress table is absent (the worker only warns then), step 1 still prevents a second
  execution.
- A DDL run by hand is skipped once, through `replicated_ddls`.

### Privileges

The apply worker runs as the subscription owner, who on this code base (PostgreSQL 15) is a
superuser. Replaying DDL lets the publisher run statements with those rights on the subscriber,
where today it can only write rows into subscribed tables. Hence off by default, and only single
statements of supported types run.

The statement runs under `SET ROLE` to the captured role, as xCluster does, so ownership matches
the publisher. If that role does not exist the statement fails. Falling back to the subscription
owner would leave the object owned by a superuser and break later `GRANT` and `ALTER ... OWNER`
replays that name the role.

### Subscription membership

The queue itself is added to `pg_subscription_rel` as `READY` with no copy, whatever `copy_data`
says. Old rows describe DDL that predates the subscriber's schema, and a tablesync worker catching
up on the queue would execute DDL out of order or miss it.

Setup therefore needs the subscriber's schema as of the slot's starting point: create the slot,
dump the schema at its snapshot time (`ysql_dump --schema-only --read-time`), restore, then
`CREATE SUBSCRIPTION ... WITH (create_slot = false)`. Otherwise no DDL may run on the publisher
between the dump and the slot.

- **`CREATE TABLE`**: each table in `new_rel_map` that is not yet in `pg_subscription_rel` is
  added as `READY` at this transaction's position, with no tablesync. (The map also lists
  rewritten and truncated tables, which already are.) Under `FOR ALL TABLES` it is published from
  birth and its rows all follow in the stream. This is why the proof of concept requires
  `FOR ALL TABLES`: under a narrower publication the entry would be wrong for a table published
  later with rows already in it.
- **`DROP TABLE`**: dropping the relation already removes its `pg_subscription_rel` row
  (`heap_drop_with_catalog`), provided the table is `READY`. For a table that is not, see
  [DDL and tablesync](#ddl-and-tablesync).

Publisher prerequisite: a table created under `FOR ALL TABLES` must stream from its creation. The
implicit dynamic-table detection refreshes the table list at the `pg_class` insert; a test has to
prove that rows written later in the same transaction are not lost.

### Publications

The logical replication capture queues `CREATE`, `ALTER` and `DROP PUBLICATION`. The subscriber
does not run them: a publication on the subscriber does nothing for this subscription. Instead,
for an `ALTER PUBLICATION ... ADD`, `DROP` or `SET TABLE` on a publication it subscribes to, it
changes `pg_subscription_rel` as `REFRESH PUBLICATION` would, at that position:

- A table added is subscribed as `INIT` and copied, under the rule in
  [DDL and tablesync](#ddl-and-tablesync).
- A table dropped leaves the subscription; one still synchronizing has its worker, slot and origin
  removed. The queue never leaves.
- `SET TABLE` does both against the subscription's current tables.

The tables are taken from the statement, not from the publisher, whose list is already the one
after later statements. That has limits, each of which stops the subscriber as `unsupported` would:

- With more than one subscribed publication, a table dropped from one may still be published by
  another, so only additions are followed.
- `TABLES IN SCHEMA`, row filters, column lists and tables that are not plain tables (partitioned
  tables, whose leaves depend on `publish_via_partition_root`) are not followed.

A YugabyteDB publisher reads a slot's tables when it starts streaming, so after a transaction that
added tables the apply worker commits the batch that transaction is in, exits, and the launcher
restarts it (TAP 255). Exiting with the batch open would roll the transaction back with it and
replay the batch until the transaction ended one. A PostgreSQL publisher's pgoutput
picks the change up at its position.

`CREATE TABLE` membership still assumes `FOR ALL TABLES`: under a narrower publication a new
table is subscribed although it is not published, and gets no rows until it is.

### DDL and tablesync

A syncing table is the one place where the stream is not single. Without DDL replication:

1. The tablesync worker creates its own slot. The slot's snapshot is a position `S` (a hybrid time
   on a YugabyteDB publisher), taken at the publisher's present, so ahead of the apply worker.
2. It copies the table as of `S`.
3. Meanwhile the apply worker keeps going and skips every change to that table.
4. When the copy is done the tablesync worker waits. The apply worker, between transactions, gives
   it its own position `A`. The tablesync worker streams the table's changes in `(S, A]` from its
   slot (catch-up), then marks the table `SYNCDONE`.
5. From then on the apply worker applies the table's changes itself.

A replayed DDL at position `D` can be on either side of `S`, and running it when the apply worker
reaches it is wrong on both:

```
        S                D
--------|----------------|------------>  publisher commit order
  copy  | catch-up, old  | new shape
        | shape          |
```

- `S < D`: the copied rows and the changes in `(S, D)` have the old shape and arrive after the
  DDL. After `DROP COLUMN` or `RENAME COLUMN` they no longer fit; after `TRUNCATE` the old rows
  come back; a new constraint meets row states the publisher had fixed before `D`.
- `D <= S`: the copied rows already have the new shape and arrive before the DDL has run. After
  `ADD COLUMN` the copy fails for lack of the column; where it does not fail (two renames that
  swap columns, a `TRUNCATE`) the DDL then changes data that already reflected it.

The rule is that a copy and a DDL never overlap, which takes three parts:

1. **A copy starts only once the apply worker has passed its snapshot.** The tablesync worker
   creates its slot, publishes `S` in its `LogicalRepWorker` shared-memory entry and waits. The
   apply worker lets it go, between transactions, when its own position has reached `S`. Every
   DDL up to `S` has run by then, so the table has the shape of the rows about to be copied.
2. **A DDL waits until every table that has started its copy is `READY`.** Such a table is behind
   `D`, and everything it still has to receive has the shape the table has now.
3. **Catch-up never crosses a DDL.** A tablesync worker that meets a queue row in a transaction
   the apply worker has not passed discards that transaction and marks the table `SYNCDONE` just
   before it. The catch-up target cannot express this: the worker checks it after applying a
   transaction, so it would apply the rows a DDL transaction carries for its table.

No statement is inspected and no table is singled out: any DDL waits for every copy in flight.
That is what keeps the rule free of cases for `TRUNCATE`, `DROP TABLE`, partitions, inheritance
and `CASCADE`. `ANALYZE` entries change no schema and are exempt from 2 and 3.

How it runs:

- The apply worker keeps, in its own memory, the tables whose copy it let start and that are not
  `READY` yet. The catalog cannot answer this inside the apply transaction, and a table can only
  get there through the apply worker. The list is seeded at start from `pg_subscription_rel`
  (`FINISHEDCOPY` and `SYNCDONE` rows) and pruned between transactions.
- At a DDL, a tablesync worker still waiting with `S` before this transaction is stopped: its
  copy would load old-shape rows after the DDL. It restarts with a later snapshot.
- If the list is not empty, the apply worker aborts the transaction, disconnects from the
  publisher and, outside any transaction, runs the existing hand-over
  (`process_syncing_tables_for_apply`) with the position just before this transaction until the
  list is empty. Then it exits; the launcher restarts it, the publisher resends the transaction
  and the DDL runs. It starts no new copy while it waits.
- "Just before this transaction" is the commit hybrid time minus one on a YugabyteDB publisher
  and the commit LSN on a PostgreSQL one, the two comparisons `should_apply_changes_for_rel`
  already makes.
- A replayed `DROP TABLE` of a table that has not started its copy removes the table's
  synchronization state itself: it stops the waiting tablesync worker and drops its slot and
  origin, which dropping a relation otherwise refuses to leave behind. The table no longer exists
  on the publisher, so its copy could never run.

Costs and limits:

- A DDL on any table pauses the whole subscription until the copies in flight are done, however
  long they take. The main slot is not read meanwhile; a YugabyteDB publisher expires a slot left
  unread for `cdc_intent_retention_ms` (8 hours by default).
- Each DDL that meets a copy in flight costs one apply worker restart, and an apply worker exit
  stops its tablesync workers, so copies still waiting to start take a new snapshot afterwards.
- A copy starts later by however far the apply worker is behind.
- A DDL on a table commits on the publisher only after every copy of that table has finished
  reading it, since the copy's transaction there holds a lock on it. A DDL that lands mid-copy is
  therefore on another table.
- `yb_subscription_replicate_ddl` has to be the same for all workers of a subscription; set it
  for the database.
- A transaction streamed in progress (`streaming = on`, a PostgreSQL publisher only) is spooled
  and applied at its commit, so its DDL is handled at that position like any other, by the apply
  worker and by catch-up. `streaming = parallel` is not covered.

Alternatives rejected:

- **Decide per table, from `S` and `D`.** Run the DDL at once when the copy already contains it,
  wait only for the tables the statement names otherwise. It needs the statement's tables from
  the parse tree, misses those reached through partitioning, inheritance or `CASCADE`, needs its
  own cases for `TRUNCATE` and `DROP TABLE`, and for `D <= S` relies on a mismatched copy failing
  and being retried.
- **Copy every table at the main slot's snapshot.** Every DDL in the stream is then after every
  copy and part 1 is not needed. But one stream cannot both apply and skip a change to a table
  that is not copied yet, so apply could not start until all copies are done, the publisher would
  retain history and WAL for the whole initial sync, and a table added later has no such snapshot.
- **Create the tablesync slot as of the apply worker's position** instead of the present. This
  also removes part 1 and keeps apply running. It needs a publisher change (a slot at a given
  hybrid time), so it is **Later**.
- **Drop the catch-up phase**: the tablesync worker only copies at `S`, and the apply worker,
  on meeting a change to the table past `S` before the copy has finished, waits for the copy.
  There is no second stream then, but the wait moves into the DML path of every subscription,
  and one write to a table being copied stalls all others for the length of the copy. Decision:
  keep catch-up.

### Index builds

**What the issue is.** A YugabyteDB online (concurrent) index build is not one transaction.
`DefineIndex` commits several times: create the index not ready, commit; wait for other backends;
mark it ready, commit; backfill at a read time chosen by the master; mark it valid, commit. That
cannot happen inside the apply transaction, which may hold DML of the same publisher transaction
and commits the progress row at its end. `PreventInTransactionBlock` rejects it for the same
reason.

**What xCluster does.** Its handler is a separate PostgreSQL connection, so a lone `CREATE INDEX`
is replayed outside any transaction and builds online. The source's index tablets are replicated
too, so the handler passes the source commit time as `xcluster_backfill_hybrid_time` and the
target either backfills reading at exactly that time or skips the backfill because the source
replicates its backfill writes (`TryGetXClusterInfoForIndexBackfill`). The safe time is held until
the build ends. An index left invalid on the source never reaches the queue, so the handler adds
`IF EXISTS` to later statements on it (`yb_xcluster_handle_phantom_indexes`), and the source
refuses a derived index name held by an invalid index because the target would derive a different
one. None of the backfill-time machinery applies here: the subscriber builds its own index from
its own table, at its own time.

**Proof of concept: non-concurrent, in the apply transaction.** A non-top-level `CREATE INDEX`
already falls back to a non-concurrent build (`utility.c`), and an explicit `CONCURRENTLY` is
cleared. The build is atomic with the transaction and needs no restart handling. Its costs:

- `ybcinbuild` writes the index entries as ordinary transactional writes, so the whole build is
  one DocDB transaction. Fine for small tables, not for large ones.
- It takes `ShareLock` on the table and blocks local writers for the build.
- The apply stream waits for the build. This is true of every option that builds in order.

**Later: online builds.** Two designs.

*A. In order, at a transaction boundary.* The publisher cannot run an online build inside a
transaction block either, and the queue row is written by the statement's last transaction, so
the publisher transaction that carries it contains nothing else. When the apply worker meets such
a row first in a transaction, it ends the empty apply transaction, runs the build as the top-level
multi-transaction statement it is, then starts a transaction for the `replicated_ddls`, queue and
progress rows.

- The build and the marker are no longer atomic. Recovery is by name, which is why the name is
  pinned from `new_rel_map`: before replaying, look the index up. Valid: record the entry and
  skip. Invalid: drop it and build again. Absent: build.
- The apply stream still waits for the build. A build longer than `wal_sender_timeout` loses the
  publisher connection; the worker reconnects after the marker commits, so this is noise, not
  loss.
- An entry that turns out not to be alone in its transaction falls back to the non-concurrent
  build.

*B. Out of order, in a separate worker.* The apply worker records the build as pending and keeps
applying; a background worker runs `CREATE INDEX CONCURRENTLY`. Replication no longer waits for
index builds, which matters for large tables.

- A non-unique index does not affect apply correctness, so building it late is safe.
- A later DDL on the same table (drop or rename of the index, a constraint using it, a column
  drop) must wait for the pending build or cancel it.
- A unique index is valid on the publisher from `D`, and every later publisher transaction
  respects it, so an online build on the subscriber sees no violation from replicated rows. A
  violation can only come from subscriber-only rows, and then the failure is reported after the
  stream has moved on, not at `D`.
- Pending builds need durable state and their own status reporting.

Recommendation: A first, since it keeps "DDL fails at its own position" and adds little state; B
only if apply lag during index builds proves to be a problem.

### Rewrites and expressions

A rewriting statement (`ALTER COLUMN TYPE`, adding or dropping a primary key) is replayed like any
other: the subscriber rewrites its own copy, which keeps subscriber-only rows and columns. This
assumes the publisher does not stream the rows a rewrite copies, as PostgreSQL does not. Today a
YugabyteDB publisher streams them as inserts, and the rewritten table loses its replica identity;
both are recorded as ignored repro tests (`TestPgSubscriptionPublisherRewrite`,
`TestPgSubscriptionPublisherRewriteReplicaIdentity`) and are fixed by a separate project. Until
it lands, rewrites are not part of this feature's tests.

Expressions: a default on an added column, or a `USING` clause, is evaluated on each side. An
immutable expression gives the same result. `DEFAULT now()` or `DEFAULT random()` does not, and no
row is streamed to correct it. The logical replication capture marks such statements
`unsupported` and the subscriber stops on them (see [Capture on the publisher](#capture-on-the-publisher));
xCluster's capture does not detect them, so under the test override they replay and existing rows
differ.

`TRUNCATE`: a YugabyteDB publisher sends no Truncate message (#29674). The queue carries it and it
is replayed as a statement. If the publisher later sends the native message, capture must stop
recording `TRUNCATE` in the same release, or the table is truncated twice.

### Scope

The subscriber accepts xCluster's `kSupportedCommandTags` (`xcluster_ddl_queue_handler.cc`), with
these differences.

| Statement | Handling |
|---|---|
| `ALTER TABLE` without a rewrite: `ADD/DROP/RENAME COLUMN`, defaults, `NOT NULL`, constraints, `RENAME` | Replayed. |
| `CREATE INDEX`, `DROP INDEX`, `ALTER INDEX` | Replayed, non-concurrently. |
| `CREATE TABLE`, `DROP TABLE` | Replayed; membership as above. |
| `CREATE TABLE AS`, `SELECT INTO` | Replayed without data. |
| `TRUNCATE` | Replayed. |
| Schemas, types, domains, sequences, functions, views, policies, triggers, `GRANT`/`REVOKE`, extensions, the rest of the pass-through list | Replayed as text. Sequence values are not replicated, as today. |
| Materialized views | Replayed; the query runs on the subscriber, whose data at that position matches the publisher's. |
| Table rewrites | Replayed, under the assumption above. |
| `ANALYZE` | Ignored. xCluster forwards it to auto analyze; the subscriber has its own. |
| Publication commands | Queued; the subscriber follows its publications' tables (see [Publications](#publications)). |
| Subscription commands, temporary objects | Not queued by the capture. |
| Roles, tablespaces, databases | Not captured; manage on both sides. See the multi-database note. |
| Anything else | Run on the publisher and queued as `unsupported`; the subscriber stops on it. |

Column lists and row filters are outside the proof of concept along with partial publications.
Partition DDL is replayed, but membership of new partitions is only defined for publications that
do not publish through the root.

### Failure and recovery

A replay that fails, a statement the subscriber does not accept, an entry the publisher marked
`unsupported` and an unknown `version` are all apply errors at the position of the DDL. The transaction aborts, nothing of it is applied, and the
worker retries, or the subscription is disabled with `disable_on_error`, which is the equivalent
of xCluster's pause after repeated failures. The error context names the command tag, the entry
key, the publisher position and the statement.

To resume:

1. Fix the cause on the subscriber (create the role or type, drop the conflicting object). The
   next retry succeeds.
2. Or run an equivalent statement by hand and insert the entry's key into `replicated_ddls`. The
   worker then skips that entry only and applies the rest of its transaction.

`ALTER SUBSCRIPTION ... SKIP` also gets past it but drops the DML of the same transaction.

## PostgreSQL publisher (Later)

Upstream has no DDL replication, so a PostgreSQL publisher needs a capture of its own: a table of
the same name and shape and event triggers that write the same payload. The subscriber needs
nothing new. Differences to design for then:

- PL/pgSQL event triggers see only the whole query string; a string with several statements
  cannot be sliced without C code.
- `TRUNCATE` arrives as the native message and is not captured.
- Positions are LSNs; the tablesync rule and the progress table already handle both.
- Statements YugabyteDB does not accept fail at replay and stop the subscriber, as intended.

## Alternatives rejected

- **A row trigger on `ddl_queue` that copies each row into an ordinary published table**, to
  avoid lifting the CDC exclusion. No publisher code, but every publisher database carries the
  trigger and the copy, and the subscriber recognizes a table that is not the one xCluster uses.
- **Logical decoding message** (`pg_logical_emit_message`, handled in `apply_handle_message`).
  Right on the wire, and nothing to publish. But a YugabyteDB publisher has no messages:
  `LogLogicalMessage` writes WAL that does not exist here, and the virtual WAL, pggate and
  `yb_decode.c` have no message record. Adding them needs a persisted row in the transaction
  anyway, which is the queue table with more layers changed.
- **New protocol message** for DDL, as in the unmerged upstream patch set. Same publisher work,
  plus a protocol that diverges from PostgreSQL's.
- **Deriving DDL from Relation messages.** No capture, but a Relation message has no defaults,
  constraints or indexes and cannot tell a rename from a drop and an add.
- **Deparsing to a structured form** instead of statement text, as upstream attempted. It allows
  schema mapping and per-object filtering, and is far larger than everything else here.
- **A new extension.** Cleaner separation from xCluster, but it means sharing or copying the hook
  and classification code, a new library in `shared_preload_libraries` and a new regress suite,
  for a payload the subscriber can already read.
- **A separate executor** on its own connection, as xCluster's handler. Ordering against DML would
  have to be rebuilt with waits; in the apply worker it is free and the DDL shares the
  transaction.
- **A subscription option** for enabling. Needs grammar and a `pg_subscription` column with a
  catalog migration; a GUC is enough to prove the design.
- **Supporting a subscriber without transactional DDL.** The DDL would commit on its own and the
  DML around it could not be atomic with it.

## What the proof of concept showed

Checked by `250_yb_ddl_replication.pl` between two YugabyteDB clusters, unless noted:

- The extension captures with no code change once the role override is set, and its queue insert
  is part of the DDL's transaction: a rolled-back DDL leaves no row (checked by hand).
- A queue row written in the middle of a transaction is delivered between the rows written before
  and after the DDL, and those rows are decoded with the schema of their side of it.
- A table created under `FOR ALL TABLES` streams its rows, including those of the creating
  transaction.
- The apply worker can run a utility statement inside its transaction through `ProcessUtility`
  as a non-top-level statement; the DDL then joins the transaction as it does for a statement
  inside `BEGIN`.

Found on the way, not fixed here:

- A table created and dropped before the walsender has reached the `CREATE` stops the slot for
  good: the walsender adds the table to its stream when it decodes the `pg_class` insert
  (`UpdatePublicationTableList`), the table no longer exists, and every reconnect then fails
  with "could not acquire replication slot". It is independent of DDL replay, but a subscriber
  that lags behind a create-and-drop will hit it.

## Test plan

TAP tests in `src/postgres/src/test/yb_subscription/t` with a `FOR ALL TABLES` publication. The
subscriber only sees queue rows, so the same file runs against a PostgreSQL publisher by writing
each row by hand in the DDL's transaction; that covers the subscriber without depending on
capture. Cases:

- Add and drop a column with DML before and after, in separate transactions and in one.
- Create and drop an index; a unique index followed by a row that would violate it.
- Create a table and insert in the same transaction; drop a table.
- `TRUNCATE`.
- Types, schemas and functions that a later `CREATE TABLE` depends on.
- Restart: stop the apply worker after executing and before commit; the DDL runs once.
- Failure: the subscriber already has the column. The error names the statement; inserting the key
  into `replicated_ddls` resumes; DML in the same transaction is applied.
- A missing role stops the subscriber.
- Subscriber-only columns and indexes survive replayed DDL.
- Tablesync (`251_yb_ddl_replication_tablesync.pl`): a column added and a table dropped before
  the copies' snapshots, with the subscription disabled meanwhile; a CREATE TABLE, in a
  transaction that also writes the copied table, while that copy is held by a trigger. The
  apply worker waits, and the catch-up stops before the transaction.
- Streaming (`253_yb_ddl_replication_stream.pl`, PostgreSQL publisher): a DDL in the middle of a
  streamed transaction, applied by the apply worker and, with a copy held open, waited for and
  stopped before by catch-up.
- Capture for logical replication (`254_yb_ddl_replication_capture_mode.pl`, YugabyteDB publisher):
  an immutable default replays; a `now()` default and a `CREATE CONVERSION` run on the publisher,
  stop the subscriber with their reason and resume by hand; a table added to and dropped from a
  subscribed `FOR TABLE` publication.
- GUC off: the queue row is applied as data and nothing is executed.

xCluster's capture is covered by the extension's regress suite, which the logical replication
setting leaves as it was; the setting itself is covered by 254 only. Rewrite tests wait for the
publisher project.

## Phases

1. Done. Subscriber GUC, queue recognition, execution in the apply transaction, `replicated_ddls`,
   failure and manual resume; non-rewrite DDL, non-concurrent indexes, `CREATE`/`DROP TABLE`
   membership, `TRUNCATE`. On the publisher, only the `ysql_yb_publish_ddl_queue` flag.
2. Done. DDL against tables that are still synchronizing: the wait before the copy, the wait at
   a DDL, and catch-up that stops before a DDL.
3. Done. Capture for logical replication in the extension: unsupported statements recorded,
   non-immutable expressions caught, publication commands queued and followed by the subscriber.
4. **Later:** the publications each created table belongs to, with partial publications; online
   index builds; PostgreSQL capture.
