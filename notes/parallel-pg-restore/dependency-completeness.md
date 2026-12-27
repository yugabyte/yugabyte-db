# Are the pre-data dependencies complete? (2026-12-23)

Answer: no, but the only gaps found are casts and operator classes. Both can be
derived from edges the archive already has. Not implemented.

## Test

Done on 2026.2 (PostgreSQL 15); source line numbers refer to it. For each pre-data
entry: restore only its recorded transitive dependencies plus the entry into an
empty database. An error means a missing edge. It cannot see wrong but
error-free results, so the operator class views were also checked in pg_depend.

## Gaps

1. Cast. The backend records the cast's function (`dependency.c:2036`) or only the
   result type (2158, 2171), never the pg_cast row. ruleutils prints `(c)::int`,
   which needs CREATE CAST. 9 entries failed: views, matview, CHECK, DEFAULT,
   generated column, partition key, function default argument, BEGIN ATOMIC body.
2. Operator class. DISTINCT / ORDER BY / GROUP BY record only operators
   (`dependency.c:2260`); parsing them again needs the default operator class.
   - citext view: "could not identify an equality operator". It matters for
     extensions because a YB-metadata dump lists extension members as entries.
   - composite type: NO error; the view binds to record_ops instead of the custom
     operators.
- A domain CHECK with a cast fails in SERIAL restore too:
  PRIO_TYPE sorts before PRIO_CAST and no edge corrects it.
- Range types and partition keys do record their operator class. YB rejects a
  primary key on a user-defined type, so inline PKs do not add a case.

## Candidate rule

- X depends on a cast's function, or on one of its types -> X depends on the cast.
- X depends on an operator -> X depends on every operator class whose family
  depends on that operator.
- Skip an edge that would close a cycle.

With these edges all 12 gaps (10 errors, 2 silent) restored correctly.
428 edges added, 8 skipped, 182-entry archive. Over-constrains a little (some
casts are not needed); that only costs parallelism.
The rule was simulated in the script from `pg_restore -l -v` output. For the
serial domain bug the edges must be added in ysql_dump before the sort.

## Consequences

- The entries that run alone already hide both gaps: serial and -j8 of the fixture
  are identical, custom operators included.
- DEFAULT and TABLE ATTACH entries had complete dependencies in the fixture.
- Dependencies say what must exist, not what conflicts: concurrent items that
  update one catalog row (operator commutator/negator, attaches to one parent)
  still need lock dependencies.
- Not covered: base types with C functions, FDWs, transforms, languages, user
  text search parsers.

## Upstream

- 2010, Lane: data "only really trustable" for data/post-data; "long-term
  project". https://www.postgresql.org/message-id/23787.1282328110@sss.pgh.pa.us
- 9.2 added BuildArchiveDependencies, which links through objects that are not
  dumped. pg_restore's own comment limits the problem to pre-9.2 dumps.
- 2018, Lane: still "we lack faith", "particularly in older archives". Names no
  missing case. https://www.postgresql.org/message-id/2751.1535928132@sss.pgh.pa.us
