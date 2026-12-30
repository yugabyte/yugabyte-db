# Parallel restore of pre-data: how the entries are made, and why the result is correct

Code: `src/postgres/src/bin/pg_dump`, commit c1e418817c5 (base 2026.2). "Archiver" is
`pg_backup_archiver.c`. Overview with measurements: [summary.html](summary.html).
Test of the recorded dependencies: [dependency-completeness.md](dependency-completeness.md).

## 1. Terms

- Entry: one item of the archive's table of contents (TOC). It holds an ID, a type (TABLE, VIEW, ...),
  an owner, SQL text, and the IDs of the entries that it depends on.
- Pre-data: definitions that must exist before data and indexes: schemas, types, functions, tables,
  views, sequences. Post-data: indexes, constraints, triggers. Grants run after both.
- Serial restore: runs the entries one by one in archive order.
- Worker: one of the N connections of `pg_restore -j N`.

## 2. How the entries are created

**The change does not split pre-data into new kinds of entries.** ysql_dump already makes one entry per
object. The change makes those entries safe to run on different connections, and lets pg_restore do so.

### 2.1 Steps in ysql_dump (existing)

1. Read every object from the catalog, and the dependencies from `pg_depend`
   (`getDependencies`, `pg_dump.c:19707`).
2. Sort by object type, then schema and name. Then move objects where a dependency requires it.
   This order is the serial restore order.
3. Write one entry per object.
4. Compute the dependency list of each entry (`BuildArchiveDependencies`, `pg_dump.c:20010`). If an object
   depends on something that has no entry, the list takes over the dependencies of that thing. Example: a
   view depends on its internal rule, and the rule depends on the tables. The view entry lists the tables.

Example, from a real archive:

    273  TABLE    parent
    275  TABLE    part1          depends on 273
    280  TABLE    ref
    279  SEQUENCE ref_id_seq     depends on 280
    282  VIEW     v              depends on 273, 280
    3469 TABLE ATTACH part1      depends on 275, 273
    3471 DEFAULT  ref.id         depends on 279, 280

### 2.2 What one YB entry contains

Everything that a CREATE needs from its session is in the same entry, in front of it. Entry 280:

    SELECT binary_upgrade_set_next_pg_type_oid('16417');          <- OIDs for the next CREATE
    SELECT binary_upgrade_set_next_heap_pg_class_oid('16415');
    SELECT binary_upgrade_set_next_index_pg_class_oid('16419');
    CREATE TABLE public.ref (... PRIMARY KEY ((id) HASH)) SPLIT INTO 1 TABLETS;
    DO ... ALTER TABLE public.ref OWNER TO yugabyte ...           <- pg_restore writes this one

An OID set in an entry is used by the CREATE of the same entry. No entry reads a value that a different
entry set. So any worker can run the entry.

### 2.3 What the change adds in ysql_dump

| Addition | Why |
|---|---|
| Restore choices (roles, tablespaces, role checks) are SQL `DO` blocks | They were `\if` commands of ysqlsh. pg_restore sends SQL to the server and cannot run them. This is why backups had to be plain scripts. |
| `YB RESTORE OPTIONS` entry | Tells pg_restore that the archive has YB metadata, so that every worker sets `yb_binary_restore` and related settings. |
| Own ID for the entry that updates `pg_extension` | It shared the ID of CREATE EXTENSION. pg_restore finds entries by ID, so objects that need the extension waited for the wrong entry. |
| INDEX ATTACH depends on all tables above its parent | See 3.4, deadlocks. |
| DEFAULT depends on the SEQUENCE OWNED BY entry of each owned sequence it uses | Both statements lock the table, so one worker would only wait for the other (`dumpAttrDef`, `pg_dump.c:17779`). |

## 3. How pg_restore schedules them, and why it is correct

### 3.1 The rule

Stock pg_restore runs all pre-data on one connection. The change (`restore_toc_entries_prefork`,
archiver:4437) works on the entries in archive order:

- Until the first relation, entries run on one connection, as before.
- From then on, each pre-data entry goes to the workers, as one of two kinds:
  - **Concurrent**: tables, views, materialized views, sequences, foreign tables, column
    defaults, comments and security labels. It waits for its own dependencies and for the last *alone* entry before it.
  - **Alone**: every other type (functions, casts, operators, TABLE ATTACH, ...). It waits for all
    entries before it, and all entries after it wait for it.
- No data, index, constraint or grant starts before all pre-data is done.

      archive order:  T1  T2  V1 | FUNCTION f | T3  V2 | ATTACH | T4 ...
      runs as:        [T1 T2 V1]  [    f    ]  [T3 V2]  [ATTACH]  [T4 ...]
                       together      alone      together   alone

      inside a group:  V1 depends on T1  ->  T1 | V1, with T2 at any time

Implementation: extra dependencies, at most about two per entry (`YbDeferPreDataItem`, archiver:5545).

### 3.2 Claim: an entry never starts before something it needs

Serial restore works, so everything that entry E needs comes before E in the archive. Let X be such an
entry. There are three cases.

1. **X or E is an alone entry, or an alone entry lies between them.** The rule keeps their order. No
   recorded dependency is needed. This case covers the dependencies that PostgreSQL is known not to record:
   casts and operator classes. Both types run alone.
