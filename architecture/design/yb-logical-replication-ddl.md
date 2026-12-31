# DDL replication for logical replication subscribers

Status: phases 1 to 3 are implemented (see [Phases](#phases)). What is marked **Later** is not.

## Problem

A YugabyteDB subscriber (`CREATE SUBSCRIPTION`, apply and tablesync workers writing to DocDB)
replicates rows only. A schema change on the publisher has to be repeated by hand on the
subscriber, and until it is, the apply worker stops at the first row that no longer fits
("missing replicated column"), which can be long after the DDL and gives no hint of the cause.

xCluster automatic mode already replicates DDL between universes. This feature uses its capture and
replaces everything after it, because the two systems order and apply changes differently.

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
| Index builds | Non-concurrent, inside the apply transaction. Online, before that transaction, with `yb_subscription_online_index_builds`. |
| Rewrites | The subscriber stops at a DDL that rewrites a table with rows, because the publisher sends the copied rows again. A rewrite of an empty table is replayed. |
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
| The whole database is replicated. | A publication can cover some tables, columns or rows. | `CREATE TABLE` needs `FOR ALL TABLES`. Partial publications are **Later**. |
| Same roles, tablespaces and version on both sides. | Not guaranteed. | Missing roles and tablespaces fail the replay. `default_tablespace` from the payload is not applied. |
| Index backfill on the target reads at the source DDL's commit time, or is skipped because the source replicates the backfill writes. | The subscriber's index is built from the subscriber's own table. | No backfill time is passed. See [Index builds](#index-builds). |

## Design

### Capture on the publisher

`CREATE EXTENSION yb_xcluster_ddl_replication` in the publisher database, then switch on its
capture for logical replication there:

```sql
ALTER DATABASE db SET yb_xcluster_ddl_replication.capture_for_logical_replication = on;
```

with `ysql_yb_publish_ddl_queue=true` on the masters and tservers (see
[Carrier and ordering](#carrier-and-ordering)).

The library is already in `shared_preload_libraries`. From then on every supported DDL inserts
`(ddl_end_time, query_id, yb_data)` into `ddl_queue`, and into the publisher's own
`replicated_ddls`.

What the subscriber uses from `yb_data`, as xCluster writes it today:

| Field | Use |
|---|---|
| `version` | Stop on a value other than 1. |
| `query` | The text of exactly one statement. |
| `command_tag` | Logs only. The subscriber classifies from its own parse of `query`. |
| `user`, `schema` | Role and `search_path` head for the replay. |
| `variables` | Applied, except `default_tablespace`. |
| `new_rel_map` | `rel_name`, `rel_namespace`, `is_index` of created relations: table membership and index names. OIDs and colocation ids are ignored. |
| `manual_replication` | Entry is not executed, and the subscriber logs that. The logical replication capture lets only a superuser run DDL with `enable_manual_ddl_replication` on. |
| `unsupported` | Written only by the logical replication capture. The subscriber stops on the entry. |

The capture is xCluster's source role (`FetchReplicationRole()` makes the database a source) with
these differences, because a logical subscriber stops loudly where an xCluster target cannot:

- **A statement the subscriber cannot replay runs anyway.** Where xCluster's capture raises an
  error (a command tag outside its lists, a `DROP` of an unsupported object class, temporary and
  permanent objects in one statement, an extension script that creates tables), the statement goes
  ahead and its entry carries `unsupported` with the reason. The
  subscriber stops there; see [Failure and recovery](#failure-and-recovery).
- **Non-immutable expressions are caught.** At `ddl_command_start`, before the statement runs, an
  `ALTER TABLE` is checked for an added column whose default is not immutable (including the type's
  default, `serial` and identity columns) and for an `ALTER COLUMN TYPE ... USING` expression that
  is not immutable. Each side would fill existing rows with its own values, so the entry is
  `unsupported`. The check is conservative: a stable function such as `now()` counts. It runs
  before the statement because a `USING` expression only resolves against the old column types.
  Implicit casts and materialized-view queries are not checked.
- **Publication commands are queued.** See [Publications](#publications).
- **A rewrite of a table with rows is caught** in the `table_rewrite` event trigger, which fires
  before the rows are copied. The entry is queued there and not at the end of the DDL, so that the
  subscriber reaches it before the copied rows. See
  [Rewrites and expressions](#rewrites-and-expressions).
- **`CREATE TABLE AS` and `SELECT INTO` are queued at `ddl_command_start`**, because they write the
  rows before `ddl_command_end`. The subscriber has to have the table by then.
- **`DROP OWNED` and `REASSIGN OWNED` are `unsupported`.** They act on whatever the role owns, which
  can differ on the subscriber: replayed, `DROP OWNED` could drop objects that the publisher kept.
  `DROP OWNED` stops the subscriber even if `REASSIGN OWNED` was never used. `REASSIGN OWNED` fires
  no event trigger, so the extension's `ProcessUtility` hook queues it.
- **More settings are captured**: `array_nulls`, `transform_null_equals` and `xmloption`
  (`yb_logical_ddl_replication_gucs.def`), which change what the text of a DDL means.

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
that asks for a table the master left out fails to stream. The flag needs a restart, so a rolling
one has to go in this order: to turn it on, all masters and then the tservers; to turn it off, all
tservers and then the masters. In the other order, slots of `FOR ALL TABLES` publications in
databases with the extension do not stream until every process agrees.

Nothing else changes on the publisher's replication path. The queue row is an ordinary insert in
the DDL's DocDB transaction, so:

- It has the DDL's commit time. The virtual WAL orders by commit time, so every transaction
  committed before the DDL is delivered before it and was decoded with the old schema, and every
  later one after it with the new schema.
- For a transaction that mixes DDL and DML, slots created with
  `ysql_yb_enable_replication_slot_transactional_ddl` order records inside the transaction by
  `record_time` and `write_id` and decode each row with the catalog as of that point. The queue
  row is written at `ddl_command_end`, so it falls after the rows written before the DDL and
  before the rows written after it. A statement that writes rows itself is queued before them.
- The walsender drops its catalog caches at each queue row. It also does so at the DDL record of a
  table, but a DDL that touches no table has none: after `ALTER TYPE ... RENAME VALUE`, rows would
  still be sent with the old label. A slot that does not stream the queue has that problem.
- pgoutput sends a new Relation message before the next change to an altered table, as it already
  does.

### Execution on the subscriber

Enabled by a GUC, `yb_subscription_replicate_ddl` (off by default, superuser only), set for the
database or in the configuration file so that the workers and the session that creates the
subscription agree. A replayed DDL joins the apply transaction, which is possible because
subscriptions already require transactional DDL.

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

Updates and deletes on the queue are applied to the local table and nothing is executed. A delete
also removes the key from the local `replicated_ddls` ([Cleanup](#cleanup)). Tablesync workers never
execute a queue row.

All of this is inside the apply transaction; `apply_handle_truncate` already joins a DDL to it the
same way. The worker runs with `session_replication_role = replica`, so the extension's event
triggers do not fire for a replayed DDL.

Parse-tree adjustments:

- `CREATE INDEX`: see [Index builds](#index-builds). The index name is set from `new_rel_map`, so
  a derived name cannot differ on a subscriber that has other indexes, and a later `DROP INDEX`
  by name still matches.
- `CREATE TABLE AS` and `SELECT INTO` run `WITH NO DATA`: the rows arrive in the stream.
- `REFRESH MATERIALIZED VIEW CONCURRENTLY` and `DROP INDEX CONCURRENTLY` run non-concurrently.

### Cleanup

The master's periodic cleanup of xCluster's queue tables also covers databases with a queue that may
be published (`ysql_yb_publish_ddl_queue`), under the same flags: every
`xcluster_cleanup_tables_frequency_secs` it deletes entries older than
`xcluster_ddl_tables_retention_secs` from `ddl_queue`, with their keys in `replicated_ddls`. A slot
that is behind loses nothing, because it reads the entry from the WAL.

The subscriber does not go by age. The publisher's deletes reach it in the stream, after the entries
themselves, and remove both rows there. A key put in by hand to skip a DDL that has not arrived
stays, however old the DDL is. If the publication does not publish deletes, the subscriber's tables
are not cleaned up.

### Exactly once

- The DDL, the `replicated_ddls` row, the local queue row, any DML of the same publisher
  transaction and the origin's row in `yb_system.pg_yb_replication_origin_progress` commit in one
  DocDB transaction. If a later row of the transaction fails, the DDL rolls back with it and runs
  again on the retry. A restarted worker resumes from the progress row, after that transaction.
- A DDL run by hand is skipped once, through `replicated_ddls`.

### DDL and apply batching

[Apply batching](yb-logical-replication-apply-batching.md) groups publisher transactions into one
local transaction, buffers their writes and reads ahead for the keys they touch. A DDL ends all
three:

- **A DDL that starts its publisher transaction**, the usual case, first commits the open batch.
  Its own transaction then runs unbuffered in a local transaction of its own.
- **A DDL after other changes of its transaction** is treated like a `TRUNCATE`: the worker
  flushes what is buffered, runs the DDL, applies the rest of the transaction unbuffered and ends
  the batch at its commit. The transaction may already share a batch with earlier ones.
- **A lookup window ends before a queue row**, so no row read before a DDL is used for a change
  after it.

A DDL that fails inside a batch is handled as any other failure there: the batch is applied again
in smaller ones until the DDL's transaction is alone, and only that failure is reported.

### Privileges

The apply worker runs as the subscription owner. Replaying DDL lets the publisher run statements
with that role's rights on the subscriber, where without it the publisher can only write rows into
subscribed tables. Hence off by default, and only single statements of supported types run.

The statement runs as the captured role, so ownership matches the publisher. The owner gets no
rights it does not have: the replay fails if it may not `SET ROLE` to that role or change a captured
setting. It also fails if the role does not exist.
Falling back to the subscription owner would leave the object with another owner than on the
publisher and break later `GRANT` and `ALTER ... OWNER` replays that name the role.

The switch is `SwitchToUntrustedUser()`, as when rows are applied with a table owner's rights, but
whatever `run_as_owner` says. Unless the captured role may itself `SET ROLE` to the subscription
owner, the statement runs in a security-restricted operation. Functions it calls, for example in a
`CHECK` constraint, then cannot change the role, create temporary tables or queue deferred triggers,
and settings they change are undone. A DDL that depends on one of these, such as an extension whose
script creates a temporary table, stops the subscriber. The final step of an online index build sets
only the `role` setting, since it commits several times and a security context must not outlive a
transaction; `DefineIndex()` restricts itself before it evaluates an expression.

The subscriber logs each DDL it replays, skips or fails on. For statements with foreign-data options,
which can contain a password, it logs only the kind of statement. The queue and `replicated_ddls`
hold the full text, and only their owner can read them.

### Subscription membership

The queue itself is added to `pg_subscription_rel` as `READY` with no copy, whatever `copy_data`
says. Old rows describe DDL that predates the subscriber's schema, and a tablesync worker catching
up on the queue would execute DDL out of order or miss it.

Setup therefore needs the subscriber's schema as of the slot's starting point: create the slot,
dump the schema at its snapshot time (`ysql_dump --schema-only --read-time`), restore, then
`CREATE SUBSCRIPTION ... WITH (create_slot = false)`. Otherwise no DDL may run on the publisher
between the dump and the slot.

- **`CREATE TABLE`**: a table in `new_rel_map` that is not yet in `pg_subscription_rel` is added as
  `READY` at this transaction's position, with no tablesync, if the publisher sends its rows from
  its creation on. That is so under `FOR ALL TABLES`. (The map also lists truncated tables, which
  already are in the catalog.) Under a narrower publication the table is created but not subscribed;
  a later `ALTER PUBLICATION ... ADD TABLE` subscribes it and copies the rows it has by then. The
  worker asks the publisher which of the two applies, and remembers a `FOR ALL TABLES` answer until
  it replays a publication command. A partitioned table is added like its partitions, because under
  `publish_via_partition_root` the rows arrive as rows of the topmost one.
- **`CREATE TABLE ... PARTITION OF` and `ATTACH PARTITION`** on a table that is published by name: a
  YugabyteDB publisher lists the new partition but does not send its rows
  ([#40512](https://github.com/yugabyte/yugabyte-db/issues/40512)), so the subscriber stops. The way
  past it is to run the statement by hand, mark the entry applied, and add the partition to the
  publication by name. The worker asks about the parents, not about the partition, which may have
  been detached since.
- **`CREATE TABLE` in a schema published with `TABLES IN SCHEMA`**: as under `FOR ALL TABLES`. Only a
  PostgreSQL publisher can have such a publication, and it sends the table's rows from its creation.
- **`DROP TABLE`**: dropping the relation already removes its `pg_subscription_rel` row
  (`heap_drop_with_catalog`), provided the table is `READY`. For a table that is not, see
  [DDL and tablesync](#ddl-and-tablesync).

This relies on a table created under `FOR ALL TABLES` streaming from its creation: the walsender
refreshes its table list at the `pg_class` insert, before the rows the same transaction writes.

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

The stream follows by itself: the walsender refreshes the slot's table list when it reaches the
`pg_publication_rel` change, as pgoutput does on a PostgreSQL publisher, so the apply worker keeps
its connection.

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

- A worker whose stream has to pass a position before a table can go on asks the publisher for its
  position every 200 ms: the apply worker while a copy waits or a `SYNCDONE` table is not yet
  `READY`, a tablesync worker while it catches up. An idle publisher would otherwise report none
  until a keepalive is due, half a `wal_sender_timeout` later. The apply worker does not answer its
  own stream while it waits for a catch-up, so two such waits in a row would lose the connection.
- The apply worker keeps, in its own memory, the tables whose copy it let start and that are not
  `READY` yet. The catalog cannot answer this inside the apply transaction, and a table can only
  get there through the apply worker. The list is seeded at start from `pg_subscription_rel`
  (`FINISHEDCOPY` and `SYNCDONE` rows) and pruned between transactions.
- At a DDL, every tablesync worker that has not been let go is stopped, unless it has published an
  `S` past this transaction: its copy could load old-shape rows after the DDL, and one waiting for
  a lock on the table would block the DDL. It restarts with a later snapshot.
- If the list is not empty, the apply worker aborts the transaction, disconnects from the
  publisher and, outside any transaction, runs the existing hand-over
  (`ProcessSyncingTablesForApply`) with the position just before this transaction until the
  list is empty. Then it exits; the launcher restarts it, the publisher resends the transaction
  and the DDL runs. It starts no new copy while it waits.
- "Just before this transaction" is the transaction's commit position (`remote_final_lsn`), for
  either publisher. A copy's origin starts one past its snapshot, so a copy that does not contain
  this transaction has a position no greater than it, and `should_apply_changes_for_rel` applies
  the transaction to a table that is `SYNCDONE` there.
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
  worker and by catch-up. YugabyteDB does not accept `streaming = parallel`.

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

**By default: non-concurrent, in the apply transaction.** A non-top-level `CREATE INDEX`
already falls back to a non-concurrent build (`utility.c`), and an explicit `CONCURRENTLY` is
cleared. The build is atomic with the transaction and needs no restart handling. Its costs:

- `ybcinbuild` writes the index entries as ordinary transactional writes, so the whole build is
  one DocDB transaction. Fine for small tables, not for large ones.
- It takes `ShareLock` on the table and blocks local writers for the build.
- The apply stream waits for the build. This is true of every option that builds in order.

**With `yb_subscription_online_index_builds`: online, before the apply transaction.** The queue row
is written by the last transaction of the publisher's statement, so the transaction that carries it
usually contains nothing else. When the leader apply worker meets such a row first in a transaction:

1. It ends the empty apply transaction and disconnects from the publisher.
2. It builds the index as the top-level statement it is, under the name
   `yb_ddl_index_<subscription OID>_<ddl_end_time>_<query_id>`: the subscription and the key of the
   entry.
3. It restarts and gets the transaction again. The replay now finds the finished index, and only
   renames it, together with the queue, `replicated_ddls` and progress rows.

The name makes recovery possible without other state, because the build and the record of it are not
atomic. An index with the entry's name is the entry's: valid, it is renamed; invalid, it is dropped
and built again; absent, it is built. Looking for the final name instead could take an unrelated
index of the subscriber for a failed build and drop it. If the final name is already taken, the
build does not start and the entry fails as it does by default. The replay looks for the entry's
index whatever the setting says by then, and drops it if the operator has recorded the entry.

The worker disconnects because the publisher ends a connection that is silent for
`wal_sender_timeout`, and with `disable_on_error` that would disable the subscription.

The setting is off by default and belongs to the subscriber. Following the publisher's choice,
online for `CREATE INDEX CONCURRENTLY` only, would not work: in YugabyteDB a plain `CREATE INDEX` is
already online, so its use says nothing, and what the build costs (local writers, the size of the
transaction) is the subscriber's concern.

What to expect from it:

- The stream still waits for the build.
- As during any online build, a local write can fail with a schema version mismatch when the index
  changes state, and has to be retried after a short wait.
- These are built inside the apply transaction as before: an index that is not the first change of
  its publisher transaction, one on a partitioned table, and one in a transaction that is streamed
  in progress. If other changes follow the index in its transaction, it exists a little before them.
- A unique violation, which only rows of the subscriber can cause, names the index by its temporary
  name; the error's context shows the statement. The invalid index stays until the next attempt,
  and local writes maintain it.
- After `ALTER SUBSCRIPTION ... SKIP` of a failed build, or after disabling and dropping the
  subscription during one, the invalid `yb_ddl_index_...` index has to be dropped by hand. The next
  index of the same name is then replicated as usual.
- Two subscriptions that follow the same queue each build their own index. One replays the entry, and
  the other stops at the queue row, as at any DDL; its `yb_ddl_index_...` index is left to drop by
  hand.

**Later: out of order, in a separate worker.** The apply worker records the build as pending and
keeps applying; a background worker runs the build. Replication no longer waits for index builds,
which matters for large tables.

- A non-unique index does not affect apply correctness, so building it late is safe.
- A later DDL on the same table (drop or rename of the index, a constraint using it, a column
  drop) must wait for the pending build or cancel it.
- A unique index is valid on the publisher from `D`, and every later publisher transaction
  respects it, so an online build on the subscriber sees no violation from replicated rows. A
  violation can only come from subscriber-only rows, and then the failure is reported after the
  stream has moved on, not at `D`.
- Pending builds need durable state and their own status reporting.

This gives up "DDL fails at its own position", so it is worth doing only if apply lag during index
builds proves to be a problem.

### Rewrites and expressions

A YugabyteDB publisher sends the rows that a rewrite copies (`ALTER COLUMN TYPE`, adding or dropping
a primary key) as inserts, in the DDL's transaction. A subscriber that ran the DDL as well would
apply every row a second time: a duplicate key error, or silent duplicates in a table without a key.
So the capture queues a rewrite of a table that has rows as `unsupported`, ahead of those rows. If
the publisher stops sending them, that rule can go.

The copied rows are also the way to recover, since they are the whole table: run the DDL on the
subscriber by hand, `TRUNCATE` the table there, and mark the entry applied. The rows then arrive
again. This loses rows that only the subscriber had, and it does not work if the same transaction
changed the table before the DDL, whose rows then arrive twice. In that case skip the transaction
(`ALTER SUBSCRIPTION ... SKIP`), repeat its other changes by hand, and resync the table: truncate it
on the subscriber, then drop it from the publication and add it again.

Expressions: a default on an added column, or a `USING` clause, is evaluated on each side. An
immutable expression gives the same result. `DEFAULT now()` or `DEFAULT random()` does not, and no
row is streamed to correct it. The logical replication capture marks such statements
`unsupported` and the subscriber stops on them (see [Capture on the publisher](#capture-on-the-publisher));
xCluster's capture does not detect them, so under the test override they replay and existing rows
differ.

`TRUNCATE`: a YugabyteDB publisher sends no Truncate message yet, so the queue carries it and it is
replayed as a statement. **DDL replication depends on #29674, which adds the message, and lands
after it.** Then:

- The logical replication capture skips a `TRUNCATE` exactly when the publisher records it, by the
  same test when the statement runs: `YbIsTruncateLoggingEnabled()`, which needs the auto flag
  `ysql_yb_enable_replication_slot_truncate`, transactional DDL and a publication in the database.
  Each `TRUNCATE` is then sent once, also during an upgrade while the flag is still off.
- The message follows the publication's `publish` option. With `publish = 'insert, update, delete'`
  a `TRUNCATE` is no longer replicated, while the queue replays it whatever the option says.
- `TRUNCATE` of a colocated table stays blocked while a slot exists (#31908).

### Scope

The subscriber accepts xCluster's `kSupportedCommandTags` (`xcluster_ddl_queue_handler.cc`), with
these differences.

| Statement | Handling |
|---|---|
| `ALTER TABLE` without a rewrite: `ADD/DROP/RENAME COLUMN`, defaults, `NOT NULL`, constraints, `RENAME` | Replayed. |
| `CREATE INDEX`, `DROP INDEX`, `ALTER INDEX` | Replayed, by default non-concurrently (see [Index builds](#index-builds)). An index whose build failed on the publisher never reaches the subscriber, so dropping, renaming or altering an index that is not there does nothing. |
| `REINDEX` | The subscriber stops: what it repairs is specific to each side. |
| `DROP OWNED`, `REASSIGN OWNED` | The subscriber stops. |
| `ALTER FOREIGN TABLE`, `IMPORT FOREIGN SCHEMA` | Replayed. `IMPORT` runs again on the subscriber, against the foreign server as it is by then. |
| `CREATE TABLE`, `DROP TABLE` | Replayed; membership as above. |
| `CREATE TABLE AS`, `SELECT INTO` | Replayed without data. |
| `TRUNCATE` | Replayed until the publisher sends it itself (#29674). |
| Schemas, types, domains, sequences, functions, views, policies, triggers, `GRANT`/`REVOKE`, extensions, the rest of the pass-through list | Replayed as text. Sequence values are not replicated, as today. |
| Materialized views | Replayed; the query runs on the subscriber, whose data at that position matches the publisher's. |
| Table rewrites: most type changes, adding or dropping a primary key, adding a stored generated column | Replayed if the table is empty; otherwise the subscriber stops. The publisher itself refuses them on a colocated table that is in a logical replication stream (#31908), `TRUNCATE` included. |
| `ANALYZE` | Ignored. xCluster forwards it to auto analyze; the subscriber has its own. |
| Publication commands | Queued; the subscriber follows its publications' tables (see [Publications](#publications)). |
| Subscription commands, temporary objects | Not queued by the capture. |
| Roles, tablespaces, databases | Not captured; manage on both sides. See the multi-database note. |
| Anything else | Run on the publisher and queued as `unsupported`; the subscriber stops on it. |

Column lists and row filters are **Later**, along with partial publications.

### Failure and recovery

A replay that fails, a statement the subscriber does not accept, an entry the publisher marked
`unsupported` and an unknown `version` are all apply errors at the position of the DDL. The
transaction aborts, nothing of it is applied, and the worker retries, or the subscription is
disabled with `disable_on_error`, which is the equivalent of xCluster's pause after repeated
failures. The error context names the entry's key and the statement.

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
  catalog migration.
- **Supporting a subscriber without transactional DDL.** The DDL would commit on its own and the
  DML around it could not be atomic with it.

## Known limitations

Each unsupported statement in [Scope](#scope) stops the subscriber with its reason. Beyond those:

- **A table dropped before the walsender reaches its `CREATE`.** If the master has already deleted
  the table, its rows can no longer be read: the walsender skips them, with a WARNING in the tserver
  log that names the table. The subscriber gets no message. Without DDL replication, a subscriber
  that has the table keeps missing those rows. A plain table is retained for the slot, and its rows
  are sent.
- **Publications are read as they are now**, not as of the DDL. If a parent table was renamed,
  dropped or taken out of the publication before the subscriber got to `PARTITION OF` or `ATTACH
  PARTITION`, the partition looks unpublished and its rows are missing without an error. The same
  goes for a partition that was detached, attached again and only then added to the publication by
  name.
- **"Tablets of table ... are not pollable yet" counts as an apply error.** The publisher raises it
  for a new table that is not ready, and a retry succeeds, but it carries no SQLSTATE that
  identifies it, and `libpqwalreceiver` reports every stream error under its own code. With
  `disable_on_error` it therefore disables the subscription, which has to be enabled again.
- **DDL run on the subscriber can deadlock with a replayed `ALTER TABLE`** of the same table, for
  example `CREATE INDEX` or `DROP INDEX`. After about 30 seconds one of them is aborted. If it is
  the replay, that counts as an apply error: the worker retries, but with `disable_on_error` the
  subscription is disabled. Disable the subscription for local DDL on a table the publisher is
  altering.
- **The first table of a tablegroup or colocated database blocks the slot for good** if it is
  created after the slot. Only a tablet's own table can give it an entry in `cdc_state`, and a
  shared tablet's own table is an internal parent table that no stream takes. Every refresh then
  fails with "not pollable yet". This is a publisher bug that needs no DDL replication: it stops
  plain subscriptions and any other client of a publication's slot. To avoid it, create one
  published table in the tablegroup or database before the slot.
- **A colocated table's first rows can be lost.** The shared tablet is already being read when the
  table is created, and the CDC producer skips, without an error, rows of a table that is not yet in
  the tserver's cached copy of the stream's table list. This is a publisher bug that needs no DDL
  replication.
- **`ALTER PUBLICATION ... SET ALL TABLES`** on an empty publication is not captured: PostgreSQL
  collects no command for it. Run `ALTER SUBSCRIPTION ... REFRESH PUBLICATION`.
- **Rows that a `TRUNCATE` trigger inserts into the truncated table** are missing on the subscriber:
  the queue entry comes after them, so the replay removes them. The native message (#29674) is
  written before the triggers run, which fixes this.
- **A new table without a primary key needs `ysql_yb_default_replica_identity=FULL`** on the
  publisher before it is created, or its updates and deletes cannot be replicated. `ALTER TABLE ...
  REPLICA IDENTITY` is replayed, but an existing slot does not follow it: see
  [Replica identity](../../docs/content/stable/additional-features/change-data-capture/using-logical-replication/key-concepts.md#replica-identity).
- **A replica identity set with `ALTER TABLE` is lost at a `TRUNCATE` or a type change.** The slot
  goes back to the publisher's default (#35978). For a table with `REPLICA IDENTITY FULL` and no
  primary key, later updates and deletes then arrive without the old row and are lost, and the
  subscription goes on. The worker may first fail a few times with "published relation does not have
  REPLICA IDENTITY FULL", or not at all. The traces are the `update_missing` and `delete_missing`
  conflicts in the log and `confl_update_missing` and `confl_delete_missing` in
  `pg_stat_subscription_stats`. A primary key avoids it, and so does setting
  `ysql_yb_default_replica_identity` on the publisher to the identity the table needs.
- **Only one subscription per database can follow a publisher's queue.** A second one, such as
  another `FOR ALL TABLES` subscription to the same publisher, stops with a duplicate key in
  `ddl_queue`: at each DDL, whichever comes second stops. Nothing runs twice. Subscriptions to
  different publishers do not collide.
- **`CREATE`, `ALTER` and `DROP TABLEGROUP` are not replicated, and nothing reports it**: they fire
  no event triggers. Run them on both sides. A table in a tablegroup is replayed if the subscriber
  has a tablegroup of that name; otherwise the subscriber stops at the table.

## Tests

TAP files in `src/postgres/src/test/subscription/t`, run by the `TestPgSubscriptionTap*` classes
between two YugabyteDB clusters. The subscriber only sees queue rows, so against a PostgreSQL
publisher the same files write each row by hand in the DDL's transaction.

| File | Covers |
|---|---|
| `yb.orig.250_ddl_replication.pl` | Columns, indexes, tables and the objects they depend on, `TRUNCATE`, subscriber-only columns and indexes, failure and manual resume, a missing role, rollback with the transaction, restart, the setting off |
| `yb.orig.251_ddl_replication_tablesync.pl` | A column added and a table dropped before the copies' snapshots; a DDL while a copy is held open; a `DROP TABLE` while the table's tablesync worker waits for a lock on it |
| `yb.orig.253_ddl_replication_stream.pl` | A DDL inside a transaction streamed in progress (PostgreSQL publisher only) |
| `yb.orig.254_ddl_replication_capture_mode.pl` | Unsupported statements and non-immutable defaults, resume by hand, a subscribed publication's table list |
| `yb.orig.255_apply_batch_publication_follow.pl` | `ALTER PUBLICATION ... ADD TABLE` in the middle of a batched backlog |

Java classes, one cluster:

- `TestPgSubscriptionDdlReplication`: DDL around rows in one and several transactions, objects
  under another `search_path`, `TRUNCATE`, `disable_on_error` with both ways to resume, settings
  turned on late.
- `TestPgSubscriptionDdlReplicationBatch`: DDL in a backlog, batching around it, a failing one,
  and an index built after a local row was committed.
- `TestPgSubscriptionDdlReplicationTablesync`: a copy from an idle publisher, and the apply worker
  killed while a DDL waits for a copy.
- `TestPgSubscriptionDdlReplicationFailures`: retry after a fix, `SKIP`, malformed queue rows, a
  local transaction that holds the table, a lock timeout, a deadlock, local DDL at the same time, a
  refresh before the DDL is replayed, a worker killed between and during commits.
- `TestPgSubscriptionDdlReplicationRoles`: DDL of a role that is not a superuser, manual DDL, and
  foreign-data options in the log.
- `TestPgSubscriptionDdlOnlineIndex`: online index builds. Local writes during one, kinds of
  indexes, a worker killed during the build and before the entry is recorded, a unique violation, a
  name that a local index holds, two subscriptions that build at once, the index left by a skipped
  or dropped build, an index with other changes in its transaction, a build longer than
  `wal_sender_timeout`, the setting off.
- `TestPgSubscriptionDdlReplicationSetups`: `binary`, `run_as_owner` and `streaming`, a subscriber
  without the extension, a chain of three databases, two subscriptions in one database, DDL while
  tables are copied, also with the fast copy.
- `TestPgSubscriptionDdlReplicationCleanup`: old entries leave the tables on both sides.
- `TestPgSubscriptionDdlReplicationMultiNode`: three nodes; sessions on each see the new schema, and
  the worker's node, the publisher's node, the master leader and the walsender are killed between
  DDLs.
- `TestPgSubscriptionDdlCasesTables`, `...Objects`, `...Transactions`: lists of DDL cases, each run
  live, as a batched backlog and as an unbatched one. After each case the runner compares schema,
  indexes and rows of both databases, and changes every row once more. Set
  `YB_SUB_DDL_ONLINE_INDEXES=1` to run them with online index builds.
- `TestPgSubscriptionDdlCasesRandom`: random DDL and DML from concurrent sessions, with and without
  worker kills. Set `YB_SUB_DDL_SEED` to repeat a run.

The extension's regress suite covers xCluster's capture, which the logical replication setting
leaves as it was.

## Phases

1. Done. Subscriber GUC, queue recognition, execution in the apply transaction, `replicated_ddls`,
   failure and manual resume; non-rewrite DDL, non-concurrent indexes, `CREATE`/`DROP TABLE`
   membership, `TRUNCATE`. On the publisher, only the `ysql_yb_publish_ddl_queue` flag.
2. Done. DDL against tables that are still synchronizing: the wait before the copy, the wait at
   a DDL, and catch-up that stops before a DDL.
3. Done. Capture for logical replication in the extension: unsupported statements recorded,
   non-immutable expressions caught, publication commands queued and followed by the subscriber.
4. Once #29674 has landed: stop capturing a `TRUNCATE` that the publisher records, and test a
   `TRUNCATE` trigger that inserts into its table.
5. Done, off by default. Online index builds, in order.
6. **Later:** the publications each created table belongs to, with partial publications; index
   builds that the stream does not wait for; PostgreSQL capture.
