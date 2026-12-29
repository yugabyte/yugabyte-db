# CDC table: logical replication through `pg_yb_cdc_changes`

## Summary

A walsender on YugabyteDB streams a logical replication slot from a per-database table,
`public.pg_yb_cdc_changes`, instead of reading every tablet's WAL through the virtual WAL. Pollers on
the tablet leaders copy each change into that table as it commits; the walsender reads the table in
commit order and hands PostgreSQL's decoder the same record batches the CDC service produces. It
guarantees:

- **Exactly-once delivery as in PostgreSQL:** nothing at or below a slot's `confirmed_flush` is sent again,
  anything after it may be, and nothing is lost, across walsender, tserver and master failures.
- **Commit order:** one transaction per commit time, with the commit time as its LSN.
- **The catalog as of the commit:** each change is decoded with its table's schema, publication membership
  and replica identity as of its record time. The walsender requires transactional DDL, so a DDL earlier in
  the same transaction applies to the changes after it.
- **Storage that doesn't wait for slots:** a user tablet releases WAL and history once its changes are in
  the table, and a dropped table's tablets go once drained.
- **Any number of slots** per database over one copy of the changes.

It is a prototype behind the test flag `TEST_cdcsdk_enable_cdc_table`: see [Status](#status). Code is cited by function name; paths are relative to `src/yb/` unless they start with `src/postgres/`. Two short names:
- **reader:** `src/postgres/src/backend/replication/logical/yb_virtual_wal_table_reader.c`
- **client:** `src/postgres/src/backend/replication/logical/yb_virtual_wal_client.c`

**[inferred]** marks a claim read from the code but not confirmed by a run or a test.

## Status

As of 2026-12-28. Layers 0–17 are built, as a stack of draft changes on master `794c2d9c47f` that replaces the
prototype yugabyte/yugabyte-db#38713. Everything runs only with the test flag. **It isn't ready to release:** the
third column below comes first.

The stack also replaces the earlier drafts built on that prototype, which are still open:
[#38839](https://github.com/yugabyte/yugabyte-db/pull/38839),
[#38840](https://github.com/yugabyte/yugabyte-db/pull/38840),
[#38842](https://github.com/yugabyte/yugabyte-db/pull/38842),
[#38843](https://github.com/yugabyte/yugabyte-db/pull/38843),
[#38844](https://github.com/yugabyte/yugabyte-db/pull/38844),
[#38845](https://github.com/yugabyte/yugabyte-db/pull/38845) and
[#38846](https://github.com/yugabyte/yugabyte-db/pull/38846). Review the new stack, not those.

| Area | State | Left before release |
|---|---|---|
| Capture: write path, scope, CDC safe time (layers 1, 2, 3, 15) | Built and tested | A table that joins a polled colocated tablet, a superseded poller, and stuck tablets ([limitations](#limitations-and-future-work) 2–4) |
| Slots and walsender (6, 7, 8, 14) | Built and tested | Read the table as an internal role ([Access control](#access-control)); show the walsender in `pg_replication_slots` without the slot lock (limitation 18) |
| Garbage collection (9) | Built and tested | Check the table in `SetCdcTableGcBound` (guardrail 3); an AutoFlag for the bound; the DocDB owners' review |
| Slot invalidation (17) | Built and tested | Decision 3 below |
| Isolation between databases (16) | Built and tested | — |
| [Guardrails](#guardrails) | 1 of 7 built (guardrail 5) | Guardrails 1–4, 6 and 7 |
| [Admin recovery](#admin-recovery) | Designed | The commands |
| [xCluster isolation](#xcluster-isolation) | 2 of 8 steps done (2 and 4) | The other steps, and the xCluster owners' review |
| [Upgrade and rollback](#compatibility) | Only slot invalidation has an AutoFlag | An on/off flag that isn't a test flag; removing what a rollback leaves |
| Backup, restore, PITR and clone | Not built | Decision 2 below |

One known duplicate isn't fixed in the stack: after a remote bootstrap a change can be written, and streamed,
twice. The bug is in master's tablet write code, and its fix is a change of its own
([Open questions](#open-questions), key uniqueness).

One fix overlaps with master: reading `pg_stat_replication` failed when a slot had never been streamed. Layer 7
leaves such slots out of the list the view reads. Master fixed the same failure on 2026-12-28 in
[#41793](https://github.com/yugabyte/yugabyte-db/pull/41793), which lists them with pid 0 and isn't in this
stack's base yet. The two merge without a conflict, and layer 7's rule then applies first.

### Layers

Each layer is one change on the one before it; there are no layers 5 and 10. The last column is the run of
2026-12-28 at the top of the stack, C++ tests unless it says Java; see [Results](#results).

| # | Layer | What it adds | Passed / run |
|---|---|---|---|
| 0 | xCluster poller hooks | Makes `XClusterPoller`'s extension points virtual, so that the CDC table poller can subclass it. No behaviour change for xCluster. | 249 / 249, the xCluster tests |
| 1 | CDC table and write path | The first slot creates `pg_yb_cdc_changes`. A poller on each tablet leader writes every committed change as one row, with its before and after images. | 27 / 27 |
| 2 | CDC safe time | The time per database below which every change is in the table. The walsender reads only below it. | 17 / 17 |
| 3 | Scope and catalog polling | One internal stream per database for all its slots. The polled tables follow publications, new, rewritten and dropped tables, and replica identities, each as of its commit. | 98 / 98 |
| 4 | Local RPC in the caller's thread | A caller with its own thread pool can run a local call in its own thread. Layer 13 uses it. | 67 / 67 |
| 6 | Slots, acks, retention | A slot's position is persisted and only moves forward. The sys catalog's history is kept from the slowest slot. | 12 / 12 |
| 7 | Reader core | The walsender streams a slot from the table: each change exactly once, in commit order, across restarts. | 57 / 57 |
| 8 | Reader: catalog as of each commit | Decodes and filters each change with the schema, publication and replica identity as of its commit, across DDL. | 54 / 54; Java 168 / 168 |
| 9 | Garbage collection | Compaction drops the rows that every slot has read, by a bound the master sends. | 63 / 63, with the DocDB unit tests |
| 11 | System tests | Exactly once end to end: client kills, restarts, failovers, splits, node changes and a chaos run. | 29 / 29 |
| 12 | xCluster poller hooks, second part | Lets a subclass send GetChanges itself and skip empty applies. No behaviour change for xCluster. | as layer 0 |
| 13 | Poller performance | GetChanges runs in process, in the poller's thread, and a response with nothing to write skips the output client. | 11 / 11 |
| 14 | Reader performance | The walsender batches its output, and takes no object locks when it reads the table. | 3 / 3 |
| 15 | CDC safe time from heartbeats | Replaces layer 2's use of xCluster's safe time table and service: the tservers report in the heartbeat and the master computes. | 11 / 11, with layers 2 and 3 |
| 16 | Isolation between databases | A lock, a refresh result and a sys catalog poller per database, so that one broken database doesn't stop the others. | 14 / 14 |
| 17 | Slot invalidation | A slot with a change unread for 7 days is invalidated, so that it can't fill the disk. | 8 / 8 |

### Decisions for the review

None is settled. Decisions 4 and 5 belong to the owners of the code; the others come with a recommendation.
1. **Where the table lives.** Move it from `public` to a reserved schema and mark it with a property that only the
   master can set (recommended), or keep it in `public` with the mark alone. In `public` a user's table can still
   take the name, and dump and restore need special cases.
2. **Slots after a restore, or after their internal stream is lost.** Invalidate them, so that the user creates new
   ones and copies the data again (recommended). A slot that goes on would miss changes without an error.
3. **Reads without heartbeats.** Since layer 17 a master outage of 30 s ends every walsender that reads a CDC table,
   with an error, and clients reconnect. Keep that (recommended), or make the walsender wait
   ([Open questions](#open-questions)).
4. **xCluster code.** The pollers stay in xCluster's consumer and subclass its poller for now. The xCluster owners
   have to accept the hooks of layers 0 and 12, or the pollers need a base of their own.
5. **Compaction.** The DocDB owners have to accept the two rules that drop rows and files below the bound.
6. **What a REPLICATION role may stream.** Every table of the slot's publication, as in PostgreSQL (recommended), or
   only the tables it can SELECT.
7. **Colocated tables.** Until a poller follows new tables, refuse a slot or publication change that adds a table to
   a colocated tablet that is already polled (recommended), or document the lost rows.
8. **A tablet stuck for 8 hours.** Release its history as today, but mark the database damaged so that no slot goes
   on silently (recommended), or keep the history until someone acts, and risk filling the disk.

Built as recommended, to confirm in the review of layer 16: a database whose refresh fails keeps its last good
registry entry and its CDC safe time moves on, and each database has one lock.

## Goals and non-goals

Goals:
- Release a user tablet's WAL, intents and history independently of how far any slot has read.
- Let a database have any number of slots without multiplying the work on its tablets.
- Keep PostgreSQL's logical replication model and output: publications, pgoutput and test_decoding,
  replica identity, and DDL between changes.
- Survive tablet leader changes, splits, tserver restarts and master failover without losing or
  repeating a confirmed change.

Non-goals:
- Slots of an LSN type other than `HYBRID_TIME`. The walsender refuses them, and the SQL get and peek
  functions fail.
- TRUNCATE, until TRUNCATE support lands; it streams nothing **[inferred]**.
- Partitioned tables, publication options, and `FOR TABLES IN SCHEMA` publications.
- A slot on a replicated database of an xCluster target: its GetChanges fails with `Corruption`
  (`XClusterCdcTableTest.DISABLED_TargetWithSlotOnReplicatedDatabase`), and an automatic-mode target
  refuses the master's `CREATE TABLE` of the CDC table (`XClusterCdcTableAutomaticModeTest.DISABLED_TargetWithSlot`).
  See [limitation 14](#limitations-and-future-work).
- Parallel reading of one slot: one single-threaded walsender reads each slot.

## Background

### The virtual WAL

A walsender on a `HYBRID_TIME` slot reads each tablet's changes through the CDC service, merges them in
commit order (the virtual WAL), and hands them to the decoder. Each tablet keeps its WAL, intents and
history from the slot's restart time, because the CDC service reads them as the walsender asks.

### What that costs

| Property of the virtual WAL | Consequence |
|---|---|
| Each tablet keeps WAL and history from the slowest slot's restart time | A slow or idle client holds storage on every tablet of the database |
| A dropped table's tablets are read in step with the walsender | They stay until the slowest slot passes the drop |
| Every slot reads every tablet | Work on the tablets grows with the number of slots |

The CDC table separates the two sides. Writing into it follows the tablets, at the pace they commit;
reading from it follows each slot, at the pace its client acks. A tablet is released once its changes
are in the table, and the table itself is garbage collected below the slowest slot.

## Design overview

```mermaid
flowchart LR
    subgraph Master
        CM["CatalogManager<br/>slot and stream records"]
        CSM["CdcsdkManager<br/>internal streams, polled tables,<br/>registry, catalog safe time"]
        MCDC["master CDC service<br/>ProcessSysCatalogChanges hook"]
        SC[("sys catalog tablet")]
        STS["CdcTableSafeTimeTracker<br/>CDC safe time per database"]
    end
    subgraph TS["Each tserver"]
        XC["XClusterConsumer"]
        P["CdcTablePoller<br/>one per polled tablet leader"]
        SP["sys catalog CdcTablePoller<br/>on one tserver the master names"]
        CDC["CDC service<br/>GetChanges, UpdateAndPersistLSN"]
        OC["CdcTableOutputClient"]
        PCS["PgClientService<br/>GetCdcSafeTime"]
    end
    subgraph DocDB
        UT[("user tablets")]
        CT[("pg_yb_cdc_changes")]
        CS[("system.cdc_state")]
    end
    subgraph PG["Walsender backend"]
        VW["virtual WAL client"]
        TR["table reader, SPI"]
        DEC["yb_decode"]
        PL["pgoutput or test_decoding"]
    end
    CM --> CSM
    CSM -- "heartbeat: registry, catalog safe times" --> XC
    STS -- "heartbeat: CDC safe time per database" --> PCS
    XC --> P
    XC --> SP
    P -- "GetChanges, in process" --> CDC
    CDC --> UT
    SP -- "GetChanges, forwarded" --> MCDC
    MCDC --> SC
    MCDC -- "before the response" --> CSM
    P --> OC
    SP --> OC
    OC -- "UPSERT" --> CT
    XC -- "heartbeat: pollers' safe times, tablets on change" --> STS
    CSM --> CS
    CDC --> CS
    VW --> TR
    TR -- "GetCdcSafeTime" --> PCS
    TR -- "SELECT" --> CT
    TR --> DEC
    DEC --> PL
    VW -- "UpdateAndPersistLSN, table_based" --> CDC
```

| Component | Code | Role |
|---|---|---|
| Internal stream | `CatalogManager::CreateCdcTableInternalStream`, `CdcsdkManager::RefreshCdcTableRegistry` | One per YSQL database except `yb_system`, plugin `yb_cdc_table`. Holds the polled tables, their tablets' cdc_state rows and barriers, and the sys catalog barrier. Created on a background pass or by the database's first slot. |
| User slot | `CatalogManager::CreateNewCdcsdkStream`, `cdc_table_user_slot` | A slot record with no tables. Its only cdc_state row is its slot entry. |
| Registry | `CdcsdkManager::RefreshRegistryEntry`, `CdcTablePollerRegistryPB` | Per active internal stream: the polled tables with their replica identities, their tablets, tablet start positions, and the tserver that polls the sys catalog for it. Changed one entry at a time, see [One database at a time](#one-database-at-a-time). Its version is the leader term in the high 32 bits and a count in the low ones (`NextCdcTableRegistryVersion`), so no version repeats across leaders; a tserver gets it on the heartbeat after it changes. |
| Pollers | `tserver/cdc_table_poller.{h,cc}` on `XClusterPoller`; `XClusterConsumer::StartCdcTablePoller` | One per (internal stream, polled tablet), on the tablet's leader. The sys catalog poller runs on the tserver that the stream's entry names, with a constant leader term. |
| Output client | `tserver/cdc_table_output_client.cc` | Writes I/U/D rows as non-transactional `PGSQL_UPSERT`s. Keeps a transaction's aborted subtransactions from its BEGIN. Writes the table's OID, looked up once per DocDB table, a hidden one included (`CdcTableOutputClient::TableOid`). |
| Catalog hook | `CdcsdkManager::ProcessSysCatalogChanges`, from `CDCServiceImpl::GetChanges` on the sys catalog tablet | Applies publication, table and replica identity changes before the sys catalog poller gets the response. |
| CDC safe time | `XClusterConsumer::FillCdcTableSafeTimeReport`, `CdcTableSafeTimeTracker`, `CdcsdkManager::ComputeCdcSafeTimes` | Each tserver reports the minimum of its pollers' applied safe times per database with every heartbeat; the master takes, for each polled tablet, the highest time that covers it, and the minimum of those once every tablet is covered. |
| Table reader | reader, client | SPI queries of the CDC table, a catalog pin, and catalog refreshes. |
| Garbage collection | `CdcsdkManager::SendCdcTableGcBound`, `AsyncSetCdcTableGcBound`, `RaftGroupMetadata`, the compaction file filter and feed | The master sends each CDC table tablet's leader the database's GC bound, which it writes to its Raft log with a ChangeMetadata op; every replica keeps it in its tablet metadata, and compaction drops the rows below it. |

A change's path, end to end:

```mermaid
sequenceDiagram
    autonumber
    participant App as Session
    participant T as User tablet leader
    participant P as CdcTablePoller
    participant S as Local CDC service
    participant C as pg_yb_cdc_changes
    participant M as Master
    participant W as Walsender reader
    participant D as Decoder and plugin
    participant R as Client
    App->>T: INSERT, commits at T1
    P->>S: GetChanges with explicit checkpoint, max_commit_time, replica identities
    S-->>P: records up to max_commit_time, safe_hybrid_time
    P->>C: CdcTableOutputClient UPSERT per I, U or D record
    P->>P: ChangesApplied: next checkpoint, applied safe time
    P->>M: heartbeat: min applied safe time of the tserver's pollers, with their tablets when they change
    M->>M: CDC safe time = min over the tservers, once they cover every polled tablet and the sys catalog
    M-->>W: heartbeat to the walsender's tserver, read with GetCdcSafeTime
    W->>C: SELECT a commit-time window below the CDC safe time, all 256 buckets
    W->>D: BEGIN, changes, COMMIT per commit time, LSN = commit time
    D->>R: pgoutput or test_decoding messages
    R-->>W: standby status update with the flush LSN
```

## Detailed design

### The CDC table

The master creates it in the slot's database when a slot is created, through a tserver's postgres
(`CatalogManager::CreateCdcChangesTableIfNotExists`):

```sql
CREATE TABLE IF NOT EXISTS public.pg_yb_cdc_changes (
  bucket_id INT NOT NULL,          -- yb_hash_code(row_ybctid) % 256
  commit_time BIGINT NOT NULL,     -- commit hybrid time
  transaction_id UUID NOT NULL,    -- nil for a single shard write
  record_time BIGINT NOT NULL,
  write_id BIGINT NOT NULL,
  relfilenode OID NOT NULL,        -- the DocDB table's relfilenode
  row_ybctid BYTEA NOT NULL,
  table_oid OID NOT NULL,          -- pg_class OID, which a rewrite keeps
  origin_id INT,
  op CHAR(1) NOT NULL,             -- 'I', 'U' or 'D'
  before BYTEA,                    -- serialized CdcTableImagePB
  after BYTEA,
  aborted_subtxns BYTEA,           -- little endian uint32s of a SubtxnSetPB
  PRIMARY KEY (bucket_id HASH, commit_time ASC, transaction_id ASC, record_time ASC,
               write_id ASC, relfilenode ASC, row_ybctid ASC))
  WITH (colocation = false)
```

Both sides take the columns from `kCdcTableColumns` (`cdc/cdc_table_columns.h`). Creating a slot then checks
that `public.pg_yb_cdc_changes` has exactly these columns, types and key (`CheckCdcChangesTable`), and fails,
naming the table, if not.

- **The change's table.** A row names its table by two OIDs. `table_oid` is what the reader opens the relation
  by, with no lookup or cache, whether or not the table still exists. `relfilenode` is in the key, and tells
  apart the old and new DocDB tables of a rewrite, which share an OID. Two OIDs take 8 bytes where the DocDB
  table id takes a 16-byte UUID, and the rest of that id is redundant: it is
  `GetPgsqlTableId(database_oid, relfilenode)` (`entity_ids.cc`), and each database has its own CDC table. The
  id can be rebuilt that way for logs, except for a shared catalog table (such as `pg_database`), whose
  database is template1, and for a catalog table during a major upgrade, since its id carries the PostgreSQL
  major version.
- **Images.** An image (`CdcTableImagePB`, `cdc/cdc_consumer.proto`) has one entry per column: attribute
  number, type OID, and the undecoded `QLValuePB`, absent for NULL. The pollers ask for undecoded values
  (`cdcsdk_request_source = WALSENDER`), and the reader converts them the way it converts the CDC service's
  values for a walsender. Images aren't readable from SQL.
- **Keys.** The key is computed from the change alone, so writing a change again overwrites the same row.
- **Access path.** The pollers write with raw DocDB operations, which maintain no secondary index, so the
  primary key is the only fast path. A reader query lists all 256 buckets to seek to a commit-time range in
  each.
- **Catalog changes.** The sys catalog poller writes its catalog tables' changes into the same table:
  pg_class, pg_publication, pg_publication_rel, pg_attribute, pg_type, pg_enum, and the transactional-DDL
  catalog tables when that is on (`GetCatalogTableIdsPolledByLogicalReplication`).
- **At most 256 tablets hold rows.** `bucket_id` is the only hash column and has 256 values, so the rows
  have at most 256 hash codes. A split key of a hash-partitioned tablet is cut to the hash code and must lie
  strictly inside the tablet's hash range (`Tablet::ValidateAndEncodeSplitKey`), so a tablet whose rows share
  one hash code fails to split with `TABLET_SPLIT_KEY_RANGE_TOO_SMALL`. The bucket count is hard-coded twice:
  `kNumBuckets` in the writer and `YB_TABLE_READER_NUM_BUCKETS` in the reader.
- **Owner and name.** The master's statement runs as `postgres` through `ExecutePgsqlStatements`, with no
  GRANT or REVOKE, so only superusers and roles allowed to read all data can read the table. The master finds
  it by name in `public` (`CdcsdkManager::FindCdcTableId`). With the test flag on, slots, publications and
  xCluster leave out `public.pg_yb_cdc_changes` only; a table of that name in another schema, or with the flag
  off, is a user table.

### Master metadata and scope

```mermaid
classDiagram
    class InternalStream {
        plugin yb_cdc_table
        cdc_table_internal_stream
        tables with tablet rows and barriers
        cdc_table_polled_tables
        cdc_table_history_retention
    }
    class UserSlot {
        cdc_table_user_slot
        slot name and publication
        snapshot_time
        no tables
    }
    class PolledTable {
        table_id
        start_time
        stop_time
        replica_identities
    }
    class ReplicaIdentityEntry {
        from_time
        replica_identity
    }
    class TabletRow {
        tablet_id and stream_id
        checkpoint
        cdc_sdk_safe_time
    }
    class SlotEntry {
        dummy tablet id and stream_id
        confirmed_flush_lsn
        restart_lsn
        record_id_commit_time
    }
    InternalStream "1" --> "*" PolledTable
    PolledTable "1" --> "*" ReplicaIdentityEntry
    InternalStream "1" --> "*" TabletRow
    InternalStream "1" --> "1" SlotEntry : min restart over slots
    UserSlot "1" --> "1" SlotEntry : its own acks
    UserSlot "*" --> "1" InternalStream : same database
```

A slot's **scope** is its publication's tables, or every table when the slot is bound to no publication or
the publication is FOR ALL TABLES (`CdcsdkManager::ReadTablesInScope`). The internal stream polls the union
of its slots' scopes.

The `CdcTablePolledTablesPB` fields (`master/catalog_entity_info.proto`):
- `catalog_time`: the commit time of the last catalog change applied.
- `start_time`: changes at or below it aren't polled. Unset for a table in scope when a slot was created.
- `stop_time`: the table is in no scope from then on.
- `replica_identities`: `(from_time, replica identity)` pairs.

They are persisted because the polled set can't be derived from the catalog as of any one time: a table can
be published, unpublished and published again between two polls.

### Times

| Time | Where | Meaning |
|---|---|---|
| Applied safe time of a tablet | `CdcTablePoller::ChangesApplied` → heartbeat `cdc_table_safe_time_report` | Every change of the tablet that commits at or below it is in the CDC table. It never goes down (`XClusterPoller::UpdateSafeTime`). |
| **CDC safe time** of a database | `CdcsdkManager::ComputeCdcSafeTimes`, heartbeat `cdc_namespace_to_safe_time`, `YBCPgGetCdcSafeTime` | The minimum over the registry's tablets and the sys catalog of the highest reported safe time that covers each, once all are covered. A tablet in no report holds it back. 0 while unknown. It never goes back on a tserver (`TserverXClusterContext::UpdateCdcSafeTimeMap`), see [Computing the CDC safe time](#computing-the-cdc-safe-time). |
| **Catalog safe time** of an internal stream | `ProcessSysCatalogChanges` (`cdc_table_catalog_safe_times_`, `CdcsdkManager::CatalogSafeTime`), heartbeat `cdc_table_catalog_safe_times` | The master has applied every catalog change up to it. Pollers send it as `max_commit_time`, and the producer returns nothing that commits after it. It only moves up. |
| `start_time` / `stop_time` of a polled table | `CdcTablePolledTablePB` | The table is polled from `start_time + 1`, and until the CDC safe time reaches `stop_time`. |
| Slot `restart_lsn`, `confirmed_flush` | the slot entry in cdc_state | A `HYBRID_TIME` LSN is a commit time. `restart_lsn` is the commit time of the last transaction the client flushed, plus 1. |
| Internal stream's restart time | its slot entry, `record_id_commit_time` | The lowest of its slots' restart times. Never moves back. The sys catalog keeps history and intents from it, and it bounds garbage collection. |
| Reader catalog pin | `YbSetVirtualWalCatalogSnapshot` (client) | The catalog the decoder reads. It starts just below the resume point (resume − 1), so a commit group at the resume point with a catalog change is refreshed at, as before a restart. It moves to the commit time of each catalog change the reader stops at. |

Each edge holds while the system runs:

```mermaid
flowchart LR
    A["internal stream restart time<br/>sys catalog history kept from here"] -->|"≤"| B["slot record_id_commit_time<br/>(restart_lsn − 1)"]
    B -->|"≤"| C["reader catalog pin"]
    C -->|"≤"| D["next commit time the reader asks for"]
    D -->|"strictly below"| E["CDC safe time"]
    E -->|"≤"| F["catalog safe time"]
```

- **pin ≥ restart.** The reader resumes at `max(restart_lsn, confirmed_flush, initial record commit time + 1)`
  and pins the catalog one below it (client `InitVirtualWal`).
- **next commit time < CDC safe time.** Every window ends at `min(next + window, safe time)`, and the query
  reads `commit_time < $2` (reader `YbReadBatch`).
- **CDC safe time ≤ catalog safe time [inferred].** The producer caps each user tablet's response safe time
  at `max_commit_time`, and the sys catalog poller publishes only safe times the master has processed.

### Computing the CDC safe time

Each tserver reports its pollers' safe times to the master with every heartbeat
(`CdcTableSafeTimeReportPB`, built by `XClusterConsumer::FillCdcTableSafeTimeReport`):
- **What is reported.** Per internal stream, the minimum applied safe time of the tserver's pollers, and the
  tablets of those pollers. A poller without a valid safe time (not yet applied, or stopped) is left out. Each
  safe time is read once, so a tablet is reported only with a time that is in the minimum.
- **Tablets only on change.** The set of tablets has a `cover_seqno` that moves whenever the set changes. The
  tserver sends the tablets until a heartbeat response acks that number
  (`cdc_table_safe_time_acked_cover_seqno`); after that only the minimums. An empty set is reported too, so the
  master drops what the tserver covered before.
- **The master** (`CdcTableSafeTimeTracker`) keeps the latest report of each tserver, keyed by its UUID and
  instance. A report with a `cover_seqno` the master has no tablets for, after a master leader change or a
  tserver restart, is not acked, holds back every database, and makes the tserver send its tablets next time.
- **The computation** (`UpdateCdcSafeTimesUnlocked`): a tablet is in the CDC table up to the highest safe time
  of the reports that cover it. A stream's CDC safe time is the minimum of these over its tablets in the
  registry, and the sys catalog tablet if it is polled, once every one of them is covered. Otherwise the
  stream keeps its last value. Reports and registry are read under one mutex, so the registry is at least as
  new as the reports (Invariant 1.3). The value only moves up in a leader term. The heartbeats run it at most
  every 500 ms, and a master task of its own (`CdcsdkManager::RunSafeTimeTask`, 1 s) runs it after dropping the
  reports of tservers that are no longer live. Neither takes the lock of a database, which can be held for long,
  across sys catalog writes and RPCs to tablets.
- **A report covers its tablets after they move.** Every change of a tablet that commits at or below the safe
  time its poller had is in the CDC table, so an old report is still a lower bound. A tablet reported by two
  tservers, the old and the new leader, counts with the higher time, so a tserver that stops, and is not yet
  taken for dead, holds back only the tablets that no other tserver covers.
- **Persistence.** The master keeps the CDC safe times in memory, and every
  `cdc_table_safe_time_persist_interval_secs` (30 s) writes each that moved into its internal stream's sys
  catalog entry (`cdc_table_safe_time`). A new master leader starts from those once it has computed the
  registry, so its values can be up to that interval behind the ones handed out before.
- **Never going back on a tserver.** Each report also carries the CDC safe times the tserver hands out
  (`namespace_safe_times`). A new master leader sends `cdc_namespace_to_safe_time` only once every live
  tserver has reported in its term, and raises its values to the highest of those first
  (`cdc_namespace_to_safe_time_complete` marks a response that has them). A tserver keeps the higher of the time
  it has and the one it gets. So a tserver hands out no lower time than before, and one that restarted gets no
  lower time than it handed out, as long as a tserver that did not restart has it. If the master and every
  tserver restart together, the times can go back by up to the persist interval. The master sends 0 for a
  database in the registry without a CDC safe time yet: the tserver keeps what it has, and drops only a database
  that the master no longer sends.

### Writing: the pollers

- **The poll.** With `cdc_table_poller_local_get_changes`, `DoPoll` releases `data_mutex_` and calls the local
  CDC service's GetChanges in the poller's thread (`CdcTablePoller::SendLocalGetChanges`, with
  `RpcController::set_force_local_calls_in_curr_thread`), which skips the meta cache lookup and two thread-pool
  hops per poll. A `LEADER_NOT_READY` answer is resent after 2 ms, doubling up to 1 s, until
  `cdc_read_rpc_timeout_ms`, and counts as no poll failure. The sys catalog poller always sends a
  `GetChangesRpc`: no tserver hosts that tablet.
- **Consistent records.** A poller refuses to run without `cdc_enable_consistent_records`: without it a
  response's safe time can pass a change a later response returns.
- **The ack.** A poller acks a response only through the next request's explicit checkpoint, and its
  `snapshot_time` becomes the tablet row's `cdc_sdk_safe_time`.
- **Idle tablets.** Responses with nothing to write skip the output client (`CanSkipApply`, with
  `cdc_table_poller_skip_empty_apply`) but still move the safe time. Back-off is xCluster's: after
  `async_replication_max_idle_wait` (3) empty polls a poller waits `async_replication_idle_delay_ms` (100 ms),
  so an idle tablet answers about 10 polls a second.
- **Pipeline.** A poller has one GetChanges in flight. The response is capped at
  `cdc_stream_records_threshold_size_bytes` (4 MB), then applied, then the poller polls again, so throughput
  scales with the number of tablets, not within one.
- **Write amplification.** Every row change is written again as one UPSERT, Raft-replicated. A table with
  replica identity FULL or DEFAULT carries whole rows in its images. One batch is one `YBSession`, fanned out
  over the CDC table's tablets by `bucket_id`.
- **Rate and threads.** The apply waits on the CDC table pollers' own rate limiter for the response's bytes
  (`cdc_table_poller_max_write_rate_mbps`, 100 MB/s per tserver, not shared with xCluster). Pollers share their
  own pool (`cdc_table_poller_thread_pool_size`, default the number of CPUs). A local GetChanges holds its
  thread until it returns, up to `cdc_read_rpc_timeout_ms` (30 s): when the CDC service forwards it to a new
  leader, or when a cdc_state tablet has no leader. The consumer's shutdown joins the pool's threads, so it can
  wait that long too.
- **Waits under `data_mutex_`.** As in xCluster, a poller holds `data_mutex_` while it waits for the rate limiter
  or for a lookup on the master, so either can delay its shutdown, and with it the start of new pollers.
- **Leader changes.** The old poller fails `IsLeaderTermValid` and invalidates its safe time. The new leader's
  consumer starts a poller within about a second (`TriggerPollForNewTablets`), from the tablet's cdc_state row,
  which trails the poller by up to `cdc_state_checkpoint_update_interval_ms` (15 s). Those changes are written
  again onto the same keys.
- **Measured by hand**, from commit messages: 66.9K changes/s drained with packed rows off, about 110K on.

### Reading: the table reader

Every walsender uses the table reader while the test flag is on (`YBCInitVirtualWal`); `yb_use_table_based_cdc`
without the flag fails. It streams only a `HYBRID_TIME` slot, only on a walsender connection, and only with
transactional DDL, table-level locks and transactional DDL replication all on; otherwise it fails with an error
naming the three settings. The LISTEN/NOTIFY background worker keeps the virtual WAL.

```mermaid
stateDiagram-v2
    [*] --> SafeTime
    SafeTime --> Idle: safe time at or below the next commit time
    SafeTime --> Window: otherwise
    Window --> Window: empty window, skip it and double it
    Window --> Idle: empty window that reaches the safe time
    Window --> Window: restart-read error, read again, at most 20 times
    Window --> Groups: rows
    Groups --> Emit: whole commit groups before any stop
    Emit --> Refresh: stopped at a catalog change or unknown table
    Emit --> SafeTime: batch consumed
    Refresh --> SafeTime: pin moved, table list replaced
    Idle --> SafeTime: walsender sleeps, then reads again
```

- **Order.** Rows are read in `(commit_time, record_time, write_id, transaction_id, relfilenode, row_ybctid)`
  order. Every row with one `commit_time` is one transaction whatever its `transaction_id`, as the CDC service
  does for a `HYBRID_TIME` slot, and its LSN is the commit time. A batch holds only whole commit groups: a full
  batch drops its last group, and a batch of one group is read whole.
- **Below the safe time only.** Rows of different tablets arrive out of commit order, so the reader reads only
  commit times strictly below a CDC safe time it fetched before the query's snapshot.
- **Window size.** 10 ms to 1 s of physical time. It grows while queries return few rows and shrinks while
  they return many, targeting the rows that sort in half of `work_mem`, between 1,000 and 20,000.
- **Skipping other tables' changes.** A walsender far behind can read many windows with nothing for its
  publication. `YbTableReaderGetChanges` returns after 1 s of that, so the walsender handles the client's replies
  and sends keepalives in between.
- **Restart-read errors.** The pollers write the table while it is read, so a read can fail with one; by hand,
  about one every 30 s at 30K changes/s. The reader aborts its own transaction and reads the window again, up
  to 20 times (`YbReadBatchWithRestarts`).
- **Large transactions.** A commit group over the 100,000-row batch cap is read in one query, so the reader's
  memory grows with the largest transaction.
- **Output batching.** With `yb_walsender_records_per_flush` > 1, `WalSndLoop` sends records already in hand
  (`YBCHasCachedRecord`) before it flushes. `WalSndWriteData` holds output back for up to 64 KB or 5 ms, checked
  only when output is written, so output can wait for about 10 ms plus the decoding of one record **[inferred]**.
- **Object locks.** A walsender whose table reader is active takes none (`YbSetObjectLockingForCurrTxn`,
  `YBCSetCdcTableReaderForCurrTxn`). By hand, they cost a fifth of its time at 50K changes/s.
- **Images.** The reader converts each entry by its type OID. It skips the `ybrowid` that DocDB adds to a
  table without a primary key (attribute number -100), as the decoder does on the CDC service path. Any other
  attribute number at or below 0 is a malformed row.
- **Fatal errors.** A malformed row, a table still unknown after a refresh, or 21 restart-read errors in a row
  stop the walsender, and it fails again on every retry.

### Slot lifecycle

```mermaid
sequenceDiagram
    participant C as Client
    participant M as CatalogManager
    participant CSM as CdcsdkManager
    participant TS as Tservers
    C->>M: CREATE_REPLICATION_SLOT s LOGICAL pgoutput HYBRID_TIME
    M->>TS: CreateCdcChangesTableIfNotExists through a tserver's postgres
    M->>CSM: PrepareReplicationSlot takes the lock of the database
    alt first slot of the database
        CSM->>CSM: ActivateInternalStream: catalog_time = now, initial internal slot entry
        CSM->>TS: sys catalog barrier, catalog tables into the stream
    end
    CSM->>TS: EnsureTablesInInternalStream: barriers on the scope's tables
    CSM->>CSM: replica identities as of now, persist the polled tables
    CSM->>CSM: RefreshDatabase: tablets in the registry
    M->>M: CreateNewCdcsdkStream: slot record, snapshot_time
    M-->>C: slot with its consistent point
```

The scope's tablets have barriers and are in the registry before the slot gets its `snapshot_time`, and
until their pollers report they hold the CDC safe time below the slot's start. The lock is held until the slot
record exists, so a background pass can't compute the internal slot entry without the new slot.

```mermaid
stateDiagram-v2
    [*] --> Inactive: bg pass or first slot creates it
    Inactive --> Active: first slot, ActivateInternalStream
    Active --> Active: slot added or dropped, scope union recomputed
    Active --> Inactive: last slot dropped, DeactivateInternalStream
    Inactive --> [*]: database dropped
```

- **A slot drop.** The drop RPC has no code for the CDC table. On the next pass the master sees the slot gone,
  recomputes the scope union, and gives the tables only that slot had a `stop_time`.
- **The last slot.** `DeactivateInternalStream` clears the polled tables, rolls back the user tables, removes
  the catalog tables and the sys catalog row, and deletes the internal slot entry. Tables aren't drained, since
  no slot is left to read them, and a slot created later starts after the rows already there.

### Acks and restart

```mermaid
sequenceDiagram
    participant R as Client
    participant W as Walsender
    participant CDC as Local CDC service
    participant CS as cdc_state
    participant M as Master bg task
    participant SP as Sys catalog poller
    R->>W: START_REPLICATION SLOT s LOGICAL 0/0
    W->>W: YBCInitVirtualWal: table reader while the test flag is on
    W->>W: refuse a slot whose LSN type is not HYBRID_TIME
    W->>W: refuse unless transactional DDL, table locks and transactional DDL replication are on
    W->>W: resume = max of restart_lsn, confirmed_flush, initial record commit time + 1
    W->>W: pin the catalog at resume − 1, YbTableReaderInit with the publication's tables
    loop streaming
        W->>R: records, LSN = commit time
        R-->>W: flush LSN
        W->>CDC: UpdateAndPersistLSN, table_based
        CDC->>CS: slot entry: restart_lsn, confirmed_flush_lsn, record_id_commit_time = restart_lsn - 1
    end
    M->>CS: each pass, internal slot entry = min over slots, never back
    SP->>CS: every second, read the internal slot entry
    SP->>SP: hold the explicit checkpoint at the newest op whose commits are at or below it
```

- **The ack.** `CalculateRestartLSN` (client) turns the flush LSN into the commit time of the last transaction
  the client has fully flushed, plus 1. With `table_based`, `CDCServiceImpl::UpdateAndPersistLSN` doesn't adjust
  that to a record boundary, since a table-reader walsender has no virtual WAL session to do it with. The slot
  only moves forward, and the call returns what it has afterwards.
- **The conditional write.** Two walsenders of one slot over time can deliver acks out of order: one whose
  connection died can have a call still on its way after its successor acked further. So the ack reads the
  slot's stored `(record_id_commit_time, confirmed_flush_lsn)` and moves each field forward on its own, to the
  larger of the stored and the acked value, writing nothing if neither moves
  (`CDCStateTable::AdvanceSlotPosition`). Otherwise it writes with a YCQL `UPDATE ... IF` that applies only if
  the stored position hasn't changed since the read, and rereads and retries, up to 10 times, if another ack
  got in between. The map stores the numbers as decimal strings, so the condition is equality rather than `<`.
  The ack is refused for a slot whose LSNs aren't `HYBRID_TIME`, for the internal stream, and for a
  `restart_lsn` of 0.
- **After a disconnect.** The walsender reads from the slot entry again. Groups at or above the resume point
  are re-read, and the decoder skips what is at or below `confirmed_flush`.
- **The sys catalog follows the slowest slot.** The master's background task moves the internal stream's
  restart time to the slowest slot's, and never back (`CatalogManager::UpdateCdcTableInternalSlotEntry`). The
  sys catalog poller holds its checkpoint there (`SysCatalogCheckpointToRetain`), and
  `CDCServiceImpl::PopulateSysCatalogTabletCheckPointInfo` keeps history from it, so a reconnected walsender
  can still decode a transaction through its intents.

### Catalog changes and DDL

The reader stops a batch before any commit group past its pin that has a row of a catalog table it watches
(`YbIsPublicationCatalogTable`), or a change of a table the pinned catalog lacks. The reader reports the stop
as a CDC service response reports a publication refresh; `YBCReadRecord` moves the pin to that commit time,
resets the catalog caches, and takes the publication's tables as of then (`YbTableReaderSetTables`). The
walsender always runs with transactional DDL replication on:

```mermaid
sequenceDiagram
    participant U as Session
    participant SP as Sys catalog poller
    participant C as pg_yb_cdc_changes
    participant W as Walsender reader
    participant D as Decoder
    U->>U: ALTER TABLE t RENAME COLUMN v TO w, commits at T
    SP->>C: pg_attribute row at T
    W->>W: group T is past the pin and has a watched catalog row: stop the batch
    W->>W: YBCReadRecord: pin at T, caches reset, tables as of T
    Note over W: watched tables: pg_class, pg_attribute, pg_namespace, the prpubid index, pg_publication, pg_publication_rel
    W->>D: pg_class or pg_attribute row of a table in the group: DDL record at its record time
    W->>D: pg_namespace row (ALTER SCHEMA RENAME): DDL record without a table
    W->>D: prpubid index row or pg_publication update: publication refresh record
    W->>D: DML records with record time and DocDB transaction id
    D->>D: read the catalog as of each record through the transaction's intents
    Note over D: aborted_subtxns from the CDC table skip rolled-back savepoints
```

- **Watched tables.** pg_type and pg_enum are polled into the table but don't stop the reader: each DML record
  is decoded as of its record time **[inferred]**.
- **The pin.** pggate applies the historical read context to every read, so `YbQueryAsOfNow` suspends it
  around the reader's own query (`YBCPgSuspendHistoricalReadContext`), and `YbReadBatch` resets the context
  the decoder left before it starts.
- **Which rows become records.** A catalog row without a transaction id is a single-shard write the refresh
  already read, so it becomes no DDL record. The group at a refresh also reads the tables of the list from
  before the refresh (`YbIsGroupTable`), because the decoder decides per change.
- **Caches.** After a refresh the relcache holds the transaction's tables as of its end, and decoding through
  intents up to a record doesn't invalidate it, so the client invalidates the caches once the refresh is done
  (`YBCInvalidateCachesForHistoricalReadContext`). Without that, a value inserted before a DROP COLUMN in the
  same transaction streamed as null.
- **Subtransactions.** The writer takes a transaction's rolled-back subtransactions from its BEGIN and stores
  them in `aborted_subtxns`.
- **The DDL mode.** The walsender refuses to stream unless `ysql_yb_ddl_transaction_block_enabled`,
  `enable_object_locking_for_table_locks` and `ysql_yb_enable_replication_slot_transactional_ddl` are all on
  (`YBCInitVirtualWal`).

### Publications and new tables

```mermaid
sequenceDiagram
    participant U as Session
    participant M as Master
    participant CSM as CdcsdkManager
    participant SP as Sys catalog poller
    participant P2 as Pollers of t2
    participant W as Walsender reader
    U->>M: ALTER PUBLICATION p ADD TABLE t2
    M->>CSM: AlterPublicationModifyTables: barriers inside the DDL, under the lock of the database
    U->>U: commits at T
    SP->>M: GetChanges on the sys catalog
    M->>CSM: ProcessSysCatalogChanges before the response: pg_publication_rel row at T
    CSM->>CSM: scope as of T has t2: start_time = T - 1, persist, refresh the registry
    M-->>SP: response with safe_hybrid_time past T
    Note over SP,P2: t2's tablets are in the registry and in no report, so the CDC safe time stays below T
    M-->>P2: heartbeat: registry with tablet_starts, safe time T - 1
    P2->>P2: poll from own cdc_state row, skip commits at or below T - 1
    W->>W: stop before group T, refresh: pin at T, p has t2
    W->>W: read group T and later with t2
```

- **Triggers.** Only inserts, updates and deletes on pg_class, pg_publication and pg_publication_rel make the
  master re-read the scope. It re-reads it as of each distinct commit time, in order, and skips commit times at
  or below the persisted `catalog_time`.
- **The hook runs before the response.** The sys catalog poller moves its safe time past T only once it has
  the response, and by then t2's tablets are in the registry and hold the CDC safe time back.
- **Removal.** A table that leaves every scope as of T gets `stop_time = T`, and is polled until the CDC safe
  time reaches T (`CdcsdkManager::RemoveStoppedTables`). Published again before it leaves, it stays.
- **Filtering.** Changes from between a removal and the table leaving are in the table though the table wasn't
  published, so the reader filters by the publication as of each commit time, refreshing at every publication
  catalog change.
- **Releasing.** A table that is in the stream but not polled is released only on a later pass, once the
  catalog safe time has passed both when it was first seen and the last publication DDL
  (`ReleaseUnneededTables`). Until then it may be in the middle of an ADD, or back in scope as of a catalog
  change the master hasn't seen yet.

```mermaid
stateDiagram-v2
    [*] --> InStream: barriers set at slot create, ALTER PUBLICATION or table create
    InStream --> Polled: in scope as of T, start_time = T - 1, none at slot create
    Polled --> Stopping: out of every scope as of T, stop_time = T
    Stopping --> Polled: back in scope before it leaves
    Stopping --> NotPolled: CDC safe time reaches stop_time
    NotPolled --> Released: still out of scope on a later pass
    NotPolled --> Deleted: dropped or rewritten, hidden tablets deleted
    Released --> [*]
    Deleted --> [*]
```

**New tables.** A table created in a slot's scope (an unbound slot, or FOR ALL TABLES) gets its barriers when
its tablets are created (`PopulateCDCStateTableOnNewTableCreation`); otherwise it enters through ALTER
PUBLICATION. It is polled from its pg_class change, and its tablets hold the CDC safe time until their pollers
report.
- The master adds a new table's tablets to the stream on its CDC background pass, at most
  `cdcsdk_table_processing_limit_per_run` (2) tables per pass of `catalog_manager_cdc_bg_task_wait_ms` (1 s).
  Until then the new tablets' pollers fail with "not part of stream" and hold the CDC safe time **[inferred]**.
- Every commit time with a pg_class, pg_publication or pg_publication_rel change re-reads the scope under
  the lock of the database, inside the sys catalog's GetChanges.
- A new table enters the master's in-memory map of streamed tables before the background task adds it to the
  stream. A new master leader also maps the tables the stream polls that are still in a scope, so a DROP after
  a failover doesn't delete their tablets before they are read.
- A new table whose replica identity isn't CHANGE keeps its history (`SetupCDCSDKRetentionOnNewTablet`).

### Rewrites and drops

```mermaid
sequenceDiagram
    participant U as Session
    participant CSM as CdcsdkManager
    participant P1 as Pollers of relfilenode r1
    participant P2 as Pollers of relfilenode r2
    participant C as pg_yb_cdc_changes
    participant W as Walsender behind both
    U->>U: ALTER TABLE t ALTER COLUMN TYPE copies rows into r2, pg_class points at r2, commits at T
    CSM->>CSM: ProcessSysCatalogChanges at T: r1 stop_time = T, r2 start_time = T - 1
    P2->>C: copied rows as INSERTs at T, new schema
    P1->>C: r1 changes up to T
    CSM->>CSM: CDC safe time reaches T: r1 leaves, GetTimeDoneWithHiddenTable = CDC safe time
    CSM->>CSM: r1 tablets deleted
    U->>U: DROP TABLE t at T2, r2 drained the same way and deleted
    W->>C: reads r1 and r2 rows later
    W->>W: table_oid from the row, the relation opened by OID
    W->>W: decode r1 rows with the old schema, r2 rows with the new one
```

- **A rewrite** is a pg_class change, so it needs no mechanism of its own: as of T the old DocDB table is out of
  scope and the new one is in. The rows the rewrite copies commit with the pg_class change, so they come out as
  INSERTs in the DDL's transaction.
- **When tablets are deleted.** The hidden tablets of a dropped or rewritten table are deleted once the CDC
  safe time passes the hide time (`CdcsdkManager::GetTimeDoneWithHiddenTable`), whether or not a walsender has
  read them. "Not polled" alone isn't enough: the table may have entered and left scope through catalog
  changes the master hasn't been served yet, and the CDC safe time can't pass those.
- **Finding the relation.** Each row carries the table's OID, which the writer looks up once per DocDB table
  while the table, hidden or not, still exists (`CdcTableOutputClient::TableOid`). The reader opens the
  relation by that OID; `relfilenode` only orders rows and tells the two DocDB tables of a rewrite apart.
- **A change, then a rewrite or drop of its table, in one transaction.** The change carries its table's OID,
  so it decodes after the table is gone and after its tablets are deleted; its replica identity is read as of
  just before the commit (`YbCacheReplicaIdentityOfGroupTable`).
- **Unknown tables.** A table still unknown after a refresh stops the walsender with `ERRCODE_UNDEFINED_TABLE`.
- **Reusing a dropped table's DocDB id.** A tserver's client keeps the dropped table's partitions under the
  same table id, so the pollers retry the first write to such a table **[inferred]**.

### Replica identity

```mermaid
sequenceDiagram
    participant U as Session
    participant M as CatalogManager
    participant CSM as CdcsdkManager
    participant TB as Tablets of t
    participant P as Poller of t
    participant PR as CDC producer
    participant W as Walsender reader
    U->>M: ALTER TABLE t REPLICA IDENTITY FULL
    M->>CSM: ReplicaIdentityAltered, before the DDL can commit
    CSM->>TB: decision persisted, then ChangeMetadata sets cdc_history_retention_required
    U->>U: commits at T
    CSM->>CSM: ProcessSysCatalogChanges at T: append from_time T, FULL
    M-->>P: registry with the list, heartbeat with catalog safe time at or past T
    P->>PR: GetChanges with max_commit_time and the replica identity list
    PR->>PR: each change uses the entry in force at its commit time
    W->>W: YbTableReaderReplicaIdentity: relreplident from pg_class at the pin
```

- **Writing.** The producer picks each change's replica identity by commit time. Without the
  `max_commit_time` bound, a change committed after an ALTER could be read with the identity from before it.
- **Pruning.** An entry is dropped once every polled tablet's `cdc_sdk_safe_time` is past the next entry
  (`CdcsdkManager::ReconcileHistoryRetention`, `MinPolledSafeTime`).
- **Reading.** The reader takes the identity from pg_class at its pin, not from the relcache, where
  `YbGetRelationWithOverwrittenReplicaIdentity` overwrites `relreplident`
  (`slot.c:YBCGetReplicaIdentityForRelation` → `YbTableReaderReplicaIdentity`). An ALTER of the replica identity
  changes pg_class, so the pin moves at it. pgoutput is refused replica identity CHANGE when the reader reads a
  change of such a table, not at a refresh: a table created with CHANGE and altered right after would otherwise
  fail the stream.
- **History retention for before images** is a per-table decision on the tablet. Every identity but CHANGE
  needs history, NOTHING included, because the producer reads the old row of an UPDATE for it. The decision is
  stored next to the schema but not in it, so a DDL that rolls back doesn't restore it
  (`RaftGroupMetadata::SetCdcHistoryRetention`). The latest decision time wins, and a new master leader sends
  an unfinished decision again.

```mermaid
stateDiagram-v2
    [*] --> REQUIRING: ALTER to an identity other than CHANGE, table enters the stream, or bg task finds none
    REQUIRING --> REQUIRED: ChangeMetadata applied, FinishHistoryDecision
    REQUIRED --> RELEASING: no entry needs before images, no DDL in flight, seen again after the catalog safe time passed it
    RELEASING --> [*]: tablets told, entry removed
```

### Several slots and databases

- **One internal stream per database** polls the union of its slots' scopes. A slot's stream id is used only
  for its own slot entry.
- **Each walsender** filters by its own publication as of each commit time and acks its own slot entry.
- **Retention.** The internal stream's restart time is the slowest slot's, so one slow slot holds the sys
  catalog's history and intents, and the CDC table's rows, for every slot of the database. User tablets follow
  their own rows.
- **Isolation.** On the master each database has its own lock, registry entry and sys catalog poller
  ([One database at a time](#one-database-at-a-time)). Databases share each tserver's CDC table poller pool and
  rate limiter.

### One database at a time

A database that fails, or waits for its tablets, must not hold up another one.
- **Lock.** `CdcsdkManager::CdcTableLock` is the lock of one database. Slot creation, a DDL that adds tables to
  the stream or alters a replica identity, and a sys catalog GetChanges response with a scope change each wait
  for it up to the deadline of their RPC, and then fail with `TimedOut`. The background pass only tries it, and
  leaves a database that is locked to the next pass. No thread takes two of them. `cdc_table_registry_mutex_` is
  taken after it, and no RPC or sys catalog access is done with that one held.
- **Refresh.** `RefreshDatabase` first brings the registry entry up to date from what is persisted with the
  stream, without RPCs to tablets, and publishes it. Then it brings the polled tables in line with the slots, and
  last does the upkeep: slot entry, garbage collection bound, releases, history. A failure of the upkeep is only
  logged. Slot creation and catalog changes refresh their own database only.
- **A failed refresh** leaves the database's entry as it was, and says so in `GetCdcTableDatabaseStatuses`, the log
  and `cdc_table_registry_refresh_failures`:

| Health | When | Registry entry | CDC safe time |
|---|---|---|---|
| `kStale` | The refresh fails, and an earlier one in this leader term worked | The last good one | Moves |
| `kUnloaded` | None has worked in this leader term | None: the stream is in `unloaded_stream_ids`, and a tserver keeps the entry it has | Stays at the persisted one, or the highest that a tserver handed out |
| `kHeld` | The CDC table is gone, was renamed, or is not the one in `cdc_table_id` | As above | Held: a walsender finds the table by name, and could read another one |

A stale entry breaks no guarantee, so the safe time may move. A table that enters a scope holds the sys catalog
poller's safe time below that commit until its tablets are in the entry (Invariant 1.3), a slot is not created, a
split tablet stays in the entry and its safe time doesn't pass the split, and a table that left its last scope only
holds the safe time back.

While a database is `kUnloaded`, its user tablets are polled no further than the catalog safe time the tservers had:
the master sends a new one only with an entry.

- **The CDC table's id** is persisted with the internal stream (`SysCDCStreamEntryPB::cdc_table_id`) when the first
  slot is created. So a new master leader too can tell the table from another one that took its name. A move to
  another schema isn't detected.
- **What still waits.** The background pass goes through the databases one after the other, so tablets that are slow
  in one database delay the upkeep of the others, and the registry change that follows a split. Their slot creation,
  DDL and safe times don't wait.

### Tablet splits and master failover

```mermaid
sequenceDiagram
    participant PP as Parent poller
    participant TS as Its tserver
    participant M as CdcsdkManager
    participant CP as Child pollers
    PP->>PP: GetChanges returns TABLET_SPLIT, freeze the applied position, TryAgain
    Note over PP: its frozen safe time keeps the CDC safe time below the unread changes
    loop every heartbeat
        TS->>M: cdc_table_split_reports with the applied position
    end
    M->>M: replace the parent by both children in one registry version
    M-->>CP: tablet_starts: reported position and split_ancestor_tablet_ids
    CP->>CP: start at the max of the reported position, own row and ancestors' rows
    CP->>CP: first request forces its cdc_state write, then the parent can go
```

- **A child polls the parent's changes.** GetChanges reports a split as soon as the tablet is marked split,
  without draining its WAL; the unread changes are in the children's copy of the WAL.
- **Positions.** The checkpoint and the safe time are compared separately. The ancestors' rows count because a
  child's own row is a copy of the parent's from when the split was registered, and the parent's row, and the
  history it holds, can move on before the split applies.
- **Cost.** The parent's safe time is frozen until the master's next background pass (1 s), a heartbeat (1 s),
  the children's pollers starting (up to 1 s) and their first poll: 2–4 s per split **[inferred]**, for every
  slot of the database. The parent's WAL and row stay until the children's first cdc_state write.
- **The CDC table splitting** needs no handling: the reader reads by primary key and the writers go through the
  meta cache (`WalsenderExactlyOnceAcrossCdcTableSplitAndLeaderChange`).

```mermaid
sequenceDiagram
    participant NM as New master leader
    participant TS as Tservers
    TS->>NM: safe time reports, not acked: the tservers send their tablets next time
    NM-->>TS: heartbeats without a registry or CDC safe times, pollers keep running, tservers keep their times
    NM->>NM: StartCdcTableRegistry: every polled stream unloaded, load the persisted CDC safe times
    NM->>NM: RefreshDatabase, one by one: rebuild the entry from the persisted polled tables and current tablets
    NM-->>TS: new registry version, reported split positions lost
    TS->>TS: replaced pollers start from their own and ancestors' rows: re-read, never skip
    NM->>NM: ComputeCdcSafeTimes over the new registry and this term's reports
    NM-->>TS: CDC safe times, once every live tserver has reported, raised to the highest any tserver handed out
```

A new master leader computes no CDC safe time for a database until it has rebuilt that database's entry from the
persisted polled tables: without the entry it can't tell which tablets the reports must cover. Until then the
tservers keep the entry they have. A table leaves
the stream once the CDC safe time reaches its `stop_time`, with or without a walsender reading, and the CDC
table is its only copy from then on.

### Sys catalog poller placement

Each internal stream has its own poller of the sys catalog tablet, whose catalog safe time gates the user tablets of
its database through `max_commit_time`. `CdcTableSysCatalogPollers` picks the tserver, by a hash of the stream and
the tserver, so that a tserver that fails holds up only some databases. The master checks the choice every second in
`RunSafeTimeTask`, and the tservers learn of a change with their next heartbeat:
- **Eligible:** live tservers of the primary cluster on neither the blacklist nor the leader blacklist. Read
  replicas and draining nodes never get a poller.
- **Sticky:** the current tserver keeps the poller while its last heartbeat is younger than
  `cdc_table_sys_catalog_poller_heartbeat_timeout_ms` (5 s). Another one qualifies only with a heartbeat younger than
  half that. So a late heartbeat moves the poller at most once, and a tserver that comes back, leaves the blacklist
  or joins doesn't take it.
- **Moved when its requests stop:** a tserver can heartbeat while its poller is stuck. The poller puts its tserver's
  UUID in each GetChanges, and the master's CDC service notes it before anything can fail the request. After
  `cdc_table_sys_catalog_poller_request_timeout_ms` (2 min) without one the poller moves to a tserver that hasn't had
  its turn, and the timeout doubles, up to 16 times, until a tserver has kept asking for that long. A request that
  fails counts as progress: another tserver would ask the same master the same thing.
- **Fallbacks:** with no fresh candidate, any eligible tserver, which covers a new master leader that has had
  no heartbeats yet; with none of those, any live tserver.

A new poller starts from the sys catalog's cdc_state row, which retention holds at the slowest slot's restart,
so it re-reads and rewrites the catalog changes from there **[inferred]**. A replaced poller keeps polling
until a heartbeat brings it a registry without it, because its leader term is a constant and the master's sys
catalog GetChanges checks neither the caller nor the registry version; why that overlap is safe is
[G4](#g4-the-catalog-path-never-goes-back). For the sys catalog tablet of a CDC table internal stream,
`CDCServiceImpl::UpdateCheckpointAndActiveTime` keeps the stored checkpoint when it is ahead, under a mutex in
the master's CDC service, which serves every GetChanges of that tablet. The caller's active time is still
written; `cdc_sdk_safe_time` and the last replication time stay as stored, with the checkpoint.

### Garbage collection

Each database's CDC table is garbage collected (GC) below a bound that no slot can still need, by compaction on every replica of its tablets.

**The rule.** Drop every row with `commit_time < GC bound of the database`. The master computes the bound and
sends it to each CDC table tablet's leader, which writes it to the tablet's Raft log, and compaction drops the
rows below it. A row is never dropped for any other reason, not by table and not by age: a slot reads
the table from its resume point upwards and never below it, and a row whose table was dropped, unpublished or
rewritten is still needed by a slot behind that event.

**The bound with slots** is the internal stream's restart time, `record_id_commit_time` of its slot entry. The
master's CDC background pass sets it to the minimum over the database's slot entries, under the lock of the database
(`UpdateCdcTableInternalSlotEntry`, from `CdcsdkManager::MaintainInternalStream`), and it never moves back.
Every slot counts, with or without a walsender, as a PostgreSQL slot holds WAL. The comparison is `<`, not
`<=`: an acked slot has `record_id_commit_time = restart_lsn - 1` and resumes one above it, and a slot that has
never acked has `record_id_commit_time` equal to its start time (`MakeSlotEntry`) and resumes at it.

**The bound without slots.** When the last slot is dropped, `DeactivateInternalStream` deletes the internal
slot entry, and the rows are never read again. The bound becomes the **deactivation time** `P`, a new field
`cdc_table_gc_time` in the internal stream's `SysCDCStreamEntryPB`:
- `DeactivateInternalStream` takes `P` as the max of master clock `Now()`, the `P` already saved, and the
  internal slot entry's restart time, and persists it before it deletes the internal slot entry. Slots start at
  `MaxGlobalNow()`, which can be ahead of `Now()`, so without the restart time the bound could go back. A crash between the two leaves the old entry, a lower and still safe bound.
- The master sends `P` only once it is persisted, so a deposed leader can't send a `P` a new leader doesn't
  know.
- Rows written afterwards with `commit_time < P`, by pollers the registry hasn't removed yet or by re-reads,
  are never read; a later compaction drops them.

**A slot created later.** `ActivateInternalStream` sets the internal restart time to `catalog_time`, and the
slot starts at `MaxGlobalNow()` (`CreateNewCdcsdkStream`), both under the lock of the database. Activation uses
`catalog_time = max(Now(), P + 1)`, so it doesn't depend on a new master leader's clock being past `P`. A slot
created where slots already exist starts at `MaxGlobalNow()`, after the internal restart time, and its entry is
written under the same lock as the pass that computes the bound.

**Dropped tables and databases.** A dropped or rewritten table's rows follow the rule; once every slot is past
the drop, they go with the rest. Rows of tables out of every scope are filtered by the reader and collected by
commit time too; collecting them earlier, by table, isn't worth a second drop rule. A dropped database's CDC
table goes with it, and the master stops sending a bound for it.

```mermaid
flowchart LR
    SE["slot entries in cdc_state<br/>record_id_commit_time"] -->|"min, each CDC bg pass"| IE["internal slot entry<br/>cdc_state, persisted, never back"]
    IE -->|"active database"| B["bound per database<br/>CdcsdkManager, in memory"]
    PT["cdc_table_gc_time<br/>stream's sys catalog entry"] -->|"no slots"| B
    B -->|"minus cdc_table_gc_retention_ms, once risen by cdc_table_gc_interval_ms<br/>SetCdcTableGcBound RPC"| L["tablet leader: ChangeMetadata op<br/>cdc_table_gc_bound"]
    L -->|"Raft apply, max"| RM["every replica's tablet metadata"]
    RM --> CF["compaction: file filter + compaction feed<br/>drop commit_time below bound"]
```

- **Master.** On each pass, `CdcsdkManager` computes a bound per CDC table from what is persisted: the
  internal slot entry if the database has slots, `cdc_table_gc_time` otherwise. A database with a slot being
  created gets none that pass, and its tablets keep the bound they have. The master subtracts
  `cdc_table_gc_retention_ms` (15 minutes) before sending, as a backstop against a bug in the bound.
- **Send.** After each refresh of the database, `SendCdcTableGcBound` sends a table's bound to each of its tablets
  once it has risen by `cdc_table_gc_interval_ms` (2 minutes) since the last send in this leader term, as an
  `AsyncSetCdcTableGcBound` task (an `AsyncTabletLeaderTask`) calling the new tserver admin RPC
  `SetCdcTableGcBound`. The task follows the tablet's leader and retries, except on a missing tablet or
  `InvalidArgument`; a tablet that misses a bound gets the next one. A bound that stops rising, as after the
  last slot is dropped, is sent again every hour (`kCdcTableGcResendInterval`). A new master leader sends every bound with
  its first pass. Neither the master nor the tserver persists a bound: it reaches disk in the tablet metadata,
  below.

**The leader writes the bound to the WAL.** `SetCdcTableGcBound` refuses a request that also sets a schema,
schema version, altered table or indexes, and submits a ChangeMetadata Raft op with a new field,
`cdc_table_gc_bound`, through `SubmitChangeMetadataOnLeader`. The op's apply raises the bound and reads no other
field. It changes no schema, so unlike AlterSchema it neither pauses writes nor bumps the schema version. A
deposed leader's op fails in Raft, and the task retries on the next leader.

**Every replica keeps it.** A replica's apply keeps the max of its bound and the op's in `RaftGroupMetadata`,
persisted in the superblock, as `cdc_sdk_history_retention_decision_time` reaches replicas
(`RaftGroupMetadata::SetCdcHistoryRetention`). Remote bootstrap copies it, and split children inherit it
**[inferred]**. Every replica compacts with a bound it applied from the log, so followers need nothing from the master.

**Compaction drops the rows**, by two rules:
- **Whole files.** `DocDBCompactionFileFilter` already discards whole SST files by the largest frontier's hybrid
  time, for TTL. It also discards a CDC table file whose largest write hybrid time is below the bound less the
  maximum clock skew (`max_clock_skew_usec`), and below the history cutoff. `Tablet` installs it on every
  non-colocated YSQL tablet through `CdcTableGcFileFilterFactory`, which acts only once the tablet's metadata
  holds a bound. Only the CDC table's tablets get a bound, so a user table of the same name is never filtered.
  Every row in such a file has `commit_time < bound`, since a change is written after it commits
  **[inferred: hybrid time propagation]**; see [G5](#g5-garbage-collection-never-drops-a-row-a-slot-can-read).
  It reads nothing. The table is append-mostly, so old files are close to time-ordered, and this is the common
  case.
- **Rows in files that straddle the bound.** `DocDBCompactionFeed` drops a row whose `commit_time`, the first
  range column after `bucket_id`, is below the bound, which reaches it through `HistoryRetentionDirective`.
  Unlike the file rule, it doesn't wait for the history cutoff, so restoring a snapshot or PITR to a time
  before a compaction doesn't bring those rows back. Waiting would let what holds the cutoff, such as a PITR
  schedule, hold garbage collection back. Slots read only at or above the bound; another reader, such as an
  admin's SELECT that started before the compaction, can miss rows.

**Compactions happen on their own**; garbage collection triggers none. Before any other pick, universal
compaction deletes every file the file filter drops, however many (`PickCompactionUniversalDeletion`, logged as
"compacting for direct deletion"), but it picks only once a tablet has
`rocksdb_level0_file_num_compaction_trigger` (5) files. A whole file also has to be below the history cutoff,
so with the default 900 s history retention it goes at least 15 minutes after its newest row. Rows in
straddling files go with the next compaction that rewrites them.

**Idle tablets.** A tablet with fewer files than the trigger keeps its files below the bound until writes flush
enough files to make a pick; scheduled full compactions are off by default. That's at most 4 files per tablet,
acceptable for now. A replica could instead request a deletion-only compaction when its bound rises; see
[open questions](#open-questions).

**Cost.** One RPC and one small Raft op per CDC table tablet each time its bound rises by
`cdc_table_gc_interval_ms`, plus one per tablet in each master leader term and each hour without a rise, and no reads or writes per row. A whole file goes without being read; a straddling file is rewritten as its
compaction would rewrite it anyway. Space comes back when the compaction runs, not when the bound moves.

**Precedents.** DocDB already garbage collects at compaction, in the same places:
- `DocDBCompactionFeed` (`docdb/docdb_compaction_context.cc`) drops, row by row: versions overwritten or deleted
  below the history cutoff, and delete markers below it, a cutoff CDC and xCluster hold back; values whose TTL
  has expired; values of columns in the schema's `deleted_cols`; rows of a colocated table dropped by a
  table-level tombstone; keys outside a split tablet's key bounds; and vector index reverse mappings out of
  bounds or of a dropped column or table (`VectorMetadataFilter`).
- `DocDBCompactionFileFilter` (`docdb/compaction_file_filter.cc`) deletes an SST file whose newest write is past
  the YCQL table TTL, without reading it, behind `tablet_enable_ttl_file_filter` (off by default). The GC file
  rule is built on it. TTL expiry must drop files oldest-first; the GC rule needn't, since every write in a
  dropped file is below the cutoff.
- `DocDBIntentsCompactionFilter` (`docdb/docdb_compaction_filter_intents.cc`) drops the intents of applied or
  aborted transactions, and external xCluster intents.

Dropped columns and split key bounds also reach every replica by a replicated op (ChangeMetadata, split) that
compaction then acts on, as the bound does. `HISTORY_CUTOFF_OP` replicates a cutoff through Raft too, when
`enable_history_cutoff_propagation` is on, but keeps it in the RocksDB frontier, not the tablet metadata. What's
new is the key: every existing rule decides by an entry's write time, TTL, schema, key range or transaction
state, and dropping rows by `commit_time < bound` is the first to look at the value of a key column.

**The reader.** Its query seeks each bucket to `commit_time >= resume`, at or above the bound, so compaction
drops only rows no reader reads. Compaction keeps each version's hybrid time, so it causes no restart-read
errors **[inferred]**.

**Slot invalidation** (layer 17). A slot is invalidated once it has had a change to read for longer than
`cdc_table_max_slot_retention_secs` (7 days by default, 0 for never). Without the cap, one abandoned slot keeps
its database's table, and the sys catalog's history, growing forever. It is PostgreSQL's
`max_slot_wal_keep_size`, by age rather than size.
- **When.** On an idle database a healthy slot's restart time doesn't move, so its age alone says nothing: the
  slot must have an unread change that is older than the cap. While a database's internal restart time `R` is
  older than the cap, the master's heartbeat responses carry it. `CdcTableUnreadScanner` on each tserver then
  seeks every bucket of the CDC table tablets it leads to the first key **above** `R`, every
  `cdc_table_unread_scan_interval_ms`, and the tserver reports the lowest commit time found per CDC table, `O`.
  Above, not at: `R` is the commit time of the last transaction that the slowest slot confirmed.
  `CdcsdkManager::InvalidateSlotsFarBehind` takes a slot to be behind if some reported `O` is older than the cap
  by the master's physical clock, is above the slot's `record_id_commit_time`, and is below the CDC safe time.
  The last condition is for a stalled poller: no slot can read above the safe time, so none is at fault. A slot
  is invalidated only after the same master leader has found it behind for an hour, or for the cap if that is
  shorter. Otherwise a universe that was down for longer than the cap would lose every slot with an unread
  change before its client could connect.
- **Quiet tables in a busy database.** The reader reads the changes to tables outside of the slot's publication
  and drops them, and no client acks those. The client (`TrackChangesDroppedByTableReader`) tracks them as a
  skipped transaction, at most every 10 s, which is acked once everything before it is. Without that, a healthy
  slot whose own tables are quiet would hold the bound and be invalidated.
- **Mark.** `CdcsdkManager::InvalidateSlots` takes a database, optionally one of its slots, and a reason. It
  persists `cdc_table_invalidated_time` and `cdc_table_invalidation_reason` in each slot's
  `SysCDCStreamEntryPB`, one slot at a time, and keeps the first mark on a repeated call. The pass that finds
  slots behind calls it for one slot. [Admin recovery](#admin-recovery), restore and a lost internal stream need
  it for a whole database, and don't call it yet.
- **What the user sees.** START_REPLICATION fails with PostgreSQL's error for an invalidated slot, "can no longer
  access replication slot", with the cause `wal_removed` and the reason. `pg_replication_slots` shows
  `wal_status = lost` and `invalidation_reason = wal_removed`. The slot can only be dropped. A slot that is
  streamed from the CDC table is `lost` only for this: `cdc_intent_retention_ms`, after which an idle slot of the
  WAL path shows it, doesn't apply.
  Neither does the master's expiry of slots that are bound to a publication: it goes by a slot's tablet rows in
  cdc_state, and these slots have none.
- **Tell.** Every heartbeat response carries the invalidated slots that aren't dropped, once the leader has
  loaded them, which it does when it starts its registry. `GetCdcSafeTime`, which the reader calls before each window, takes the slot's stream and
  fails for an invalidated one. The reader calls it again after a batch is read and before it is sent, and a
  failure ends the walsender. `UpdateAndPersistLSN` fails for the slot too.
- **Fence.** The slot keeps holding the bound until `cdc_table_slot_invalidation_fence_ms` (60 s) after the
  leader first put it in its heartbeat responses, on the leader's own clock. A tserver lets the reader's check
  pass only within half the fence from when it sent the request of its latest heartbeat that brought the list.
  The fence travels with the list; the leader waits for the longest one it has sent in its term. An older
  master sends CDC safe times without a list, which counts as 30 s.
- **After.** `FenceInvalidatedSlots` persists `cdc_table_invalidation_fenced`, and the slot counts as dropped for
  the CDC table: it leaves the scope union, the internal restart time and the bound. A database whose every slot
  is fenced is deactivated. Both steps are per database, under its lock, so a database whose
  [refresh fails](#one-database-at-a-time) invalidates no slot for its age until it works again. The slot's record and cdc_state entry stay until the user drops it, as in PostgreSQL.
  The second flag is persisted so that a new leader doesn't activate the internal stream again, or have the
  slot's tables polled again, for a slot that is already counted out.

Metrics per database on the master leader: `cdc_table_gc_bound_lag_ms`,
`cdc_table_oldest_unread_change_age_ms` (0 unless a slot is past the cap) and `cdc_table_slots_invalidated`. The
slot holding the bound is logged when it changes. The table's size already comes from its tablets' SST metrics.
Not built, per CDC table tablet: the bound received, the bound in its metadata, failed bound ops, and the files
and rows compaction dropped below the bound.

Decided on 2026-12-14: the 15-minute retention margin; invalidation after 7 days, configurable; and the
conditional ack write first, as a fix of its own, which is done. Decided on 2026-12-17: the bound in the WAL and
compaction-time drops in the first version.

### Operational behaviour

"Pause" means the database's CDC safe time stops, so every slot of that database stops streaming; nothing is
lost, but nothing new comes out. Durations marked **[inferred]** add up the default intervals on the path.

| Scenario | Correctness | Freshness and availability | Cost |
|---|---|---|---|
| High write throughput | Holds | The slowest tablet sets the lag for the whole database | Every change written twice; apply capped at 100 MB/s per tserver |
| Leader changes, stuck tablets | Holds: re-reads land on the same keys | One stuck tablet pauses every slot of its database; a stuck sys catalog poller pauses its databases for about 2 min | Up to 15 s of changes re-read per moved tablet |
| Tablet splits | Holds | Each split pauses the database for 2–4 s **[inferred]** | Parent WAL kept until the children report |
| New tables | Holds, except tables joining a polled colocated tablet | About 0.5 s of pause per new table in scope **[inferred]** | A bulk load is written twice |
| Node add, remove, blacklist | Holds: moves are leader changes | Losing a node pauses the databases whose sys catalog poller it had for about 5 s | Mass re-reads |

**Freshness.** A change is readable only once every polled tablet of its database has applied past it. The
path adds the heartbeat that reports the pollers' safe times (`heartbeat_interval_ms`, 1 s), the master's
computation with the heartbeats (every 500 ms at most), the heartbeat to the
walsender's tserver (1 s), and for user tablets the catalog safe time's own trip, so the lag is a few seconds
even when no tablet is slow **[inferred]**.

**Nodes.** Adding, draining or removing a node moves its leaders; blacklisting moves all of them at once, and
the database's safe time waits for the slowest new poller. The CDC table's own tablets move like any others,
and its writers retry. A sys catalog poller leaves a blacklisted node within about a second, and a stopped one
after 5 s without heartbeats instead of the 60 s `tserver_unresponsive_timeout_ms`.

### Observability

**Prometheus metrics.** Three groups, each on the server that owns the state:

| What | Where | Entity and metrics | Computed from |
|---|---|---|---|
| A slot | The tserver that hosts the slot's walsender | `cdcsdk` entity, one per slot, with `slot_name`: `cdcsdk_sent_lag_micros`, `cdcsdk_flush_lag`, `cdcsdk_change_event_count`, `cdcsdk_traffic_sent` | The walsender's reports (below) |
| A polled table | The tserver that leads the tablet | `cdc_table_stream` entity, one per (internal stream, tablet), exposed per table: the xCluster source metrics with a `cdc_` prefix (`cdc_async_replication_sent_lag_micros`, `cdc_async_replication_committed_lag_micros`, `cdc_time_since_last_getchanges`, `cdc_last_getchanges_time`, `cdc_last_read_physicaltime`, `cdc_last_read_hybridtime`, `cdc_rpc_payload_bytes_responded`, `cdc_rpc_heartbeats_responded`), and `cdc_wal_read_time`, `cdc_intent_read_time`, `cdc_getchanges_total_processing_latency` | Each GetChanges on the internal stream, and the CDC service's periodic pass (`update_metrics_interval_ms`) |
| A tserver's pollers | Each tserver | Server counters `cdc_table_poller_poll_failure_count`, `cdc_table_poller_apply_failure_count`, `cdc_table_rpc_proxy_count` | The pollers, and GetChanges calls forwarded to the leader |
| A database | The master leader | `cluster` entity `cdc_table:<namespace id>`: `cdc_consumer_safe_time_lag`, `cdc_consumer_safe_time_skew` | The CDC safe time computation in `CdcsdkManager`. The skew is from the CDC safe time to the highest safe time a tserver reports for the stream, which is the minimum over that tserver's pollers: it shows a tserver that is behind, not a single tablet |

The metrics shared with xCluster are computed by the same code as xCluster's, so the two can't drift:
`GetChangesTabletMetrics` and `UpdateGetChangesTabletMetrics` on a tserver, `ComputeSafeTimeLagAndSkew` on
the master, and the poller hooks `CountPollFailure` and `CountApplyFailure`. They differ only in entity and
name. The internal stream has none of the `cdcsdk` tablet metrics of a virtual WAL stream, and a database
with a CDC table and no xCluster replication has none of xCluster's `consumer_safe_time_*`.

The table metrics are per table because an internal stream has every polled table of its database, where
an xCluster stream has one. Prometheus never gets a series per tablet; the per-tablet values are in the
JSON metrics and on the tserver's `/cdc-table` page. An empty GetChanges response counts as caught up
unless the request's `max_commit_time` held it back.

**Slot metrics.** A walsender that reads the CDC table reports to its tserver every
`yb_cdc_table_slot_stats_report_interval_ms` (`ReportCdcTableSlotStats`): the commit time it has sent up
to, and the slot's totals of change events and bytes sent. The tserver writes them into the slot's
cdc_state entry with its own uuid, and publishes the metrics:
- The lags are measured to now: sent lag from the last commit time sent, flush lag from the slot's restart
  time. There is no `cdcsdk_expiry_time_ms`; a slot that is behind by more than the table's retention is
  what it would have shown.
- The tserver named in the entry goes on publishing while the slot has no walsender, from the entry, so
  the lags of a slot nobody reads grow. It stops when a walsender on another tserver reports, which it sees
  on its next periodic pass, or when the slot is dropped. A tserver that restarts picks its slots up from
  the entries once its CDC service has served a GetChanges.
- The totals are over the life of the slot. A walsender's first report gets them back and adds to them,
  and a report never lowers them, so they survive walsender and tserver restarts and a move to another
  tserver. What a walsender sent since its last report is lost if it dies.
- A slot whose client has confirmed everything, with nothing more to send, is moved by its walsender to the
  commit time its reader reads from next, which is at most the CDC safe time (`AdvanceCaughtUpSlot`).
  Otherwise the slot of a database without writes would stay at its last transaction, its lag would grow,
  and it would hold back what is retained for it.

**Web pages.** `/cdc-table` and `/api/v1/cdc-table`:
- On the master leader, per database: the internal stream, the CDC table, the registry version and the
  tserver that polls the sys catalog, the slots with their publications, the polled tables, and the CDC
  and catalog safe times with their lag.
- On a tserver, per database: the registry version, the polled tables, and the two safe times as that
  tserver has them. Per poller: its tablet and tables, state, last poll time, checkpoint, safe time and
  lag, average GetChanges and apply latencies, rows and bytes written, poll and apply failure counts, and
  the last error with its time. A tserver doesn't know the publications, only the tables.

**SQL.** What postgres shows of a slot streamed from the CDC table:

| View | Column | From |
|---|---|---|
| `pg_replication_slots` | `active` | Whether a session holds the slot's advisory lock, which its walsender holds while it streams (`yb_enable_replication_slot_exclusive_lock`; without it, always false). Checked by trying the lock in share mode, and only for a slot with a reported pid: a walsender that starts while the lock is tried fails as if the slot were being streamed, and without a pid there is no walsender to tell from a dead one. The slot has no tablets whose last use could say so. |
| | `active_pid` | The pid in the walsender's last report, which it clears when it exits, while the slot is active. |
| | `wal_status` | `lost` once the slot is invalidated ([Garbage collection](#garbage-collection)), `reserved` until then. The idle expiry of a virtual WAL slot (`cdc_intent_retention_ms`) doesn't apply. |
| | `yb_stream_id` | The internal stream of the database, which is what is polled and retained for the slot. The slot's own stream has only its slot entry. |
| `pg_stat_replication` | `write_lag`, `flush_lag`, `replay_lag` | Now minus the position, which is a commit time. A walsender whose client has confirmed everything sends a keepalive with the commit time its reader has read to, so the positions of a client that confirms keepalives, and with them the lags, follow while nothing commits. |
| `pg_stat_replication_slots` | the counters | Kept with the slot, in its cdc_state entry, from the walsender's reports: postgres keeps them per node, in memory. A walsender starts from them, and a node that isn't streaming the slot shows them. `pg_stat_reset_replication_slot` resets them only on the node of the walsender. |

`yb_cdc_safe_time()` returns the CDC safe time of the current database as this node has it, or NULL while
the database has none.

## Correctness

### Failure model

The design must keep its guarantees through:
- a walsender or its client exiting at any point: an error, a disconnect, or a kill;
- a tserver restart or crash, including the tserver running the walsender;
- a tablet leader change, and a tablet split, of a user tablet or the CDC table;
- a master leader failover, and a deposed master leader still running;
- the sys catalog poller moving, with the old and new pollers both running for a while;
- catalog changes (DDL, publication and replica identity changes) committed while changes are written and read;
- RPCs delivered late: an ack from a dead walsender, a GetChanges from a superseded poller;
- a slot that falls behind, or is abandoned, for any length of time.

Assumed: DocDB writes are atomic and durable; CDCSDK `GetChanges` returns a tablet's changes in commit order,
and every change of the tablet that commits at or below the response's safe time **[inferred]**; and commit
hybrid times order transactions.

### G1. Every change below the CDC safe time is in the table

**Invariant 1.1: a tablet's applied safe time covers only what is written.** `ChangesApplied` moves the safe
time only after the output client's write succeeded, and a tablet's applied safe time never goes down.

**Invariant 1.2: the CDC safe time is a minimum over every tablet that can still add a change.** It is the
minimum over the tablets of the registry and the sys catalog, taken only when reports cover each of them. A
tablet in a report comes with a safe time that is in that report's minimum, so it is a lower bound for the
tablet, and of two reports of a tablet the higher bound is used. A report that doesn't say which tablets it
covers holds every database back. A computed value never replaces a higher one (`UpdateCdcSafeTimesUnlocked`),
and a tserver keeps the higher of what it has and what it gets.

**Invariant 1.3: a table entering a scope as of T is in the registry before the CDC safe time passes T - 1.**
At slot creation the scope's tablets get barriers and registry entries before the slot gets its
`snapshot_time`. On ALTER PUBLICATION the barriers are set inside the DDL, and `ProcessSysCatalogChanges` adds
the tablets before the sys catalog poller gets the response that moves its safe time past T. A table created in
scope gets its barriers with its tablets, and a new master leader maps it from the persisted polled tables.

**Invariant 1.4: a table leaving every scope as of T is polled until the CDC safe time reaches T, and a dropped
or rewritten table's tablets are deleted only after that.** `RemoveStoppedTables`, `GetTimeDoneWithHiddenTable`.

**Invariant 1.5: a split and a master failover skip nothing.** A parent's frozen safe time holds the CDC safe
time below its unread changes; a child starts at the maximum of the reported position and its own and its
ancestors' rows. A new master leader computes no CDC safe time until it has rebuilt the registry, starts from
CDC safe times that were handed out before, and replaced pollers start from their rows: they re-read, never
skip.

**Invariant 1.6: writing a change again is harmless.** The key is computed from the change alone, so a
re-read change lands on the same row with the same contents.

**Argument.** Take a change of a polled tablet that commits at C ≤ the CDC safe time S. The tablet was in the
registry when S was computed (1.3, 1.5), so its applied safe time is at least S ≥ C, and the change is written
(1.1, 1.2). Re-reads after a leader change, split or failover rewrite it in place (1.6). Its tablet isn't
deleted before then (1.4).

Known breaks, each in [limitations](#limitations-and-future-work): rows of a table that joins a polled
colocated tablet are dropped; an insert into a table created and dropped in one transaction is never polled;
a superseded poller can stall a tablet, which stops S rather than losing data; a tablet that expires for the
stream is not handled.

### G2. Exactly-once delivery in commit order

**Invariant 2.1: a window the reader reads is complete.** The reader reads only commit times strictly below a
CDC safe time it fetched before the query's snapshot, so by G1 every change of those commit times is in the
table when it reads.

**Invariant 2.2: a transaction is a commit group, emitted whole.** Every row with one commit time is one
transaction with that LSN, and a batch holds only whole commit groups.

**Invariant 2.3: an ack confirms only what the client flushed.** The restart LSN is the commit time of the last
transaction the client has fully flushed, plus 1.

**Invariant 2.4: a slot's entry never moves back.** The ack's write is conditional: it keeps a stored position
at or ahead of its own, and writes only if the stored position is still the one it read.

**Invariant 2.5: a restart resumes at or below every unconfirmed transaction and skips every confirmed one.**
The walsender resumes at `max(restart_lsn, confirmed_flush, initial record commit time + 1)`, re-reads groups at or
above it, and the decoder skips what is at or below `confirmed_flush`.

**Argument.** Take a transaction X with commit time C. If the client confirmed it, `confirmed_flush` ≥ C
from then on (2.3, 2.4), so no later walsender sends it (2.5). If not, the slot's restart time is ≤ C (2.3,
2.4), so a later walsender reads C again, whole (2.1, 2.2), as long as the table and the catalog history still
hold it: they are kept from the internal restart time, the minimum over slots, which never moves back (G3,
G5). Order follows from reading windows in commit-time order and emitting groups in order.

### G3. Each change is decoded with the catalog as of its commit

**Invariant 3.1: no user tablet is polled past a catalog change the master hasn't applied.** Pollers send the
catalog safe time as `max_commit_time`, and the producer returns nothing that commits after it.

**Invariant 3.2: the reader's pin is at the last watched catalog change at or below every change it decodes.**
It stops before any group past the pin with a watched catalog row or an unknown table, and refreshes at that
commit time. With transactional DDL, a DML is decoded as of its record time through its transaction's intents.

**Invariant 3.3: the history and intents that decoding needs are kept.** The sys catalog poller holds its
checkpoint at the internal restart time, which never moves back, and the sys catalog keeps history from it.

**Invariant 3.4: a change's relation comes from its row, its replica identity from pg_class at the pin.** The
OID written with the change resolves dropped and rewritten tables; a table the change's own transaction dropped
has its identity read just before the commit. The images were written
with the identity in force at the commit time, from a list the master extends before the catalog safe time
passes the ALTER, with history retention decided on the tablet before the ALTER commits.

Known gap: whether the watched set covers every catalog table that decoding reads is open
([open questions](#open-questions)).

### G4. The catalog path never goes back

The sys catalog poller's placement is a liveness matter; two pollers running at once must not break safety.
With a 5 s heartbeat timeout that overlap is not rare.

**Invariant 4.1: catalog changes are applied once, in order.** `ProcessSysCatalogChanges` applies them under
the lock of the database and skips commit times at or below `catalog_time`, so whichever poller is behind has its
copy skipped. Both pollers upsert the same CDC table rows under the same keys.

**Invariant 4.2: the catalog safe time only moves up.** `ProcessSysCatalogChanges` takes the max into
`cdc_table_catalog_safe_times_`, and a response's
safe time exists only after its records were processed.

**Invariant 4.3: the database's CDC safe time doesn't go back.** Both pollers report the sys catalog tablet,
and the master takes the higher of the two, each being a lower bound for it; a computed value never replaces a
higher one, so a lower report stalls the CDC safe time instead of moving it back.

**Invariant 4.4: the sys catalog's cdc_state checkpoint never goes back.** A last-writer-wins write would let
the old poller move it back onto WAL that retention may already have collected, and a poller starting from it
couldn't read on. `UpdateCheckpointAndActiveTime` keeps the stored checkpoint when it is ahead, under a mutex
in the master's CDC service, which serves every GetChanges of that tablet. It holds the mutex until the write is
over, also past the deadline of the call.

At worst the CDC safe time stalls while the old poller lags, until a heartbeat removes it.

### G5. Garbage collection never drops a row a slot can read

**The invariant.** Garbage collection never drops a row with `commit_time >= resume` of any slot of the database, where
resume is the slot's resume point now or after any restart. Compaction drops only rows strictly below the bound
in a replica's metadata, so it is enough that every replica's bound is at or below every slot's
`record_id_commit_time` from then on. A replica's bound is the max of the bounds its leaders wrote to the log,
each the largest bound that leader's tserver received, and it only goes up. That is safe because every bound
the master sends stays safe: slot entries never move back (2.4), and `P` is below any later slot's start. Rows
written again below the bound are never read, and a later compaction drops them.

**A requirement of the file rule.** A CDC table row's write hybrid time is at least its commit time, less
the maximum clock skew **[inferred]**, to be confirmed in code: a poller writes a change after it commits, and
hybrid time propagation carries the commit time to the write. If that fails, a file whose largest write hybrid
time is below `bound - max_clock_skew_usec` could hold a row at or above the bound. The 15-minute
`cdc_table_gc_retention_ms` margin covers it, but tests run with the margin at 0, so a test should assert it.

| Race | Why it is safe |
|---|---|
| Slot creation during GC | The slot starts at `MaxGlobalNow()`, above every bound already sent. Its entry is written under the lock of the database, which the pass that computes the next bound also takes. |
| First slot after the database had none | Activation uses `max(Now(), P + 1)` as the internal restart time. |
| A late ack | The ack's write keeps a stored position that is ahead (2.4), so a slot's entry never moves below a bound computed from it. |
| Master failover | The active bound is in cdc_state, `P` in the sys catalog. A new leader sends nothing until its first pass, then values at or above the old ones. Tservers keep their max meanwhile. |
| Deposed master leader | It can't persist `P`, so it never sends a new `P`. An active bound it computes is a minimum over current slot entries, still safe. |
| Clock skew | An active bound is a commit time from a slot's ack, compared with commit times. `P` and a later slot's start come from the master's hybrid clock. A tserver's skewed clock decides only the commit times of new rows, which are above the CDC safe time that holds the slots back. The file rule allows for skew between a change's commit and its write, by the requirement above. |
| Rows written below the safe time by a lagging poller | A slot acks only what it read, and it reads only below the CDC safe time, which the lagging tablet holds back. So rows still to be written are above every slot's restart time, hence above the bound. Rows written again below the bound are never read. |
| Two leaders of a CDC table tablet | Either may submit a bound op, but only committed ops are applied, and every bound either holds came from the master and is safe. Each replica keeps the max it applied. |
| Remote bootstrap and splits | Remote bootstrap copies the bound with the superblock, and split children inherit it **[inferred]**. A replica with a lower bound, or none, only keeps rows until its next op. |
| A compaction cut off midway | Rows are independent; a partly dropped commit group is below every slot's resume point. |
| A table squatting on the CDC table's name | The drop applies to whichever table the master resolves by name: its tablets' leaders write the bound; the owner check under [access control](#limitations-and-future-work) covers both. |

**Invalidation doesn't drop rows under a reader.** Say a reader's check passes at time V. Its tserver's latest
heartbeat response with a list came from a request sent after V − fence/2, and the slot wasn't in it. So the
leader put the slot in its responses after V − fence/2, it counted the slot out after V + fence/2, and nothing
that the batch read before V had been dropped. The argument uses only elapsed time measured on each node.
- A new master leader doesn't know when an earlier one first told the tservers, so it starts the fence again
  when it starts its registry, and before that it sends neither the list nor a bound.
- A tserver that just started has no CDC safe time, and gets one only in or after a response with the list.
- The fence that counts is the longest the leader sent in its term. Lowering the flag right before a master
  leader change is the one case it doesn't cover: a tserver can still go by the longer fence of the old leader.
- Stale `O` reports are harmless: a report is the commit time of a row that existed, a slot that moved past an
  old `O` no longer matches, and a tablet that hasn't reported can only delay invalidation.

## Safety and operations

What guards the CDC table and its internal streams today, how an administrator recovers them, who may do
what, and what the stack shares with xCluster. All of it was read in code at the stack's tip; nothing here
has a test unless one is named. Every item marked "To fix before release" must be done before the feature
leaves the test flag.

### Guardrails

Nothing guards the table or the internal stream once they exist. The only uses of the table's name in
postgres are the exclusions from publications and xCluster (`yb_is_cdc_table`,
`IsTableEligibleForXClusterReplication`). Naming the table in `CREATE` or `ALTER PUBLICATION` is an error;
`FOR ALL TABLES` leaves it out.

| Action | Who can | What happens |
|---|---|---|
| `DROP TABLE`, `ALTER TABLE ... RENAME`, or `DROP SCHEMA public CASCADE` | The owner, `postgres`, or a superuser | The master keeps the table's id (`cdc_table_id`), and holds the database once the table with that id is gone or renamed (`kHeld`). After a DROP the pollers' writes fail and retry forever, counted only in `cdc_table_poller_apply_failure_count`. Their checkpoints stop, so the source tablets keep their WAL, and the database's CDC safe time stops. Walsenders fail their query and exit **[inferred]**. Slot creation fails while another slot exists, after creating a new empty table, or without `public`. A renamed table matches neither name exclusion, so it can join `FOR ALL TABLES` publications and the internal stream, and the pollers would capture their own writes **[inferred]**. |
| `TRUNCATE`, user `DELETE` | The owner, a superuser, or any role granted the privilege | Changes no slot has read are gone, without an error: the reader reads past the gap. A TRUNCATE that YB runs as a rewrite gets a new DocDB table, which acts as a DROP **[inferred]**. |
| User `INSERT` or `UPDATE` | The same | The rows stream to every slot of the database. The reader checks only the op, the aborted subtransactions, and that the table OID exists. |
| `ALTER TABLE` of the columns | The owner or a superuser | The pollers' writes fail with the old schema version until a leader change reopens the table **[inferred]**; see limitation 13. |
| Drop the table and create another of that name | The same, then any role that can create in `public` | While the database has slots it is held, and the new table is not used. After the last slot is dropped the table is looked up by its name again: `CheckCdcChangesTable` checks it only when a slot is created, the master sends GC bounds to its tablets, and `SetCdcTableGcBound` doesn't check which table a tablet belongs to. Compaction then drops every row whose first range column, read as `commit_time`, is below the bound. In a user table keyed `(hash, int64 ASC, ...)`, that is user data **[inferred: each step read, not run]**. Creating such a table before the first slot has the same effect (limitation 12). |
| `yb-admin delete_change_data_stream` on an internal stream | Anyone who can run yb-admin | Allowed: `GetStreamIfValidForDelete` refuses only an active xCluster stream. Its cdc_state rows are deleted, and the next background pass creates an empty stream, activated at `Now()`. The polled tables, retention, `cdc_table_gc_time` and internal slot entry are lost. Changes between the delete and the new stream are never written, and the slots get no error **[inferred]**. |
| Other stream admin: `UpdateCDCStream`, `SetCDCCheckpoint`, `remove_user_table_from_change_data_stream`, `disable_dynamic_table_addition_on_change_data_stream`, `validate_and_sync_cdc_state_table_entries_on_change_data_stream`, or writing cdc_state directly | Anyone who can run yb-admin or write cdc_state | None checks for an internal stream. `list_cdc_streams` lists the internal streams, with plugin `yb_cdc_table` and no slot name, so tools that list and delete streams see them; `pg_replication_slots` doesn't. |

A database whose table is gone or replaced fails alone: see [One database at a time](#one-database-at-a-time).

**Guardrails to add, all to fix before release:**
1. **Find the table by a mark, and check it on every pass.** Mark the table the master creates and find it by
   the mark (limitation 12). Every refresh checks the table's id and name; check its mark, owner and columns too,
   not only when a slot is created.
2. **Refuse changes to the table in postgres.** Refuse DROP, RENAME, ALTER, TRUNCATE, INSERT, UPDATE and
   DELETE on the table, and a DROP SCHEMA that would cascade to it. A superuser-only override is for the
   recovery workflows below. DROP DATABASE stays allowed.
3. **Check the table in `SetCdcTableGcBound`.** It applies the bound only to a tablet of a table that carries
   the mark.
4. **Protect the internal streams.** DeleteCDCStream, UpdateCDCStream, SetCDCCheckpoint and the yb-admin
   stream commands refuse an internal stream unless forced, and `ListCDCStreams` leaves internal streams out
   unless asked.
5. **Fail one database at a time.** Built in layer 16: see [One database at a time](#one-database-at-a-time).
6. **Never re-create an internal stream silently while its database has slots.** Mark the slots invalidated,
   since changes were lost, with the error a PostgreSQL slot gives when it can't be read. A database without
   slots may get a new stream.
7. **Report a stuck tablet.** `CdcTablePoller::ReportReplicationError` is a no-op. Each tablet's last
   error is kept and shown on the tserver's `/cdc-table` page; report it to the master too
   (limitation 4). `cdc_table_registry_refresh_failures` counts the failed refreshes of all databases
   together.

### Admin recovery

When a bug or an operator damages a database's CDC table or internal stream, an administrator must be able to
repair that database without stopping other databases or xCluster. Today's tools can't:

| Need | Today | Safe? |
|---|---|---|
| Delete or re-create an internal stream | `delete_change_data_stream`, then re-created automatically | No: changes are lost without an error. |
| Drop or re-create the table | SQL DROP; the next slot creation creates a new one | No: the database is held, since the master keeps the old id while there are slots. |
| Reset cdc_state or a checkpoint | `validate_and_sync_cdc_state_table_entries_on_change_data_stream`, or writing cdc_state | No: nothing refuses an internal stream. |
| Force a registry refresh | Only a master leader stepdown | — |
| Drop a slot | `pg_drop_replication_slot`, `DROP_REPLICATION_SLOT` | Yes. The last drop deactivates the internal stream. |
| Turn the feature off for one database | None: `TEST_cdcsdk_enable_cdc_table` is cluster-wide | — |
| Stop garbage collection | `cdc_table_gc_enabled=false`, cluster-wide | Yes: compaction ignores the stored bound. |

**Proposed commands.** A `yb-admin` group backed by master RPCs, for cluster administrators. The names are
proposals:
- `cdc_table_status <database>`. It shows:
  - the internal stream's id and state;
  - the table's id and whether its mark checks out;
  - the polled tables and the registry version;
  - the CDC safe time and its lag;
  - the internal restart time and the GC bound;
  - each slot's position;
  - each tablet in an error state.
- `cdc_table_refresh [<database>]`: run a registry pass now. It replaces a leader stepdown.
- `cdc_table_disable <database>` / `cdc_table_enable <database>`: turn the feature off for one database.
  Disable requires no slots, drops the internal stream, and leaves the table to be dropped.
- `cdc_table_recreate <database>`: requires no slots. It drops the table and its internal stream, creates
  both again, and points the master at the new table id without a failover.

**Workflows.** Each one first runs `cdc_table_status` to see the damage. A lost change can't be produced
again: once a change is in the table, its source tablet releases its WAL and history. So when changes are
lost, the remedy is to re-create the slots and copy the data downstream again.
1. **The table was renamed.** Rename it back. The pollers write by table id, so nothing was lost; walsenders
   resume from their slots **[inferred]**.
2. **The table was dropped.** The pollers' checkpoints stopped at the drop, so their source tablets still
   hold everything after it. Rows in the dropped table that a slot hadn't read are lost.
   - If every slot had confirmed everything up to the drop, run `cdc_table_recreate`. The pollers then
     write again from their checkpoints, and the slots go on **[inferred]**.
   - Otherwise, use workflow 3.
3. **Changes lost or injected** by TRUNCATE, a user DELETE or INSERT, a deleted internal stream, or a poller
   bug:
   1. Record each slot's name, plugin and publication.
   2. Drop the database's slots.
   3. Run `cdc_table_recreate`.
   4. Create the slots again.
   5. Copy the published tables downstream again. A slot's initial snapshot isn't checked yet; see Open
      questions.
4. **A tablet is stuck**, for example with "Failed to get the beforeimage" (limitation 3). A leader
   stepdown of the source tablet recreates its poller. If the history the tablet needs is gone, use
   workflow 3.
5. **Turn the feature off** for a database: drop its slots, then run `cdc_table_disable`. To take it off a
   cluster, or before a rollback, disable every database and then turn the flag off.

Every workflow acts on one database. Guardrail 5 and [xCluster isolation](#xcluster-isolation) keep it from
affecting the others.

### Access control

| Operation | Who can today | Intended |
|---|---|---|
| Create or drop a slot | A superuser or a REPLICATION role (`CheckSlotPermissions`), as in PostgreSQL. The first slot makes the master create the table as `postgres`. | Unchanged. |
| Stream a slot | A walsender connection with REPLICATION. `pg_logical_slot_get_changes` and peek fail: "only supported on a walsender connection". | Unchanged. |
| Read the table | The reader's SPI query runs as the walsender's role, and the table is owned by `postgres` with no GRANT. So a REPLICATION role that isn't a superuser can't stream **[inferred; no test uses such a role]**. A role that is granted SELECT sees every polled table's changes with full images, whatever its own privileges on those tables, and the catalog history (`pg_class`, `pg_attribute`, `pg_type`, `pg_enum`, publications) until garbage collection removes it. | The reader reads as an internal role. No one else may read the table. A slot's output stays limited to its publication, which is what PostgreSQL checks. |
| Change the table | Its owner or a superuser | No one, except through the guardrail 2 override. |
| `yb_use_table_based_cdc` | Superusers (PGC_SUSET); the test flag overrides it | — |
| New RPCs: `SetCdcTableGcBound` (tserver admin), `GetCdcSafeTime` (pg client); new fields in GetChanges, `UpdateAndPersistLSN`, AlterTable and the heartbeat | Any node, as for every internal RPC: TLS between nodes, no per-RPC authorization | Unchanged, plus guardrail 3. |
| Stream admin in yb-admin, and the recovery commands | Anyone who can run yb-admin | Cluster administrators; internal streams only through the recovery commands (guardrail 4). |

### xCluster isolation

xCluster is GA. The requirement: xCluster and the CDC table each work with or without the other, and with the
test flag off nothing in xCluster changes. The stack doesn't meet it yet.

**Changes that reach xCluster with the test flag off:**

| Where | Change | Fix |
|---|---|---|
| `XClusterPoller` | 9 protected virtual hooks; `data_mutex_` protected; `DoPoll`'s lock rewritten (`ACQUIRE_MUTEX_IF_ONLINE_ELSE_RETURN` replaced by a `UniqueLock`, `RETURN_WHEN_OFFLINE` and a term check, so a send can run after the unlock); the output client behind `XClusterOutputClientIf`; `DCHECK(source_client_ \|\| is_stream_paused_)` moved from the constructor to `Init` | Review by the xCluster owners, or a CDC poller that doesn't derive from `XClusterPoller`, sharing an xCluster-neutral base |
| `XClusterConsumer` | Always creates `cdc_state_table_` and registers the four `cdc_table_poller_*` metrics; always calls `AddCdcTableTablets` (a no-op); logs "Given empty xCluster consumer registry" only when the old map wasn't empty | Create and call them only with a registry |
| Inbound group setup | Refuses the group id `cdc_table`, also as `.ALTER`, so an existing group of that name can't be altered | Only with the flag on |
| Interfaces and protos | `TserverXClusterContextIf::GetCdcSafeTime`; heartbeat fields; `XClusterSafeTimePB` field 2, reserved; the RPC layer's `force_local_calls_in_curr_thread` (off by default) | Inert; listed for review |

**Shared at run time with the flag on:**
- **The CDC safe time** shares nothing with xCluster's at run time: the pollers' safe times go to the master
  in the heartbeat, the master computes it in `CdcsdkManager`, and the tserver keeps it in a map of its own.
  A registry still starts an `XClusterConsumer`, with its thread and `xcluster_consumer_*` metrics, on a
  universe without xCluster.
- **The tserver's consumer.** The same maps (`pollers_map_`, `producer_consumer_tablet_map_from_master_`),
  mutexes and `rpc::Rpcs`, and the same stuck-poller detection. `GetPollerStats` leaves the CDC pollers out of
  `/xcluster`; they are on `/cdc-table`. The thread pool and write limiter are the CDC
  table's own. ASH reports a CDC poller's wait as `XCluster_WaitingForGetChanges`.
- **gflags.** These xCluster flags also tune the pollers:
  - `async_replication_polling_delay_ms`, `async_replication_idle_delay_ms`, `async_replication_max_idle_wait`;
  - `replication_failure_delay_exponent`;
  - `cdc_read_rpc_timeout_ms`;
  - `enable_xcluster_stat_collection`;
  - `xcluster_poller_task_delay_considered_stuck_secs`.

  CDC pollers ignore `cdc_consumer_use_proxy_forwarding` and always forward through a proxy.
- **The source side.** Local and remote GetChanges share `get_changes_rpc_sem_`; when it's full, both get
  `LEADER_NOT_READY`. The internal streams have their own cdc_state rows, but they hold WAL and intents on
  tablets that are also xCluster sources, as any CDCSDK stream does. `IsNamespacePartOfCDCSDK` is true for
  every database, which with `ysql_cdcsdk_enable_old_namespace_streams` turns off skipping intents
  **[inferred]**.
- **Eligibility.** `IsTableEligibleForXClusterReplication` leaves the CDC table out only while the flag is on.
  With the flag off, an existing CDC table becomes eligible.

**Topologies.**
- **Slot on an xCluster source:** supported. The two share the source tablets and the GetChanges semaphore.
- **Automatic mode:** the source's `CREATE TABLE` of the CDC table replays on the target, which gets an empty
  table of its own.
- **Slot on a target:** fails (limitations 14 and 15).
- **Failover [inferred, untested]:** the new primary has the replicated empty table, and its first slot reuses
  it: `IF NOT EXISTS` does nothing, and the column check passes. Slots and internal streams aren't replicated,
  so consumers create their slots again and copy their data again.
- **Switchover [inferred, untested]:** the old source keeps its slots and pollers as it becomes a target. That
  is the `Corruption` case.
  Refuse a switchover while the source has slots, or drop them first.

**Steps to zero impact, all to fix before release:**
1. Give the CDC table its own consumer, poller base and thread on the tserver, or have the xCluster owners
   accept the hooks in `XClusterPoller`.
2. Done in layer 15: the CDC safe time is computed by `CdcsdkManager` from heartbeat reports, apart from
   xCluster's safe time service and table.
3. Create the CDC objects only with the flag on: `cdc_state_table_`, the metrics, the reserved group check.
4. Done in layer 13: the call's deadline bounds the GetChanges checkpoint write only for a CDC table poller.
5. Give the pollers their own gflags, with the xCluster flags' defaults, and their own ASH wait code.
6. Leave the CDC table out of xCluster by its mark, not by the flag.
7. Refuse a switchover from a source with slots, and test failover and switchover with slots.
8. Leave internal streams out of `ListCDCStreams` (guardrail 4).

## Alternatives considered

**Keeping the virtual WAL.** Each tablet keeps WAL and history from the slowest slot, and every slot reads every
tablet. The CDC table costs a second write of every change; in exchange, tablets release storage at their own
pace and slots share one copy.

**How the master learns the pollers' safe times.**

| Option | Why not |
|---|---|
| A row per poller in `system.xcluster_safe_time`, computed by xCluster's safe time service (layer 2 before layer 15) | Every poller writes a row every second into a one-tablet system table, and the master reads the whole table every second, so the CDC safe time depends on that tablet. It shares xCluster's service: a CDC failure stopped xCluster's safe time, and a CDC-only universe got the xCluster table. |
| Each tserver reports a minimum and a hash of its tablets, the master compares the hashes with the registry | No extra state, but a hash match of two different sets is possible (2^-64 per mismatch with 64 bits), and then a tablet is silently left out. |
| Derive which tablets each tserver leads from the heartbeat's tablet reports | The master records a tablet's leader from any replica's report, so it can believe a tserver leads a tablet before that tserver's poller, and its safe time, exist. |
| Report the tablets with every heartbeat | Exact, but sends every leader's tablet ids every second. Layer 15 sends them only when they change, numbered, until acked. |

**JSON images.** Converting each image to jsonb in the poller cost more than serialized protobuf, which costs
the poller under 2% of tserver CPU with 8 writers. Protobuf images aren't readable from SQL.

**Detecting publication changes in the poller.** A sys catalog poller that saw a publication change and asked
the master over RPC would block on the master and have to deal with two pollers. The hook in the master's
GetChanges applies the change before the poller can move its safe time past it.

**The slot's recorded replica identities.** The images follow the table's identity at commit, not the slot's,
and two slots created around an ALTER disagreed. The reader reads pg_class at its pin.

**Mapping a relfilenode to its table in the reader.** Through the DocDB descriptor it fails once the tablets go;
through pg_class at the pin it fails when the drop or rewrite is in the change's own transaction. The writer
stores the OID instead, while the table still exists.

**Placing the sys catalog poller on the live tserver with the smallest UUID.** That followed neither blacklists
nor read-replica placement, a stopped tserver kept it until marked UNRESPONSIVE (60 s), and every new tserver
with a smaller UUID took it over. The sticky, heartbeat-based choice moves it once, in about 5 s.

**Where garbage collection runs.** Compaction drops rows on every replica, so the choice is who writes the
bound, and whether rows are deleted instead:

| Option | Why not |
|---|---|
| The tablet leader's tserver submitting the op itself, from bounds the heartbeat brings every tserver, as `SetAllInitialCDCSDKRetentionBarriers` does | Built first and replaced: it needs a heartbeat field to every tserver, a thread on each, and per-tablet state for when to write. The master already knows the tablets and the bound, and its tablet tasks follow leaders and retry. |
| The master's CDC background task, deleting rows | Every database's GC I/O through one process, in the same pass whose catalog safe time gates every user tablet. |
| The sys catalog poller's tserver, deleting rows | Adds to what the CDC safe time of a database waits on. |
| One tserver per database, named by the master, deleting rows | Needs the placement, heartbeat and stickiness rules of the sys catalog pollers again, and reads one database's table remotely from one node. |
| A YSQL background worker per database running `DELETE` | Needs per-database workers, their own failover and an election, and deletes transactionally through postgres. |

**How garbage collection drops rows.** Compaction drops rows below a bound written to the WAL: it reads and
writes nothing per row, and costs a new ChangeMetadata field and changes to shared DocDB compaction code.

| Option | Why not |
|---|---|
| Per-row `PGSQL_DELETE`s by the tablet leader | A key read and a Raft-replicated tombstone per row, on top of the row's two writes, and the space comes back only when a compaction merges the row and its tombstone anyway. Rows written again below the bound need periodic full scans. |
| TTL on `commit_time` | Drops by age, and a slot can be any age. YSQL tables take no TTL, and `PgsqlWriteRequestPB` has no per-row TTL. Slot invalidation caps how far a slot holds the table, and stops the slot before dropping its rows. |
| SQL `DELETE ... WHERE bucket_id IN (...) AND commit_time < $1` | A multi-row transactional delete through postgres, batched by commit-time windows since `DELETE` has no `LIMIT`, with a connection per database, and still a tombstone per row. |
| A DocDB range tombstone per bucket | Each row is its own DocDB document, and DocDB has no range tombstone; it is a storage-format change. |
| Per-period tables, collected by `DROP TABLE` | Frees space at once, but needs the switch-over of the table at a commit time, which belongs with the schema-evolution work. |
| `TRUNCATE` when the last slot is dropped | It can give the table new storage, which pollers that opened it and the master that finds it by name don't follow **[inferred]**, and it races with a slot being created. Dropping rows below `P` does the same job. |

## Compatibility

- **Enabling.** Everything is behind `TEST_cdcsdk_enable_cdc_table`, read live and visible to postgres
  through `YBCGetGFlags`. It blocks the virtual WAL except for the LISTEN/NOTIFY slot. xCluster runs beside
  it, and refuses a replication group named `cdc_table`, which the pollers use; the two aren't isolated yet
  ([xCluster isolation](#xcluster-isolation)). Its help text still
  says the walsender can't consume slots. The GUC `yb_use_table_based_cdc` errors without the flag.
- **Upgrade.** No AutoFlag gates the feature. It adds fields to the heartbeat (among them
  `cdc_table_catalog_safe_times`, `cdc_table_safe_time_report`), the GetChanges request, the stream's sys
  catalog entry (`cdc_table_*`, among them `cdc_table_safe_time`), the table's metadata (`cdc_history_retention_required`,
  `cdc_history_retention_decision_time`) and the change-metadata Raft operation. **[inferred]** In a
  mixed-version cluster, a follower on the old version drops the retention decision; if it becomes leader, the
  history before images need can be compacted away. `UpdateAndPersistLSN.table_based` goes to the walsender's
  own tserver, which runs its version **[inferred]**; an older tserver fails the call, as it looks for a
  virtual WAL session.
- **Garbage collection upgrade.** A master without garbage collection sends no bound, and only keeps rows. A
  tserver without `SetCdcTableGcBound` fails the RPC, and the task retries until it gives up **[inferred]**. A
  master that doesn't know `cdc_table_gc_time` collects nothing for an inactive database and activates with
  `Now()`, still after `P`. The bound adds `cdc_table_gc_bound` to the ChangeMetadata op and the tablet metadata.
  An older replica drops the unknown field and sees an op with no change, and `ChangeMetadataOperation::Apply`
  fails such an op with `InvalidArgument` ("Wrong number of operations"), so it can't apply a replicated op. The
  master must send the bound only behind an AutoFlag. **To fix before release:**
  today garbage collection, like the rest of the stack, sits behind `TEST_cdcsdk_enable_cdc_table` with no
  AutoFlag.
- **Slot invalidation upgrade.** A tserver that doesn't know the fence wouldn't stop its readers, and an older
  master leader would take an invalidated slot for a valid one. So no slot is invalidated, and `InvalidateSlots`
  fails, until the AutoFlag `enable_cdc_table_slot_invalidation` (`kLocalPersisted`) is promoted at the end of the
  upgrade. The heartbeat fields are ignored by older nodes. Until the promotion a rollback finds none of the new
  sys catalog fields; after it, a rollback isn't possible, as for any `kLocalPersisted` flag.
- **On-disk formats.** The serialized images and the table's schema must stay readable by later versions.
- **Rollback** to a version without the feature leaves the table, the internal streams and their cdc_state rows,
  with nothing to remove them. Collected rows are gone, but no slot can read them. Once a garbage collection
  bound has been sent, a rollback isn't safe: the older version ignores the bound in the tablet metadata, but
  the op that raised it can still be in the WAL. Replaying it at startup fails as above, and since every replica
  has the op, the tablet can fail on all of them **[inferred]**. So the AutoFlag that gates the bound must be one
  that can't be rolled back once promoted.
- **Unreleased.** Nothing has been released, so there is no migration: each change to the table's schema so far
  needs the table created again.

### Configuration

| Name | Default | Kind | Layer | What |
|---|---|---|---|---|
| `TEST_cdcsdk_enable_cdc_table` | false | test gflag | 1 | Enables everything here. |
| `cdc_table_poller_thread_pool_size` | 0 | tserver, non-runtime | 1 | Threads of the CDC table pollers' own pool; 0 is the number of CPUs. |
| `cdc_table_poller_max_write_rate_mbps` | 100 | tserver, runtime | 1 | Rate limit of the pollers' writes to the CDC table, per tserver. |
| `TEST_cdc_table_output_client_fail_writes` | false | tserver, test | 1 | Fails every write to the CDC table. |
| `TEST_cdc_table_output_client_fail_commit_once_tablet` | "" | tserver, test | 1 | Fails once the first write of that tablet that commits a transaction begun in an earlier write. |
| `TEST_cdcsdk_skip_cdc_table_registry_refresh` | false | master, test | 2 | Skips the registry refresh in the CDC background task. |
| `cdc_table_sys_catalog_poller_heartbeat_timeout_ms` | 5000 | master, runtime | 3 | Heartbeat age after which a sys catalog poller moves; a candidate needs half that. |
| `cdc_table_sys_catalog_poller_request_timeout_ms` | 120000 | master, runtime | 16 | Time without a GetChanges after which a sys catalog poller moves off a tserver that heartbeats. Has to be longer than a poller's longest retry delay (`replication_failure_delay_exponent`). |
| `TEST_cdcsdk_fail_cdc_table_refresh_of_database` | 0 | master, test | 16 | Fails the refresh of the database with this OID. |
| `cdc_table_poller_slot_restart_time_read_interval_ms` | 1000 | tserver, runtime | 6 | How often the sys catalog poller reads the internal slot entry's restart time. |
| `TEST_cdc_table_poller_retain_sys_catalog_at_slot_restart` | true | tserver, test | 6 | Hold the sys catalog checkpoint at that restart time. |
| GUC `yb_use_table_based_cdc` | off | PGC_SUSET | 7 | Read the slot from the CDC table. Errors without the test flag, and with it every walsender reads the table anyway. |
| GUC `yb_test_cdc_table_reader_batch_rows` | 0 | PGC_SUSET, test | 7 | Rows per reader query; 0 is the default 100,000. |
| `cdc_table_poller_local_get_changes` | true | tserver, runtime | 13 | In-process GetChanges in the poller's thread. Off: `GetChangesRpc`. |
| `cdc_table_poller_skip_empty_apply` | true | tserver, runtime | 13 | Skip the output client for a response with nothing to write. |
| GUC `yb_walsender_records_per_flush` | 1 | PGC_USERSET, 1–100000 | 14 | Records sent between flushes, for any walsender. |
| `cdc_table_safe_time_persist_interval_secs` | 30 | master, runtime | 15 | How often the master leader persists the CDC safe times; a new leader starts up to this far behind. |
| GUC `yb_cdc_table_slot_stats_report_interval_ms` | 15000 | PGC_SIGHUP | — | How often a walsender reports its slot's statistics to its tserver ([Observability](#observability)). |

Server counters: `cdc_table_poller_poll_failure_count` and `cdc_table_poller_apply_failure_count` (layer 1),
`cdc_table_poller_local_get_changes` and `cdc_table_poller_skipped_applies` (layer 13).
Master cluster counter: `cdc_table_registry_refresh_failures` (layer 16). The other metrics
are in [Observability](#observability).

Garbage collection (layer 9) and slot invalidation (layer 17):

| Name | Default | Kind | What |
|---|---|---|---|
| `cdc_table_gc_enabled` | true | master and tserver, runtime | Off on the master: it sends no bound. Off on a tserver: its compactions drop nothing for the bound. |
| `cdc_table_gc_interval_ms` | 120000 | master, runtime | How far a CDC table's bound must rise before the master sends it to the table's tablets again; each send is a Raft op per tablet. |
| `cdc_table_gc_retention_ms` | 900000 | master, runtime | Subtracted from the bound before it is sent. Tests that count rows set it to 0. |
| `cdc_table_max_slot_retention_secs` | 604800 | master, runtime | How long a slot may have a change to read before it is invalidated; 0 means never. |
| `cdc_table_slot_invalidation_fence_ms` | 60000 | master, runtime | Time between telling the tservers that a slot is invalidated and dropping it from the bound. Walsenders stop reading CDC tables on a tserver without a heartbeat response for half of it. |
| `cdc_table_unread_scan_interval_ms` | 60000 | tserver, runtime | How often a tserver looks for the oldest unread change, in databases whose restart time is past the cap. |
| `enable_cdc_table_slot_invalidation` | false, promoted to true | master, AutoFlag `kLocalPersisted` | No slot is invalidated while it is off. |
| `TEST_cdc_table_gc_bound_offset_ms` | 0 | master, test | Added to the bound, to show the negative tests catch a bound that is too high. |

Existing settings that shape behaviour: `yb_enable_replication_slot_transactional_ddl`,
`ysql_yb_ddl_transaction_block_enabled`, `enable_object_locking_for_table_locks` (all three required by the
walsender), `cdc_enable_consistent_records` (required by the pollers), `cdc_read_rpc_timeout_ms`,
`cdc_write_rpc_timeout_ms`, `async_replication_polling_delay_ms`, `async_replication_idle_delay_ms`,
`async_replication_max_idle_wait`, `replication_failure_delay_exponent`,
`heartbeat_interval_ms`, `catalog_manager_cdc_bg_task_wait_ms`, `cdc_state_checkpoint_update_interval_ms`,
`cdcsdk_table_processing_limit_per_run`, `cdc_intent_retention_ms`.

## Testing strategy

The tests are C++ integration tests in `integration-tests/cdcsdk_cdc_table_*-test.cc`, one file per layer (see
the [plan](#appendix-implementation-plan)), on a MiniCluster, plus `xcluster/xcluster_cdc_table-test.cc`,
`master/cdc_table_safe_time_tracker-test.cc`, `master/cdc_table_sys_catalog_pollers-test.cc`,
`tserver/cdc_table_poller-test.cc`, and the RPC and DocDB unit tests. Walsender tests run `pg_recvlogical` with test_decoding or pgoutput and
check the output against an exactly-once oracle: every row once, whole transactions, one transaction per
commit time, commit order, and nothing at or below the `confirmed_flush` the connection started from. A chaos
test (`WalsenderExactlyOnceUnderChaos`) shuffles tserver restarts, master restarts, splits, ADD COLUMN and
client kills, for 60 s by default; `YB_CDC_TABLE_CHAOS_SECS` sets a longer run.

Each layer of the [implementation plan](#appendix-implementation-plan) brings the tests for its own contract,
and they must pass at that layer ([Results](#results) says what has run). Layers 1–4 and 6 test without a walsender, by reading the table, master
state and cdc_state.

The table names each file by its part after `cdcsdk_cdc_table_`, with its layer: `scope` (3) is
`integration-tests/cdcsdk_cdc_table_scope-test.cc`, of layer 3.

| Guarantee | Tests | Gaps |
|---|---|---|
| G1 completeness | `write_path` (1): `TabletSplit*`, `TransactionAcrossTabletSplit`. `safe_time` (2): `SafeTime*`, `SafeTimeHeldByLaggingTablet`. `scope` (3): `SafeTimeHeldUntil*`, `PublicationAddTable*`, `PublicationChangesSeenLate`, `AllTablesPublicationCreateTable`, `SlotCreationUnderLoad`, `*IsDeletedOnceRead`, `ChangesReadAgainKeepTheirKeys`. `system` (11): `TableCreatedBeforeMasterFailover*`, `Drain*SurvivesMasterFailover`, `IdleTablesDoNotHoldTheSafeTime` | A tablet without a leader long enough to expire; a poison record |
| G2 exactly-once, order | `slot` (6): `StaleAckDoesNotMoveSlotBack`, `ConfirmedFlushNeverMovesBack`, `AckRetriedWhenEntryChanges`. `reader` (7): `WalsenderHoldsAtSafeTimeWhileTabletLags`, `WalsenderStreamsWholeTransactionsAcrossBatches`, `WalsenderResendsUnconfirmedTransactionAfterClientCrash`, `WalsenderIsInPgStatReplication`. `system` (11): `WalsenderExactlyOnceAcrossClientKills`, `WalsenderExactlyOnceAcrossTserverRestarts`, `WalsenderResumesAcrossPostgresTserverRestart`, `WalsenderExactlyOnceAcrossSplitAndClientRestart`, `DISABLED_WalsenderReadsAgainOnReadRestart`, chaos | A one-hour chaos soak |
| G3 catalog at commit | `scope` (3): `ReplicaIdentityChanges*`, `HistoryKeptForReplicaIdentity`. `reader` (7): `WalsenderStreamsMoreColumnTypes`, `WalsenderStreamsTransactionsWithSavepoints`, `ReplicaIdentityIsTheTables`, `CDCSDKCdcTableDdlModeMixTest.WalsenderRefusesMode`. `reader_publication` (8): `WalsenderStreamsNewTable`, `WalsenderStreamsDroppedTable`, `WalsenderPgoutput*`. `reader_ddl` (8): `CDCSDKCdcTableDdlInTransactionTest.*` (both plugins), `CDCSDKCdcTableReaderDdlWalsenderTest`, `CDCSDKCdcTableChangeBeforeTableReplacedTest.*`, `WalsenderStreamsTableRewrite`, `WalsenderStreamsTableDeletedBeforeRead`, `WalsenderStreamsAcrossOtherCatalogChanges`, `ReplicaIdentityKeptAcrossRewrite`, `SysCatalogRetainedForSlotOfEmptyPublication`. `system` (11): `CDCSDKCdcTableDdlInTransactionTest.ResendsUnconfirmedTransactionWithDdl` | Other catalog tables outside the watched set |
| G4 catalog path | `scope` (3): `SysCatalogPollerLeavesBlacklistedTserver`, `SysCatalogPollerNotOnReadReplica`, `SysCatalogPollerLeavesTserverWithoutHeartbeats`, `OverlappingSysCatalogPollers`, `SysCatalogCheckpointDoesNotGoBack`. `system` (11): `SysCatalogPollerLeavesBlacklistedAndSilentTservers` | Adding or removing a node with a walsender streaming |
| G5 garbage collection | `gc` (9), each run once: `GcKeepsRowsOfSlowestSlot`, `BoundTooHighDeletesRowsASlotNeeds` (the negative, with `TEST_cdc_table_gc_bound_offset_ms`), `UserTableOfTheSameNameKept` (a table of the same name in another schema), `GcAfterLastSlotDropped`, `FilesBelowBoundGoAtNextCompaction` (compaction trigger 2, history retention 0), `GcBoundSurvivesRestart`, `GcDisabled`. DocDB unit tests (9) in `compaction_file_filter-test` and `docdb-test` for both drop rules. `slot_invalidation` (17): `SlotInvalidatedWhenBehind`, `IdleSlotNotInvalidated`, `QuietSlotOfBusyDatabaseKeepsUp`, `StreamingSlotStopsBeforeGc`, `ReadsStopWithoutHeartbeats`, `InvalidatedSlotCanOnlyBeDropped`, `InvalidationAcrossMasterFailover`, `AllSlotsOfDatabaseInvalidated` | `GcKeepsRowsAcrossWalsenderRestart`, `GcFollowsAcks`, `SlotCreatedDuringGc`, `GcAcrossMasterFailover`, `GcAcrossCdcTableLeaderChanges`, `GcBoundSurvivesRemoteBootstrap`, `RowsWrittenAgainBelowBoundGoAtCompaction`, `DroppedTableRowsCollectedAfterSlotPassesDrop`, `GcWithTransactionalDdl`, a check that each row's write hybrid time is at least its commit time less the maximum clock skew |
| Safety and isolation | `isolation` (16): `RefreshOfOneDatabaseFails`, `NewMasterLeaderWhileRefreshFails`, `CdcTableOfOneDatabaseIsReplaced`, `DropLastSlot*`, `OneDatabaseIsLocked`, `SysCatalogPollerMovesWhenItsRequestsStop`; unit test `cdc_table_sys_catalog_pollers-test` (16) | DDL and DML on the CDC table refused; deleting an internal stream refused; a REPLICATION role that isn't a superuser streams; failover and switchover with slots; each [recovery workflow](#admin-recovery) |
| Flags and scale | `system` (11): `CDCSDKCdcTablePollerFlagTest` (the sys catalog poller's two flags), `ManySlotsStreamUnderLoad` (12 slots). `poller` (13): `CDCSDKCdcTablePollerTest`, `CDCSDKCdcTablePollerFlagOffTest`. `poller_system` (13): `CDCSDKCdcTablePollerPerformanceFlagTest`. `reader_performance` (14): `WalsenderStreamsWithUseTableBasedCdc`, `WalsenderStreamsWithoutObjectLocks`, `WalsenderBatchesOutput`. `scope` (3) and `system` (11): `*UnderLoad` | Throughput and lag over many tablets; CDC table size over time; a debug-build run |

Disabled tests, each a known gap:
- `CDCSDKCdcTableScopeTest.DISABLED_ChangesReadAgainFromSupersededPosition` (3): the tablet stalls.
- `CDCSDKCdcTableScopeTest.DISABLED_RowsWrittenRightAfterPartitionIsCreatedOrAttached` (3): rows written
  before the master applies the `pg_class` change are lost.
- `CDCSDKCdcTableWalsenderTest.DISABLED_WalsenderStreamsTableJoiningPolledColocatedTablet` (11): the joining
  table's rows are dropped.
- `CDCSDKCdcTableWalsenderTest.DISABLED_SlotInColocatedDatabase` (11): not run; the CDC table is created with
  `colocation = false`, and `CDCSDKCdcTableTest.ColocatedDatabase` (1) covers the write path.
- `CDCSDKCdcTableWalsenderTest.DISABLED_WalsenderReadsAgainOnReadRestart` (11): no restart reaches the reader.
- `XClusterCdcTableTest.DISABLED_TargetWithSlotOnReplicatedDatabase`,
  `XClusterCdcTableAutomaticModeTest.DISABLED_TargetWithSlot` (1): `Corruption` on a target; an
  automatic-mode target refuses the DDL.

Where a test asserts today's output rather than PostgreSQL's, it says so in a comment: rewrite copies,
pgoutput RELATION timing, and a table created and dropped in one transaction.

### Results

**At the top of the stack**, layer 17 on master `794c2d9c47f`, 2026-12-28, one release run on Linux (x86-64).
778 of 778 C++ tests passed in 32 programs. The reader and write path programs first failed when the shared test
machine ran out of threads, and then passed a full rerun. The two Java programs of layer 8 ran before the stack was
rebased, on master `572b8758b0a`: 168 of 168 passed, with 5 skipped.
The layers below the top weren't built or run on their own on this base.

| Layer | Programs, passed / run |
|---|---|
| 0, 12 | `xcluster-test` 99 / 99, `xcluster_ysql-test` 83 / 83, `xcluster_db_scoped-test` 51 / 51, `xcluster_failover-test` 11 / 11, `xcluster_consistency-test` 4 / 4, `xcluster_consumer_replication_error-test` 1 / 1 |
| 1 | `cdcsdk_cdc_table_write_path-test` 22 / 22, `xcluster_cdc_table-test` 5 / 5 |
| 2 | `cdcsdk_cdc_table_safe_time-test` 11 / 11, `xcluster_safe_time_service-test` 6 / 6 |
| 3 | `cdcsdk_cdc_table_scope-test` 98 / 98 |
| 4 | `rpc-test` 67 / 67 |
| 6 | `cdcsdk_cdc_table_slot-test` 10 / 10, `cdc_table_poller-test` 2 / 2 |
| 7 | `cdcsdk_cdc_table_reader-test` 26 / 26, `pg_global_views-test` 30 / 30, `PgLibPqTest.PgStatReplicationWithoutCdcStateTable` 1 / 1 |
| 8 | `cdcsdk_cdc_table_reader_publication-test` 9 / 9, `cdcsdk_cdc_table_reader_ddl-test` 45 / 45; Java, on the older base, `TestPgReplicationSlot` 108 / 108 (5 skipped), `TestPgReplicationSlotWithTxnDdl` 60 / 60 |
| 9 | `cdcsdk_cdc_table_gc-test` 7 / 7, `compaction_file_filter-test` 18 / 18, `docdb-test` 38 / 38 |
| 11 | `cdcsdk_cdc_table_system-test` 29 / 29 |
| 13 | `cdcsdk_cdc_table_poller-test` 8 / 8, `cdcsdk_cdc_table_poller_system-test` 3 / 3 |
| 14 | `cdcsdk_cdc_table_reader_performance-test` 3 / 3 |
| 15 | `cdc_table_safe_time_tracker-test` 11 / 11 |
| 16 | `cdcsdk_cdc_table_isolation-test` 7 / 7, `cdc_table_sys_catalog_pollers-test` 7 / 7 |
| 17 | `cdcsdk_cdc_table_slot_invalidation-test` 8 / 8 |
| Existing CDC tests | `cdc_service-int-test` 33 / 33, `cdcsdk_publication_scoped_stream-test` 25 / 25 |

**Layer by layer**, on an older base and before layers 15–17 and the later review fixes: each layer was built and
run with its own tests on a release build on macOS (arm64), 2026-12-16 to 12-17.
Layers 9 and 11–14 were run again on 12-17 with garbage collection in layer 9, and their rows are from that
run. In
every column, a failure is one of: a test bug, since fixed in the layer that added the test; a test killed when
the machine slept; a test that passed but whose runner exited with an error; or master's dropped-table race.
None is a product failure. The counts leave out disabled tests, which these runs didn't run. Failing tests
were rerun alone on layer 14 with the test fixes in, and all passed.

| # | C++ passed / run | Failures, their causes, and the rerun on layer 14 | Java |
|---|---|---|---|
| 1 | 25 / 26 | `XClusterCdcTableAutomaticModeTest.SourceWithSlot`: the fixture expected no bootstrap, which automatic mode always needs. Fixed; passes on layers 1 and 14 | — |
| 2 | 23 / 23 | — | — |
| 3 | 97 / 97 | — | — |
| 4 | 64 / 64 | — | — |
| 6 | 12 / 12 | `SysCatalogCheckpointDoesNotGoBack` is in the scope test file, which wasn't run at layer 6; passes | — |
| 7 | 24 / 24 | — | `TestPgReplicationSlot` passed; `TestPgReplicationSlotWithTxnDdl` 55 / 55 |
| 8 | 165 / 168 | 3 calls of `WaitForSysCatalogBarrierUpdate`, which waited for a loop the master doesn't run. Fixed; pass on layers 8 and 14 | `TestPgReplicationSlot` passed; `TestPgReplicationSlotWithTxnDdl` 54 / 55: `createTableThenRewriteInsideTransactionForAllTables` hangs on some runs, on master's dropped-table race (limitation 14): alone 5 times with #39797, 3 hangs and 2 passes |
| 9 | 72 / 72 | — | — |
| 11 | 649 / 650, with the GC and DocDB tests of layer 9 | `SysCatalogPollerLeavesBlacklistedAndSilentTservers`: two tables created while a tserver was blacklisted had two replicas, and the test stopped a tserver before the third was added, so their tablets had no leader. Fixed to wait for three voters, which takes 8–9 s; on layer 14 it passes 5 of 5 alone, and once more with retention 0 | — |
| 12 | 76 / 76 | — | — |
| 13 | 37 / 37 with the poller flags on, 37 / 37 off | — | — |
| 14 | 27 / 27 | — | — |

Layer 11's 29 system tests were also run once with `--cdc_table_gc_retention_ms=0`: 28 passed, and the 29th
was the same blacklist failure. No test lost a row. The master sent bounds, but no log shows a whole file
deleted: these tests don't reach the 5 files that make a compaction. So the run shows that bounds at the
slowest slot break nothing, not that rows below them go; layer 9's tests show that.

The disabled tests, run once each: `DISABLED_RowsWrittenRightAfterPartitionIsCreatedOrAttached` (3) lost
partition p2's rows, as expected; it passes on some runs. `DISABLED_TargetWithSlotOnReplicatedDatabase` (1)
failed as expected. `DISABLED_TargetWithSlot` (1), rerun with the fixture
fixed, fails where its comment says: the target refuses the DDL that creates the CDC table (limitation 15).

## Limitations and future work

1. **An abandoned slot keeps its database's table for 7 days** (`cdc_table_max_slot_retention_secs`), whatever
   its size: invalidation goes by age only. With 0 the table grows without a limit, and the 256-tablet ceiling
   makes each tablet's growth unbounded.
2. **Colocation.** Rows of a table created in, or added to, a colocated tablet that is already polled are
   dropped until the poller is recreated: `CdcTableOutputClient` filters by the table list it started with
   (TODO in `AddWrites`). A colocated table that leaves the scope leaves its flag to keep history on the shared
   tablet. That costs a little space: history is kept only up to the poller's position.
3. **A superseded poller can stall a tablet for good.** A GetChanges still in flight from a superseded poller
   can move the tablet's cdc_state row back; a local call runs in the poller's thread until its handler
   returns, and nothing cancels it **[inferred]**. After compaction the next poller fails every GetChanges
   with "Failed to get the beforeimage", and that tablet's safe time stops every slot of the database. The sys
   catalog's row is protected; user tablets aren't.
4. **A stuck tablet raises no error, and can expire.** A poller's errors reach the log, two server
   counters, and the tserver's `/cdc-table` page, which names the tablet and its last error
   ([Observability](#observability)); `CdcTablePoller::ReportReplicationError` is a no-op, so nothing
   reaches the master. An unidentifiable record fails the whole apply, retried with back-off and no escape **[inferred]**.
   A tablet not polled for `cdc_intent_retention_ms` (8 h) expires for the stream, and expired tables aren't
   handled, a path to losing changes **[inferred]**.
5. **New tables stall every slot.** The master adds 2 tables per second to the stream; until then, their
   tablets hold the CDC safe time **[inferred]**. Creating N tables also costs N scope re-reads of up to N tables
   **[inferred]**, inside the sys catalog's GetChanges, and the whole registry goes to every tserver on each
   change.
6. **Transactional DDL only.** The walsender refuses to stream without transactional DDL, table-level locks
   and transactional DDL replication; the release default has replication transactional DDL off
   **[inferred]**.
7. **Differences from PostgreSQL's output.**
   - A rewrite's copied rows stream as INSERTs; PostgreSQL streams nothing for them, and a PostgreSQL
     subscriber fails on them with duplicate keys. The CDC service path does the same. Kept for now: the YSQL
     subscriber (a separate project) is to handle the duplicates, and the tests assert this output.
   - An insert into a table created and dropped in one transaction is lost: the master polls a table only if
     the catalog has it as of a catalog commit time (`UpdatePolledTablesAsOf`).
   - pgoutput sends extra RELATIONs with the same schema, and none after a DDL transaction when the schema
     equals the last one sent; every change with a new schema had its RELATION.
   - Before images of rows written before ADD COLUMN omit the new column, where PostgreSQL prints null.
8. **A stuck sys catalog poller.** On a tserver that hangs while it heartbeats, it keeps the CDC safe times of its
   databases for `cdc_table_sys_catalog_poller_request_timeout_ms` (2 min). One that asks and gets nowhere isn't
   moved.
9. **Reader limits.** A commit group over 100,000 rows is read in one query; 21 restart-read errors in a row stop
   the walsender. A walsender started with the `hash_range` option is refused: the reader doesn't filter by hash
   range.
10. **Untested paths.** Nothing here has run in a debug build. Creating a table with a CDC-retained dropped
    table's relfilenode hangs 60 s before failing **[inferred]**.
11. **Upgrade and rollback** need an AutoFlag, the retention decision handled in a mixed-version cluster, and a
    way to remove what a rollback leaves ([Compatibility](#compatibility)).
12. **Access control.**
    - The reader queries the table through SPI as the walsender's own role **[inferred: SPI checks privileges
      as usual]**, so a replication role that isn't a superuser needs SELECT on the table, which exposes every
      table's changes. Read it as an internal user instead, and check access against the publication's tables.
    - A role that can create in `public` can create `pg_yb_cdc_changes` first, with the CDC table's columns and
      key **[inferred]**: the creation does nothing, the pollers write the database's changes into that role's
      table, walsenders read what it puts there, and garbage collection drops rows from it. Slot creation checks
      only the columns, types and key (`CheckCdcChangesTable`), and `FindCdcTableId` finds the table by name.
      **To fix before release, in layer 1:** mark the table the master creates, with a flag on its catalog entry or
      a reserved OID, and find it by that mark rather than by name; check the owner too.
    - The exclusion by name hides a user table named `pg_yb_cdc_changes` in `public` while the test flag is on.
      Exclude by a table property.
    - See [Guardrails](#guardrails) and [Access control](#access-control) for the rest.
13. **Changing the CDC table's own schema.**

    | Change | Today | What it needs |
    |---|---|---|
    | Add a non-key column | The master refuses a table whose columns differ from `kCdcTableColumns`, and the writer finds non-key columns by name. | A migration, and a check that accepts the old and the new column sets. |
    | Change the key | The writer requires exactly the 7 key columns, in order. | A new table: YSQL can't alter a primary key in place. |
    | Number of tablets | No `SPLIT INTO`, so the default count **[inferred]**; over 256 is useless. | A `SPLIT INTO` from a flag or slot option, capped at the bucket count. |
    | Number of buckets | 256, hard-coded in the writer and the reader. | A count stored with the table and sent to both sides; the reader must read the largest count the table ever had. |
    | Partitioned table | Not possible: the writer writes the DocDB table directly, and a partitioned parent has no tablets; the partitions would also be streamed. | A writer that picks the partition, an exclusion by property, and a partition key the reader can bound. |

    A poller opens the table once, so after an `ALTER TABLE` its writes carry the old schema version and fail
    until a leader change recreates it **[inferred]**. A proposal: record a schema version in the internal
    stream's sys catalog entry; migrate from the master with `ALTER TABLE ... ADD COLUMN` when an AutoFlag is
    promoted; send the version, table id and bucket count in the registry, so pollers reopen and walsenders
    build their column list from it; keep columns additive and nullable within a version; and for a key,
    partitioning or bucket change, create a new table and switch over at a commit time, with the registry
    listing `(table_id, from_commit_time)`. Dropping the old table is then its garbage collection.
14. **TODO: high-priority bugs master has too, to fix on master first and then bring in.**
    - **A publication change racing the first slot's creation.** PostgreSQL resolves the publication's table
      list before the master creates the stream, and the master refuses the creation only while a publication
      DDL's record exists. A DDL that commits and is cleared in between leaves its table out of the stream, and
      that table's changes are lost **[inferred]**.
    - **A partition created or attached after the slot.** Neither DDL tells the master; only `ALTER PUBLICATION`
      does. Here the rows written before the master applies the `pg_class` change are lost; on master the
      partition is never streamed **[inferred]**. The fix is for the partition DDL to tell the master before it
      commits, as `ALTER PUBLICATION ... ADD TABLE` does. `DISABLED_RowsWrittenRightAfterPartitionIsCreatedOrAttached`
      covers it.
    - **A client confirming part of a commit group.** Every record of a commit group has the group's commit time
      as its LSN, and the restart LSN counts a transaction as flushed once `confirmed_flush` reaches its commit
      LSN. A `HYBRID_TIME` client that reports its flush position mid-group, such as `pg_recvlogical
      --fsync-interval`, confirms the whole group, and after a restart the rest of it isn't sent **[inferred]**.
      Clients that confirm only at a COMMIT aren't affected.
    - **`publish_via_partition_root` and `FOR TABLES IN SCHEMA` aren't refused.** Their changes are dropped
      without an error.
    - **A slot on an xCluster target.** CDCSDK GetChanges fails with a doc-key decoding `Corruption` on writes
      that xCluster applied to the target tablet, so a slot on a target can't stream a replicated table;
      `XClusterCdcTableTest.DISABLED_TargetWithSlotOnReplicatedDatabase` shows it. That master fails the same
      way is **[inferred]**.
    - **A poller dropped without shutdown.** In ``XClusterConsumer::TriggerPollForNewTablets`` a `continue` drops a
      poller after constructing it and before `Init`, without `StartShutdown`, so in a debug build `~XClusterPoller`'s
      `DCHECK(shutdown_)` fires. It needs `GetNamespaceIdFromYsqlTableId` to fail, which is rare **[inferred]**.
    - **A table created and rewritten in one transaction, then dropped by the commit.** The master keeps the
      dropped pre-rewrite table for CDC only if the CDC background task has already added it to
      `cdcsdk_tables_to_stream_map_` (`CDCSDKPopulateDeleteRetainerInfoForTableDrop`). Otherwise it deletes the
      table outright. The walsender's next publication refresh then waits in
      `ValidateTablesToBeAddedPresentInStream` until the RPC deadline (about 600 s) for a table that will never
      join the stream, rather than failing. `TestPgReplicationSlotWithTxnDdl.createTableThenRewriteInsideTransactionForAllTables`
      hangs on some runs this way on the virtual WAL path: run alone 5 times on layer 8 with #39797 applied, it
      hung 3 times. In every hang the drop's retainer reported `active_cdcsdk: 0` and deleted the table, and in
      both passes `1` and hid it, though the table's tablets were in cdc_state 260–560 ms before the drop in every
      run. Why the check misses the table isn't read yet. With the test flag on, a new table enters the stream
      map when it is created, which closes the race for the CDC table. Two fixes are needed on master: close
      the race, and make the wait fail on a dropped table **[inferred]**.
15. **A slot on an automatic-mode xCluster target.** The target refuses the `CREATE TABLE` of the CDC table that
    the master runs when the slot is created, so slot creation fails there
    (`XClusterCdcTableAutomaticModeTest.DISABLED_TargetWithSlot`). This is the stack's own gap, not master's.
16. **Nothing guards the table or the internal streams.** DDL, DML and stream admin can lose changes without
    an error. See [Guardrails](#guardrails) and
    [Admin recovery](#admin-recovery).
17. **xCluster isn't isolated.** The pollers share xCluster's consumer and poller code, and several changes
    reach xCluster with the flag off. See [xCluster isolation](#xcluster-isolation).
18. **`pg_replication_slots` shows the walsender only with `yb_enable_replication_slot_exclusive_lock`.** Without
    it `active` is false and `active_pid` is null for a slot streamed from the CDC table
    ([Observability](#observability)). `pg_stat_replication` shows the walsender either way.

## Open questions

- **Key uniqueness.** Is `(commit_time, transaction_id, record_time, write_id, relfilenode, row_ybctid)` unique per
  change? A change read again keeps its key only while its intent keeps its write id, and under write pipelining
  it doesn't. An intents flush between a batch's early write and its Raft commit, such as a remote bootstrap's
  checkpoint, leaves the batch above the SST's flushed op id. A bootstrap from that SST writes the batch again,
  with new write ids. A poller on the new replica that resumes below the batch then writes the row a second
  time under the new key (`WalsenderExactlyOnceAcrossTserverAddAndRemove`, about 1 run in 27). The fix is in master's
  tablet write code, in a change of its own that isn't raised yet: a replayed batch that the intents DB already
  holds isn't written again. With it the test passed 60 runs of 60, which would
  happen by chance about 1 time in 10. Whether two different changes can share a
  key is unproven.
- **Read restarts in the reader.** The reader retries a read of the CDC table that is restarted, after
  restarts seen in the prototype at 30K changes/s. In the tests no restart reaches it: its reads are timed per
  tablet, with the read time at the global limit. Whether a multi-node cluster with clock skew can restart them
  is unverified; until then the retry stays and its test is disabled.
- **Watched catalog set.** Can a change to a catalog table outside the watched set, such as a collation, alter
  decoding? Domain, default, comment, constraint and index changes are tested.
- **The sys catalog barrier.** `PopulateSysCatalogTabletCheckPointInfo` counts a stream's restart time only if
  the stream has a row other than the sys catalog's; a slot on an empty publication still keeps history in a
  test. Its comment says the barrier should also cover what pollers still read as of past times. Should it?
- **The safe-time bound.** `ybc_pggate.h` says every change committing "at or before" the CDC safe time is in
  the table; the reader reads strictly below, waiting one safe-time step longer than it needs to.
- **Backup, restore, PITR and clone.** None of that code mentions the table or the internal stream, and no
  test covers them. **[inferred]** A backup or snapshot includes the table and its rows; restored elsewhere,
  its `relfilenode`s and `table_oid`s name the source's tables, and `CREATE TABLE IF NOT EXISTS` reuses it.
  PITR moves data back but not the slots' `restart_lsn`, so a slot can be ahead of the data it streams. A
  clone gets the table but not the slots. Should backups and clones exclude it, and what must PITR do to such
  slots?
- **Reads without heartbeats.** Slot invalidation ends every walsender that reads a CDC table, with an error,
  after its tserver has had no heartbeat response for 30 s. Without it a master outage would only stop the CDC
  safe time, and the walsenders would wait. Clients that reconnect resume once the tserver hears from the master.
  Acceptable, or should the walsender wait instead, or invalidation wait for each walsender to stop?
- **Write hybrid time against commit time.** The file rule relies on a CDC table row's write hybrid time being at
  least its commit time, less the maximum clock skew ([G5](#g5-garbage-collection-never-drops-a-row-a-slot-can-read)).
  The rule now depends on it; confirm it in code.
- **DocDB review.** Both drop rules change shared DocDB compaction code, the file filter and the compaction feed,
  so the DocDB owners need to review them. The row rule ignores the history cutoff: should it wait for it, so
  that a snapshot or PITR restore keeps the rows a slot behind the restore point would read?
  It is also the first compaction rule that drops a row by the value of a key column (see Precedents).
- **Idle tablets.** A tablet with fewer files than the compaction trigger keeps files below the bound. Should a
  replica request a deletion-only compaction when its bound rises?

Not checked yet: parity with PostgreSQL logical replication (protocol versions, streaming in-progress
transactions, two-phase commit, `pg_logical_emit_message`, origins, a slot's initial snapshot; clients that
compare LSNs across slots assume PostgreSQL's semantics); commit-time order and clock skew across regions;
alerts on the metrics of slot lag, poller lag and safe-time stalls, and metrics of the table's size; how
master memory, registry size and scope
re-reads grow with databases, slots, tables and tablets; and procedures to turn the feature on for a database
with data, turn it off, move from gRPC CDC, or drop a database with slots.

## Appendix: implementation plan

The stack is cut into layers that each make one contract testable. A layer's tests use only its own
code and the layers below it, and pass at that layer, not just at the top of the stack. An upper layer
builds on the contracts below it and doesn't change them, except that layer 15 replaces how layer 2 computes the
CDC safe time: a bug found by an upper layer's tests is fixed
in the layer that made it, and a test fix goes in the change that added the test. PR #38713 is split
into layers 1–3 for the same reason: as one change it can only be tested whole. Layer 0 makes the xCluster
poller subclassable first.

```mermaid
flowchart LR
  L0["0 xCluster<br/>poller hooks"] --> L1["1 CDC table,<br/>write path"]
  L1 --> L2["2 CDC safe time"]
  L2 --> L3["3 scope and<br/>catalog polling"]
  L3 --> L4["4 local RPC<br/>in caller's thread"]
  L4 --> L6["6 slots, acks,<br/>retention"]
  L6 --> L7["7 reader core"]
  L7 --> L8["8 reader: catalog<br/>as of each commit"]
  L8 --> L9["9 garbage<br/>collection"]
  L9 --> L11["11 system tests"]
  L11 --> L12["12 xCluster poller<br/>hooks, second part"]
  L12 --> L13["13 poller<br/>performance"]
  L13 --> L14["14 reader<br/>performance"]
  L14 --> L15["15 CDC safe time<br/>from heartbeats"]
  L15 --> L16["16 isolation between<br/>databases"]
  L16 --> L17["17 slot<br/>invalidation"]
  L4 -. "used by" .-> L13
```

There are no layers 5 and 10.

| # | Layer | Contract its tests check | Test files (`src/yb/`) | Commit summary |
|---|---|---|---|---|
| 0 | xCluster poller hooks | xCluster behaviour unchanged with the poller's extension points virtual | none new; the xCluster tests | Let a subclass of the xCluster poller poll another stream. |
| 1 | CDC table and write path: pollers, protobuf images with the table's OID, rolled-back subtransactions, splits, sys catalog poller | Every committed change of a polled table lands once as one row in the table's format; slot creation creates or checks the table | `integration-tests/cdcsdk_cdc_table_write_path-test.cc`, `cdcsdk_cdc_table_test_base.h`, `integration-tests/xcluster/xcluster_cdc_table-test.cc` | Write the changes of polled tables to the CDC table. |
| 2 | CDC safe time | Every change at or below a CDC safe time handed out is in the table (G1) | `integration-tests/cdcsdk_cdc_table_safe_time-test.cc`, `cdcsdk_cdc_table_safe_time_test_base.h`, `master/xcluster/xcluster_safe_time_service-test.cc` | Compute a CDC safe time for the CDC table. |
| 3 | Scope and catalog polling: publications, new tables, rewrites, drops, replica identity at commit, column and type catalogs, sys catalog poller placement | The polled tables follow each scope change; the catalog safe time and the sys catalog checkpoint never go back (G4); split and dropped tablets go once read | `integration-tests/cdcsdk_cdc_table_scope-test.cc`, `cdcsdk_cdc_table_scope_test_base.h` | Follow the scope of the CDC table and poll the catalog for it. |
| 4 | Local RPC in the caller's thread | A forced local call runs in the calling thread and returns what a queued one does | `rpc/rpc-test.cc` (`LocalCallForcedInCurrThread`, `...Timeout`) | Run a local call in the caller's thread on request. |
| 6 | Slots, acks, retention: `table_based` acks, the conditional ack, the internal slot entry, the sys catalog held at the slowest slot | A slot's position persists and each field only moves forward; sys catalog history is kept from the slowest slot | `integration-tests/cdcsdk_cdc_table_slot-test.cc`, `cdcsdk_cdc_table_slot_test_base.h`, `tserver/cdc_table_poller-test.cc` | Persist the position of a CDC table slot and retain the catalog for it. |
| 7 | Reader core: commit groups, reads below the CDC safe time, several slots, tables without a primary key, the mode check | A walsender streams every change exactly once, in commit order, across restarts, for a schema that doesn't change (G2); it refuses unsupported modes | `integration-tests/cdcsdk_cdc_table_reader-test.cc`, `cdcsdk_cdc_table_reader_test_base.h` | Stream a replication slot from the CDC table in the walsender. |
| 8 | Reader catalog as of commit: publications, rewrites and drops, transactional DDL, replica identity, the change's table by OID | Each change is decoded and filtered with the catalog as of its commit (G3) | `integration-tests/cdcsdk_cdc_table_reader_publication-test.cc`, `..._reader_publication_test_base.h`, `cdcsdk_cdc_table_reader_ddl-test.cc`, `..._reader_ddl_test_base.h` | Decode and filter each CDC table change with the catalog as of its commit. |
| 9 | Garbage collection, between layers 8 and 11 | Drops only rows below every slot's position (G5) | `integration-tests/cdcsdk_cdc_table_gc-test.cc`, `docdb/compaction_file_filter-test.cc`, `docdb/docdb-test.cc` | Garbage collect the CDC table by a bound from the master. |
| 11 | System tests: failures, lag, drains, packed rows, scale, chaos | The guarantees hold together, end to end | `integration-tests/cdcsdk_cdc_table_system-test.cc`, `cdcsdk_cdc_table_system_test_base.h` | Add system tests of the CDC table and its walsender. |
| 12 | xCluster poller hooks, second part: send with the lock released, skip applies | xCluster behaviour unchanged | none new; the xCluster tests | Let a subclass of the xCluster poller send GetChanges and skip applies. |
| 13 | Poller performance: local in-thread GetChanges, empty applies skipped, `LEADER_NOT_READY` retried, a poller's cdc_state write bounded by the deadline | Rows and safe time are the same with each optimization on and off; a full GetChanges semaphore is no poll failure | `integration-tests/cdcsdk_cdc_table_poller-test.cc`, `cdcsdk_cdc_table_poller_system-test.cc` | Speed up the CDC table pollers. |
| 14 | Reader performance: output batching, no object locks for the reader | Output is the same with `records_per_flush` > 1; a DDL isn't held back by a walsender reading the CDC table | `integration-tests/cdcsdk_cdc_table_reader_performance-test.cc` | Batch the walsender's output and skip object locks for the CDC table. |
| 15 | CDC safe time from heartbeat reports, persisted every 30 s; layer 2's use of the xCluster safe time table and service removed | Layer 2's contract (G1), with every tablet covered by a report before a time is computed; a new master leader starts from the persisted time | `master/cdc_table_safe_time_tracker-test.cc`, layer 2's and 3's tests | Compute the CDC safe time from per-tserver reports in the heartbeat. |
| 16 | Isolation between databases on the master: a lock, a refresh result and a sys catalog poller per database, the CDC safe times on their own task | A database that fails or waits doesn't stop another's registry, slot creation, catalog changes or CDC safe time; a failed refresh loses no change (G1) | `integration-tests/cdcsdk_cdc_table_isolation-test.cc`, `master/cdc_table_sys_catalog_pollers-test.cc` | Two commits: a lock and a refresh result per database; the safe time task and a sys catalog poller per stream. |
| 17 | Slot invalidation: the oldest unread change, the mark, the fence, the errors | A slot is invalidated only with an unread change past the cap, and no walsender reads for it once its rows can go (G5) | `integration-tests/cdcsdk_cdc_table_slot_invalidation-test.cc` | Invalidate a slot of the CDC table that falls too far behind. |

Rules for the restack:
- **Tests per layer.** Each layer's tests go in a test file named for that layer, or into an existing test
  file where they fit better, such as the RPC unit tests for layer 4. Shared helpers live in a header owned
  by the lowest layer that uses them; an upper layer adds helpers and doesn't change existing ones.
- **Each layer is checked on its own.** Every layer builds, and runs its own tests plus those of every
  layer below it. On the current base only the top has been, so this is still to do before the layers land.
- **Sys catalog polling starts in layer 1, not layer 3.** Layer 2's CDC safe time is a minimum over the
  sys catalog too, so it waits on the sys catalog poller.
- **One reader layer for catalog changes.** Publication filtering and DDL both read the catalog as of a
  commit and stop at each catalog change, so they are one layer: split, the publication half regressed column
  DDL that layer 7 handled.
- **Performance, then hardening, last.** Performance is in layers 12–15 and hardening in layers 16 and 17, above
  the system tests in layer 11, so the correctness layers land without waiting on them. Layer 4 lands on master on its own.
- **Walsender-free lower layers.** Layers 1–4 and 6 assert on the table, master state and cdc_state.
  A lower-layer check that needs a walsender, such as the sys catalog poller placement tests, asserts
  that the CDC safe time or the catalog safe time moves instead, and its streaming form goes to layer 11.

Colocation, upgrade gating, access control and the table's own schema are
[future work](#limitations-and-future-work).

### Safety fixes by layer

The [guardrails](#guardrails), [admin recovery](#admin-recovery) and [xCluster isolation](#xcluster-isolation)
fixes come after the layers get a first review, and each lands in the layer whose code it changes. Layers 13, 15
and 16 already hold three of them: isolation steps 4 and 2, and guardrail 5. Each row is placed by the layer that introduces the code it fixes.

| # | Fixes |
|---|---|
| 0 | The `XClusterPoller` hooks and `XClusterOutputClientIf`: the xCluster owners accept them, or the CDC poller gets an xCluster-neutral base (isolation step 1). |
| 1 | Check the table on every pass, with its mark, owner and columns (guardrail 1, with layer 3). Refuse DDL and DML on the table (guardrail 2). Leave the table out of xCluster by its mark (step 6). Refuse the `cdc_table` group id only with the flag on, and create `cdc_state_table_` and the poller metrics only with a registry (step 3). Report a stuck tablet (guardrail 7). |
| 2 | None left: step 2 is done by layer 15. |
| 3 | Find the table by its mark (guardrail 1). Guardrail 5 is done by layer 16. Re-create no internal stream silently (guardrail 6). Protect internal streams and leave them out of `ListCDCStreams` (guardrail 4, step 8). Create an internal stream only once a database has a slot, which also leaves `IsNamespacePartOfCDCSDK` false for databases without one. |
| 9 | Check the tablet's table in `SetCdcTableGcBound` (guardrail 3). It blocks turning garbage collection on against real data, not review. |
| 11 | Refuse a switchover from a source with slots; test failover and switchover with slots (step 7). |
| 12 | The `DoPoll` lock rewrite and the send and skip-apply hooks: as for layer 0 (step 1). |
| 13 | The pollers' own gflags and ASH wait code (step 5). |
| new, not numbered yet | The recovery commands: `cdc_table_status`, `cdc_table_refresh`, `cdc_table_disable` and `cdc_table_enable`, `cdc_table_recreate`. |
| new, not numbered yet | The AutoFlag that gates the garbage collection bound. It can't be rolled back once promoted ([Compatibility](#compatibility)). |

The changes that reach xCluster with the flag off go in the descriptions of the layers that make them, as
known items to fix in review:
- layer 0: the `XClusterPoller` hooks and the `DCHECK` move;
- layer 1: the always-registered metrics, `cdc_state_table_` and the reserved group id;
- layer 12: the `DoPoll` lock rewrite.

The "to fix before release" markings above still hold.