2. **X and E are concurrent entries in the same group, and the dependency is recorded.** E waits for X.
3. **Same group, dependency not recorded.** Parallel restore can fail. But all relations share one type
   priority in ysql_dump, so only names order X and E in the serial restore. With other names, the
   serial restore fails too. It is an existing dump bug. We found none: each relation of a test schema was
   restored with only its recorded dependencies, and no relation lacked another relation.

A comment or security label records its object as a dependency, so it is always case 1 or 2.

A column default needs a separate argument for case 3, because ysql_dump sorts defaults after all relations. A
serial restore would therefore hide a missing dependency of a default on a relation. What a default expression
can name:
- Functions, operators, types, casts: these entries run alone (case 1).
- A sequence, table or row type that the server resolves when it runs `SET DEFAULT`: PostgreSQL records it,
  also for `nextval('s'::regclass)` (case 2).
- A sequence named as text, `nextval('s'::text)`: not recorded, but the server looks it up only when the default is
  used, not when it is created.

This answers the PostgreSQL objection to parallel pre-data (Tom Lane, 2018: "we lack faith that the
dependencies are really completely represented"). The rule relies on recorded dependencies between
relations, where the serial restore relies on them too, and for column defaults, by the argument above.

### 3.3 Claim: an entry does not depend on the connection it runs on

- Settings that hold for the whole restore are sent on every connection.
- Settings for one object are inside its entry (2.2).
- If a statement fails between an OID setting and its CREATE, the OID stays on that connection. So the
  restore must run with `--exit-on-error`.

### 3.4 Entries that need no order can still collide

Dependencies say what must exist. They do not say what cannot run at the same time. Serial restore never
has this problem. It needs one of these protections:

| Collision | Protection |
|---|---|
| Two children of one parent | Never at the same time: the parent is a lock dependency (`YbSetTableLockDeps`, archiver:5611) |
| Two defaults of one table | Never at the same time, by the same lock dependency |
| First colocated tables create the same tablegroup | Server lock (`yb_tablegroup.c`) |
| Two index builds on one table that has no index yet: both change `relhasindex` | Server takes a lock that conflicts with itself, on every table. See 6, point 1 |
| Index attach locks upwards, foreign key or trigger downwards | Not at the same time (`common.c`, `flagInhIndexes`) |
| Grant made by a non-owner needs USAGE on several schemas | All schema grants first, in their own pass (`_tocEntryRestorePass`, archiver:3324) |
| Tables `t` and `_t`: both create a type `_t` | None. The restore fails with an error. |

This list comes from review and tests. It is not a proof that no other collision exists.

### 3.5 If something is missed

- A collision or a wrong order gives an SQL error. `--exit-on-error` stops the restore. The
  caller can then drop the database and restore it serially from the same archive. A deadlock also ends as an error.
- If a pre-data entry can never start, pg_restore stops with a fatal error. It does not continue with later
  entries, which could give a different database without an error.
- What fallback cannot repair is a restore that succeeds with a wrong result. Two such cases were found and
  fixed (row counts; event trigger with pg_hint_plan). The defense is the comparison of serial and
  parallel results.

## 4. What was tested

- Serial and `-j8` restores of the same dump, with catalogs and full schema dumps compared: option variants (role
  checks, roles off, owner rename, missing role, colocated database), extensions, nested partitions, statistics,
  column defaults, and larger schemas with many kinds of DDL, normal and colocated. All are identical.
- `TestYsqlDump` 19/19 in a release build, with a parallel restore test.
- Backup and restore system tests on 3-node universes: normal and colocated databases, partitioned tables, and
  roles were restored in parallel, and the tests pass. An archive restored serially gives correct data. Clones, which
  replay the plain dump, pass.
- Not tested: a backup taken during DDL, several databases restored in parallel in one request, and more than 8 jobs or
  injected latency after the last fixes.
- Failing unit tests: see 6, point 2.

## 5. Limits

- Object locking must be on. Without it, concurrent DDL statements fail with serialization errors.
- Databases with many extensions gain less. A YB-metadata dump lists each extension member as an entry, and
  functions and operators run alone.
- Defaults gain little when they are a small share of the schema: each one waits for the catalog version lock
  (see the bottleneck in the summary).
- Restores that ignore errors must stay serial. An error that only the parallel restore causes would be skipped, and an
  object would be missing without notice.

## 6. Open points (2026-12-30)

1. **The CREATE INDEX lock also affects normal use.** A non-concurrent build now takes ShareRowExclusiveLock instead of
   ShareLock, so two builds on one table always wait for each other. The serialization error that this fixes happens
   only while the table has no index: then both builds change `relhasindex` in the table's `pg_class` row. On a
   table that has an index, a primary key included, two builds ran at the same time before this change. The isolation test
   `yb.orig.inplace_catalog_updates` shows both cases. To decide: accept this, or take the stronger lock only when
   the table has no index.
2. **Unit tests to fix.** Seven tests fail in CI on this branch.
   - `TestPgRegressIsolationObjectLocking`: the expected output of `yb.orig.inplace_catalog_updates`, after point 1 is decided.
   - `TestYbBackup` (`testBackupRoles`, `testBackupRoleParameter`, `testBackupDropColumn`, `testPgRegressStyle`): four
     expected dumps still have the old psql commands.
   - `TestYsqlDump#ysqlDumpYbMetadataParallelRestore` in debug builds: object locking is off there by default, and the test
     must turn it on.
