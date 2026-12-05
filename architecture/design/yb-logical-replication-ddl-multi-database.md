# DDL replication for logical replication subscribers: several databases and global objects

Status: design for a later phase. Nothing here is implemented, and nothing here changes phases 1
and 2 of [yb-logical-replication-ddl.md](yb-logical-replication-ddl.md), which this note assumes.

It answers three questions: how DDL replication behaves with subscribers in several databases,
which worker runs each database's DDL and in what order, and what happens to objects that belong
to the cluster and not to a database.

## Decisions in brief

| Question | Decision |
|---|---|
| Subscribers in different databases | Each (publisher database, subscriber database) pair is an independent pipeline. |
| Several subscriptions in one subscriber database | At most one replays DDL. The others replicate rows only. |
| Executor | The apply worker of the DDL-replaying subscription in that database, as in phase 1. |
| Order across databases | None for database-local DDL. Global DDL is the only thing ordered across databases. |
| Roles, memberships, database privileges and ownership | Replicated through one cluster-wide queue and one global subscription, ordered against every database's DDL. |
| Passwords | The stored verifier is replicated. The statement text with the clear password never is. |
| Tablespaces | Not replicated. A statement that names a missing tablespace fails, as for a missing role. |
| Database settings, login profiles, `CREATE`/`DROP DATABASE` | Not replicated. |
| New publisher database | Set up by the operator, the way a database is added to an xCluster replication group. |

## 1. Several databases

### What is per database and what is per cluster

| Piece | Scope |
|---|---|
| Capture role of the extension, `ddl_queue`, `replicated_ddls` | Publisher database. |
| Publication, slot, virtual WAL | Publisher database. |
| Subscription, apply worker | Subscriber database. |
| `yb_subscription_replicate_ddl` | Read by each worker for its (database, subscription owner): `process_settings` also runs for background workers, so `ALTER DATABASE ... SET` and `ALTER ROLE ... IN DATABASE ... SET` both reach it. |
| `ysql_yb_publish_ddl_queue` | Publisher cluster, not changeable at run time, masters and tservers. |
| `yb_system.pg_yb_subscription_progress` | Subscriber cluster, one row per subscription. |
| Roles, tablespaces, `pg_database`, `pg_db_role_setting` | Cluster. |

So DDL replication is switched on database by database on both sides, and two databases share
nothing but the global objects of [section 3](#3-global-objects). The one switch that cannot be
scoped is `ysql_yb_publish_ddl_queue`: once on, every database that has the extension exposes its
queue to every `FOR ALL TABLES` slot in that database, including a CDC connector's.

### Topologies

- **One publisher database to one subscriber database, repeated for N databases.** N independent
  pipelines, each as phase 1 describes. Works as is.
- **One publisher database to several subscriber databases** (other clusters, or two databases of
  one cluster). One slot per subscriber; each subscriber database has its own extension tables and
  replays at its own pace. Works as is.
- **Several subscriptions in one subscriber database.** All of them write the same local
  `ddl_queue` and `replicated_ddls` and replay into the same schemas. A queue key is
  `(wall-clock microseconds, random())`, which identifies a DDL within one publisher database and
  nothing more, and two publishers that each create `public.t` cannot both be replayed. Rule: one
  subscription per subscriber database replays DDL, and the others replicate rows only. That is
  enough for shards of one shape consolidated into one database, where one shard leads the schema.
  Until a subscription option exists, the GUC is set for that subscription's owner
  (`ALTER ROLE ... IN DATABASE ... SET`).
- **Cascade** (A to B to C). B's apply worker inserts A's queue row into B's `ddl_queue` inside
  the apply transaction and B's event triggers do not fire (`session_replication_role = replica`),
  so B's own slot carries the row on to C once, at the right position. Expected to work; not
  tested.
- **Both directions.** A's row would return to A and collide with itself. It needs origin
  filtering, which this code base (PostgreSQL 15) does not have. Out of scope.

### A new database on the publisher

`CREATE DATABASE` is not captured, and the new database inherits neither the extension, its
capture role nor a publication. Nothing reaches the subscriber until the operator repeats the
per-database setup: create the database on both sides, install the extension (subscriber first),
turn capture on, create the publication and the slot, restore the schema as of the slot's snapshot
(empty if this is done before the first DDL), and create the subscription. xCluster has the same
model: a database joins a replication group by an explicit command.

### Open

- A rows-only subscription under `FOR ALL TABLES` still receives the publisher's queue rows.
  Checked on a cluster: with the extension in the subscriber database, the rows (including those
  the initial copy brings) are stored as data and nothing runs; without it, `CREATE SUBSCRIPTION`
  fails with `schema "yb_xcluster_ddl_replication" does not exist`. So every subscriber database
  of such a publisher needs the extension installed. Leaving the queue out needs the partial
  publications of the main design's phase 3.
- A choice of slot or database for `ysql_yb_publish_ddl_queue`, so that connectors in the same
  database do not see the queue.
- Announcing a new database through the global queue of section 3 and creating its subscription
  automatically. It needs a worker that creates subscriptions in databases it is not connected to.

## 2. Which worker runs the DDL, and in what order

A background worker is bound to one database, so database X's DDL can only run in a worker
connected to X: the leader apply worker of X's DDL-replaying subscription, inside its apply
transaction. N databases mean N apply workers, each running its own DDL. Every node runs a
launcher and a subscription is owned by one node (an advisory lock), so two databases' workers can
be on different nodes; anything they coordinate on has to be in a table, not in shared memory.

Within a database the order is the commit order of that stream. Across databases there is none:
each slot is its own virtual WAL with its own lag. Database-local DDL does not need one, because a
publisher transaction lives in one database and no catalog object refers to an object of another.
xCluster does the same: one `XClusterDDLQueueHandler` and one safe time per namespace.

What this buys: an index build or a failed DDL in one database does not hold another. What it
costs: the subscriber has no point in time that is consistent across databases, which is already
true of the rows.

Replayed database-local DDL also does not disturb other databases on the subscriber. With
per-database catalog versions it bumps only its own database's version; its `pg_shdepend` writes
are not global-impact (`ybModifyTable.c`). Global entries are: they bump every database's version,
so a DDL another worker has in flight can fail on the conflict, and the ordinary apply retry
covers it.

The only state two databases share is global, and that is where order across databases is needed.

## 3. Global objects

### What capture misses today

Event triggers do not fire for global objects, so the capture never sees `CREATE`/`ALTER`/`DROP
ROLE`, `ALTER ROLE ... SET`, `GRANT role TO role`, `REASSIGN OWNED`, `CREATE`/`ALTER`/`DROP
DATABASE`, `ALTER DATABASE ... SET`, the tablespace and profile commands, or `GRANT`, `ALTER ...
OWNER`, `COMMENT` and `SECURITY LABEL` on a database, tablespace or role (`utility.c`,
`EventTriggerSupportsObjectType`).

Replay runs each statement under `SET ROLE` to the publisher's role, so it depends on more than
the role's existence: on its attributes and memberships at that position, on `CREATE` on the
database for a non-owner's `CREATE SCHEMA`, and on who owns what. A missing role fails loudly.
`REASSIGN OWNED` and `GRANT ... ON DATABASE` do not: they diverge silently and a later statement
fails with a permission error far from the cause.

xCluster does not replicate global objects at all; they are managed by hand on both universes.
That remains the behavior when global capture is off, and for a PostgreSQL publisher.

### What is replicated

| Statement | Handling |
|---|---|
| `CREATE ROLE`, `GRANT role TO role`, `GRANT ... ON DATABASE` | Global queue. Additive: applied as soon as the global worker reaches it. |
| `ALTER ROLE` (attributes, password, `RENAME`), `REVOKE role`, `REVOKE ... ON DATABASE`, `ALTER DATABASE ... OWNER`, `DROP ROLE` | Global queue. Applied once every database has passed it. |
| `REASSIGN OWNED` | The current database's own `ddl_queue`, written from the hook. It changes that database's objects, so that stream's order is the one it needs. |
| Tablespace commands | Not replicated. A YugabyteDB tablespace is a placement policy over the publisher's zones. The operator creates one of the same name with the subscriber's placement; a statement naming a missing one fails, so geo-partitioned data never lands in the default placement unnoticed. |
| `ALTER DATABASE ... SET`, `ALTER ROLE ... SET` | Not replicated. The two sides differ on purpose (this feature's own switches are database settings), and replay does not depend on them: the settings that matter are captured with each statement. |
| `CREATE`/`DROP`/`RENAME DATABASE`, profiles, password history, parameter privileges, comments and labels on shared objects | Not replicated. |

### Capture

The extension's `ProcessUtility` hook runs in every backend and already sees these statements.
With a cluster flag on, it writes one row per global statement to a queue in `yb_system`
(`pg_yb_global_ddl_queue`, created by the master like `pg_yb_subscription_progress`), in the
statement's own transaction. A write to `yb_system` works from any database, as NOTIFY's writes to
`pg_yb_notifications` do, so it does not matter where the statement ran or whether that database
captures anything.

- The key is `seq`, the previous highest value plus one, read after taking an exclusive lock on
  the queue table that is held to commit. Concurrent global statements wait for each other, so
  `seq` order is the commit order with no gaps (an aborted entry's `seq` is reused).
  - Without the lock the second statement would fail. Concurrent global statements do not
    conflict today unless they write the same catalog row: the catalog version bump runs at the
    end of the DDL transaction under its own lock, and a conflict inside a DDL statement is not
    retried in READ COMMITTED. Checked on a cluster: two `CREATE ROLE`s, or a `CREATE ROLE` and
    a `GRANT CONNECT ON DATABASE`, both commit; with a `max + 1` insert added, the second fails
    with "could not serialize access"; with the lock first, the second waits and commits.
  - The lock serializes global statements for as long as the first transaction stays open. It
    needs object locking, which is off in debug builds by default, and READ COMMITTED: under
    REPEATABLE READ the read after the lock uses the transaction's snapshot and collides again.
- A role entry is not statement text. It is the role's catalog row after the statement (name,
  attributes, stored verifier, validity, connection limit), as `ysql_dumpall --roles-only` writes
  it, and replay is "create if missing, then set". The clear password never enters the queue, no
  deparser is needed, and a role entry can be applied twice.
- Membership and database entries are text; a database entry also names its database. The global
  worker maps that name to the local databases whose DDL-replaying subscription connects to it and
  skips the entry if there are none.
- Every per-database queue row additionally records `global_seq`, the highest `seq` its statement
  could see: one single-row read per DDL.

### Transport and executor

A publication for the queue in the publisher's `yb_system`, and a subscription in the subscriber's
`yb_system`, where the table exists under the same name. Its apply worker is the global executor
and reuses the phase 1 path: the row is applied to the local queue and executed in the same apply
transaction as the progress row. One global subscription per subscriber cluster: a second
publisher's roles would overwrite the first's.

The LISTEN/NOTIFY slot already streams a `yb_system` table in commit order, but through the
virtual WAL read directly by the notification poller, not a walsender. Checked against a running
cluster: a `replication=database` connection to `yb_system` works, and slot creation there fails
with "CDC streams are not supported for yb_system database". The master needs two changes in
`xrepl_catalog_manager.cc`:

- `CreateCDCStream` refuses any stream on `yb_system` whose slot name lacks the
  `yb_notifications_` prefix. The global slot needs its own admission (a reserved name or a
  flag). Reusing the prefix is not an option: such a slot is treated as a notification slot,
  which turns off implicit publication-change detection and skips the transactional-DDL
  preparation.
- `IsTableEligibleForCDCSDKStream` admits only user tables plus `pg_yb_notifications`, and no
  `yb_system` table counts as a user table (`TableInfo::IsUserCreated`). The queue table needs
  the same exemption.

Past the master, the walsender and pgoutput path does not depend on the database. The subscriber
side works today: a subscription created in `yb_system` (publishing from an ordinary database)
synced its table to READY and applied streamed rows, and its apply worker wrote its row in
`pg_yb_subscription_progress`.

### Ordering

A global change is visible to every publisher database at one commit time, and the subscriber's
streams reach that time at different moments. Two rules, both needed because replay checks
privileges.

**1. A database's DDL waits for the global DDL it saw.** Before running a queue row with
`global_seq = n`, the apply worker requires that the global worker has applied entry `n` (one row
in `yb_system`, written in the global worker's apply transaction). If it has not, the worker
aborts its transaction and retries, as phase 2 does when it cannot decide yet; this is a wait, not
an error, and must not trip `disable_on_error`. A token and not a comparison of commit times,
because the global stream is idle most of the time and an idle stream's position is only known as
of its last keepalive: every DDL in every database would wait for the next one. The token is
ignored on a cluster that has no global subscription.

**2. A global entry that takes something away waits for every database.** Before applying a
non-additive entry committed at hybrid time `G`, the global worker requires every DDL-replaying
subscription from the same publisher to be at or past `G`. Otherwise a database that lags would
replay, after the drop or revoke, a statement the publisher ran before it. Positions are
comparable because hybrid time is cluster-wide: each apply worker tracks its position as a hybrid
time (`yb_last_commit_ht`, advanced by commits and by the safe time in keepalives).
`pg_yb_subscription_progress.commit_ht` only moves on a commit, so an idle worker also has to
persist its keepalive safe time there. The in-memory value lives in the worker's shared-memory
slot (`pg_stat_subscription.yb_last_commit_ht`), visible only on the node that owns the
subscription, so the global worker cannot read it from another node. Checked on a cluster with an
ordinary `SEQUENCE` slot: while idle, the in-memory value advanced with wall-clock time on every
keepalive, and `commit_ht` stayed at the last applied commit. The keepalive needs
`ysql_yb_use_commit_time_ht_in_replication` on the publisher, not a hybrid-time slot.

Global entries apply strictly in `seq` order, so an additive entry behind a waiting one waits too.
Applying an additive entry early is safe: no statement before it can name a role that did not
exist yet.

```
global:      CREATE ROLE r (1)        RENAME r TO r2 (2)
database A:  ----- DDL as r ----------------|---- DDL as r2 (global_seq 2) ---->
database B:  -- DDL as r --- (lagging) -----|
```

Entry 1 is applied at once. Entry 2 waits until B has passed it. A applies rows meanwhile and
stops at its first DDL after the rename, which needs entry 2.

The cost: after a non-additive global entry, DDL replay in every database is paced by the slowest
database up to that entry. Rows keep flowing until a stream's next DDL. A disabled or failing
subscription holds the others' DDL until it is fixed, taken out of DDL replay, or the entry is
applied by hand and marked.

### Exactly once, failure, setup

- One worker applies global entries, each in a transaction with its progress row and the applied
  `seq`. Every entry is also harmless to repeat: role entries by construction, `GRANT` and
  `REVOKE` by nature, a rename or drop skipped when the old name is gone.
- A failing global entry is an apply error in the global subscription, resumed as in phase 1.
  While it is stopped, rule 1 holds every database's later DDL.
- Because entries can be repeated, setup has no race: create the global slot, copy the roles with
  `ysql_dumpall --roles-only`, then create the subscription. Entries between the slot and the dump
  replay over the dumped state and converge. The applied `seq` starts at the highest `seq`
  visible at the slot's snapshot, since earlier entries never arrive.

### Passwords

The verifier is in the queue table on both clusters (superuser only, like the progress table) and
in the global stream, which should use TLS. It is never in a database's `ddl_queue`, so it does not
reach the slots that `ysql_yb_publish_ddl_queue` opens. The replay log must not print a role
entry. Who may log in to the subscriber otherwise stays local: profiles and `pg_hba` are not
replicated.

### Alternatives rejected

- **Operator-managed, as xCluster.** No mechanism, and the failure is loud for a missing role. But
  every new role stops DDL replay until someone creates it, and a revoke that is forgotten leaves
  the subscriber more open than the publisher.
- **Global statements in one designated database's `ddl_queue`.** No new table or stream. A
  statement run from another database is lost unless it is refused there, and nothing orders it
  against the other databases' streams.
- **A commit-time barrier for rule 1.** No token to capture, but every DDL waits for a keepalive
  of an idle global stream.
- **Every global entry waits for every database.** One class instead of two, and it closes the
  corner in Open below. Then each `CREATE ROLE` paces all DDL by the slowest database.
- **Role statements as text.** The clear password would be stored, streamed and logged.
- **Replaying DDL as the subscription owner**, so that only role names matter and revokes need no
  order. Ownership and default privileges of created objects would be wrong; phase 1 decided
  against it.

### Open

- The master changes that admit the global slot and the queue table (see Transport and
  executor); the publisher side is untested until they exist.
- Taking the queue lock and writing the entry in a pre-commit callback instead of in the
  statement, as the catalog version bump does, would shorten the wait to the commit itself;
  whether a YugabyteDB write works at that point is untested.
- Where the subscriber stores the publisher identity it groups subscriptions by. Neither the
  connection string nor the `systemid` from `IDENTIFY_SYSTEM` is one: each tserver runs its own
  local initdb, so the `systemid` differs per node. The universe UUID works: checked on a
  two-node cluster, `select universe_uuid from yb_servers()` over a `replication=database`
  connection returns the same value on both nodes. The worker would read it at connect and record
  it with its progress row.
- How often an idle worker persists its keepalive safe time. It is a write per keepalive at most
  (an idle walsender pings once `wal_sender_timeout / 2` passes without a reply, 30 s by
  default), and that interval is also the least the global worker waits on an idle database. A write only while a non-additive global entry is pending
  would avoid the steady load but needs a signal to the workers.
- Global-row delivery in every database's stream instead of a global subscription. Each stream
  would then carry global DDL at its own position and neither rule would need a token or a
  position comparison, but a CDC stream would have to span two namespaces: `CreateCDCStream`
  rejects a table outside the stream's namespace.
- An additive membership applied early gives a lagging database's statement more `USAGE` than it
  had on the publisher, and `search_path` skips schemas without `USAGE`
  (`recomputeNamespacePath`). An unqualified name could resolve differently. Narrow; "every entry
  waits" is the fix if it matters.
- The queue does not exist until the master leader's background task creates it, which needs a
  live tserver and is skipped during a major upgrade (`YsqlManager::RunBgTasks`). Recommended:
  a global statement fails in that window with a retry hint, as `NOTIFY` does ("please try after
  a few seconds"). Skipping capture instead would lose the statement silently.
- A tablespace name map, and an allowlist for database settings, if asked for.
