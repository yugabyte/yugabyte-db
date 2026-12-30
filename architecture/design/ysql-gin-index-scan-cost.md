# Costing a ybgin index scan in YSQL

## Introduction

PostgreSQL costs a GIN index scan by an estimate of the pages that the scan
reads from the GIN index and from the heap. A ybgin index and its table have
no such pages: both are DocDB tables. YSQL therefore costs a ybgin index scan
by an estimate of the rows that the scan reads from DocDB. Each seek, row and
request in DocDB is charged what an LSM index scan is charged for it, so that
the costs of a ybgin index scan, an LSM index scan and a sequential scan of
one table are on one scale.

The table rows that DocDB reads for a ybgin index scan are not only the rows
that satisfy the scan's index condition: for some conditions DocDB reads
every row of the table and the scan keeps one
([What a scan does](#what-a-scan-does)). The cost model of this document
therefore estimates the table rows that DocDB reads for the scan, and charges
the scan the DocDB work of an LSM secondary index scan that reads as many
table rows.

## What a scan does

An entry is what the operator class of a ybgin index extracts from an indexed
value, or from the searched value of an index condition: for example a
trigram, a jsonb key or value, an array element or a lexeme. The index is a
DocDB table with one row for each entry of each table row, keyed by the entry
and then by the table row's ybctid
([ysql-gin-indexes.md](ysql-gin-indexes.md)). The frequency of an entry is
the fraction of the table's rows that have it. A Storage Filter is a filter
of the scan that DocDB evaluates on the table's rows.

A scan does its work in three steps. The first two read rows in DocDB, and
the third is in the query layer:

1. It looks up one entry of its index condition and reads every index row of
   that entry. The index rows of one entry are consecutive, so the scan seeks
   once and steps from row to row.
2. It fetches the table row of each index row by ybctid, with every column of
   the table. For a table that is not colocated, the query layer gets the
   ybctids from the first step and requests the table rows with them. These
   are the fetched rows of this document: DocDB reads each of them, evaluates
   the scan's Storage Filters on it, and returns to the query layer only the
   rows that pass. A filter that reads no column of the table is an exception
   ([Limits](#limits)).
3. The query layer rechecks the whole index condition on each row that DocDB
   returns. The other entries of the index condition take part only in this
   recheck.

The entry that a scan looks up is the first one that the operator class
extracts from the index condition, whatever the entry's frequency ([#13554]).
The table that follows this paragraph gives that entry for one index
condition of each operator class in the regress test
`yb.orig.ybgin_cost_parity`, whose tables have 10,000 rows. The entry is
frequent or rare depending on the operator class and on how the condition is
written, so two scans that return the same row differ in work by up to a
factor of the table's row count.

| Operator class | Index condition | Entry that the scan looks up |
|---|---|---|
| `gin_trgm_ops` | `code = '00004321'` | the trigram of two blanks of padding and the first character, `0`; every value that begins with `0` has it |
| `jsonb_ops` | `j @> '{"id": 4321}'` | the key `"id"`, which every row has |
| `jsonb_path_ops` | `j @> '{"id": 4321}'` | the key and the value together, which one row has |
| `array_ops` | `tags @> '{1, 104321}'` | the element written first, `1`, which every row has |
| `tsvector_ops` | `v @@ 'all & id4321'` | the lexeme written last, `id4321`, which one row has: a text search query stores its right operand first |

Where the looked-up entry is a text search prefix, such as `org2:*`, the scan
reads the range of lexemes that holds the ones that begin with the prefix:
from the prefix up to the prefix's greater string, which is a string that
sorts after every string that begins with the prefix
(`yb_make_greater_string()`). Where the prefix has no greater string, the
range ends at the end of the index. The scan fetches a table row once for
each of the row's lexemes in that range ([#40888] is about the duplicate rows
that the query then returns).

A scan cannot run every index condition that its operator class accepts: it
raises an error for the others, in `ybginSetupBinds()` or in a function that
`ybginSetupBinds()` calls. The planner recognizes
some of the scans that cannot run and marks them as disabled, for example a
scan with more than one index condition. It does not recognize others, for
example a scan for an array overlap with two elements (`tags && '{1, 2}'`).
Such a scan is costed like a scan that can run, and the query raises the
error when the planner chooses it ([#39775]).

## The model

When `create_index_path()` builds an LSM index path, `yb_cost_index()` costs
the path. For a ybgin index path, `create_index_path()` calls PostgreSQL's
`cost_index()`, which calls the access method's cost function and adds
charges of its own. The cost function of ybgin is `ybgincostestimate()` in
`src/postgres/src/backend/access/ybgin/ybgincost.c`. It works in these steps:

1. It calls `gincostestimate()`, which returns the selectivity of the index
   condition and marks as disabled some of the scans that cannot run.
   `ybgincostestimate()` replaces the costs that `gincostestimate()` returns,
   which count the pages of a GIN index.
2. It estimates the rows that the scan fetches
   ([Rows that a scan fetches](#rows-that-a-scan-fetches)).
3. It charges the scan's work in DocDB for those rows, through
   `yb_cost_index_range_fetch()` in
   `src/postgres/src/backend/optimizer/path/costsize.c` ([Cost](#cost)).
4. It charges the recheck of the index condition for each row that DocDB
   returns, and marks that charge as spread evenly over the path's rows
   (`yb_even_run_cost`).
5. It returns, as the index selectivity, the fraction of the table's rows
   that DocDB returns.

### Rows that a scan fetches

The scan fetches the table rows that have the looked-up entry, so the
estimate is the entry's frequency times the table's rows. It is no lower than
the rows that satisfy the index condition, which are among the fetched rows,
and it is capped at the table's rows:

```
fetched rows = min(max(entry frequency, selectivity of the index condition), 1)
             * table rows
```

The cap takes effect only for a prefix. The frequency of a prefix is a sum
over lexemes, which exceeds one where rows have several lexemes in the
prefix's range.

A partial index has index rows only for the table rows that satisfy its
predicate, and an entry is taken to be as frequent among those rows as in the
whole table. For a partial index, the entry frequency is therefore multiplied
by the selectivity of the predicate, and the second term of the formula is
the selectivity of the index condition and the predicate together.

`ybgin_required_entry_selectivity()` reads the frequency of the looked-up
entry from the statistics of the indexed column, in one of two ways:

- **Element frequencies.** `ANALYZE` stores, for a tsvector or an array
  column, a list of the most common elements with their frequencies, and the
  elements are the index's entries. Where the column's statistics have that
  list, a listed element has its frequency from it. An element that is not
  listed gets the estimate that `arraycontsel()` and `tsmatchsel()` give it:
  half of the minimum frequency that `ANALYZE` stores with the list, and no
  more than 0.5%. A listed frequency and that estimate are fractions of the
  column's non-null rows, and are scaled to fractions of all rows.
- **Sample values.** Where the statistics have no such list, as for a jsonb
  column or a text column with a trigram index, the column's most common
  values and histogram bounds stand for the column, and the planner extracts
  the entries of each of those values as the index build does. A most common
  value stands for the rows that have it. The histogram bounds stand in equal
  parts for the rows whose value is neither null nor a most common value. The
  frequency of an entry is the sum, over the sample values that have the
  entry, of the fraction of the rows that each stands for.

For a prefix, the frequency is the sum of the frequencies of the listed
lexemes in the prefix's range. A table row counts once for each of those
lexemes, as in the scan. A prefix with no listed lexeme in its range gets the
frequency of an element that is not listed.

The estimate reads no frequency in these cases, and the scan is then estimated
to fetch only the rows that satisfy the index condition:

- The searched value is a constant that is NULL. Or it is not a constant when
  the query is planned, and the estimate has no average for it
  ([A searched value from another table](#a-searched-value-from-another-table)).
  For example, the value is a parameter of a generic plan.
- The indexed column has no statistics, or the user is not allowed to run the
  operator class's functions on them (`statistic_proc_security_check()`).
- The index condition gives the scan no entry to look up, as a text search
  with no lexeme does, or it is one of three conditions that a scan cannot
  run: one with a search mode other than the default, one whose looked-up
  entry is null, or one that looks up a range of entries that ybgin cannot
  read. The only range that ybgin reads is that of a text search prefix in a
  database whose default collation is C.
- The scan does not have exactly one index condition.

`ybgincostestimate()` returns, as the index selectivity, the fraction of the
table's rows that DocDB returns to the query layer: the fetched rows that
pass the scan's Storage Filters. PostgreSQL defines the selectivity of a
lossy index scan that way, and `cost_index()` charges `cpu_tuple_cost` and
the scan's filters for that many rows. The path's row estimate, which EXPLAIN
prints as `rows`, does not depend on that selectivity: it is the rows that
satisfy the index condition and every filter of the scan.

### A searched value from another table

Where the index condition of the scan is a join condition, as in
`t.tags @> o.tags`, the scan is on the inner side of a nested loop and
searches for a value that comes from the outer row. The rows that it fetches
then depend on the outer row. In place of the frequency of one looked-up
entry, the formula of [Rows that a scan fetches](#rows-that-a-scan-fetches)
takes an average over the outer rows.
`ybgin_entry_frequency_over_queries()` computes the average from the
statistics of the column or expression of the outer table that the value
comes from:

- The sample values of that column or expression stand for the outer rows,
  as the sample values of an indexed column stand for the column: each most
  common value for the outer rows that have it, and the histogram bounds in
  equal parts for the other non-null outer rows.
- For each sample value, the function takes the frequency that the estimate
  reads for a constant of that value, and weights it by the fraction of the
  outer rows that the value stands for. The average is the sum of the
  weighted frequencies.
- An outer row whose value is NULL adds nothing, because its scan fetches no
  row.

The estimate has no average in these cases, and also where the indexed column
has no statistics that the user is allowed to use or the scan does not have
exactly one index condition
([Rows that a scan fetches](#rows-that-a-scan-fetches)):

- The planner finds no statistics for the searched value
  (`examine_variable()`), or the statistics have no sample values. An
  expression such as `array[1, o.tag]` has statistics where, for example,
  `CREATE STATISTICS` defines them. A value that a subquery gets from the
  outer query as a parameter has none.
- The user is not allowed to run the operator class's functions on those
  statistics.
- One of the sample values gives the estimate no entry to look up, as an
  empty array does. One such value discards the average.

### Cost

`yb_cost_index_range_fetch()` costs a scan that reads a given number of
consecutive rows of a secondary index from one seek and fetches the table row
of each by ybctid. The list gives what it charges for `N` fetched rows:

```
index     1 seek and N nexts
          ceil(N * (entry width + ybctid width) / block size) blocks
ybctids   transfer of N ybctids to the query layer, with a seek that
          resumes the index read at each response after the first
          (only for a table that is not colocated)
table     N seeks and N nexts
          ceil(N * table row width / block size) blocks
          the Storage Filters, on N rows
          transfer of the rows that pass the Storage Filters, with a
          seek at each response after the first
```

The entry width is the average width of the index's key type. The table row
width counts every column of the table, and so does the width of a row that
DocDB returns, because the scan fetches every column.

The query layer gets the ybctids and the table rows from DocDB in a series of
requests, each answered by one response, and `yb_fetch_row_limit` and
`yb_fetch_size_limit` bound the size of a response. For a table that is not
colocated, the table rows come back in at least as many responses as the
ybctids. For a colocated table, DocDB returns the table rows with the index
read, so the scan has one series of responses and no ybctid transfer.

The startup cost holds what the scan pays before it returns its first row:
the first seek and the first block of the index and of the table, the first
request of each series, and the first response's share of the charges that
grow with the rows (nexts, seeks of table rows, blocks, Storage Filters and
transferred bytes). The requests and seeks of the later responses are in the
run cost, and so is the recheck. The path records the first response's share
of its rows (`yb_startup_rows`). A `LIMIT` is therefore charged for the later
responses in proportion to the rows that it reads from them, as for an LSM
index scan.

`yb_cost_index_range_fetch()` also fills the estimates that `EXPLAIN (DEBUG)`
prints for the Index Scan: `Estimated Seeks`, `Estimated Nexts`,
`Estimated Table Roundtrips`, `Estimated Index Roundtrips`,
`Estimated Docdb Result Width`, and `Estimated Prevs`, which is zero.

`cost_index()` adds its own charges to what `ybgincostestimate()` returns, as
for every index path that it costs:

- the I/O cost of one heap page, because PostgreSQL's formula counts at least
  one page and a table in DocDB has none (the inner scan of a nested loop is
  charged that page divided by the number of outer rows);
- `cpu_tuple_cost` and the cost of the scan's filters, for each row that
  DocDB returns;
- the cost of the target list, for each row of the result.

### Where the cost goes

The steps of a scan ([What a scan does](#what-a-scan-does)) are listed here in
the order of their share of the cost of one scan: the trigram index scan for
`code = '00004321'`, one of that section's examples, run by hand on the
test's table that is not colocated. Every value of `code` has the looked-up
trigram, so the scan reads 10,000 index rows, fetches 10,000 table rows and
keeps one. The shares were measured on a build that prints the scan's cost
after each charge.

1. Fetching the table rows from DocDB: 84%. Looking up the rows by ybctid and
   returning them to the query layer is 77%, and reading the table's blocks
   is 7%.
2. Reading the index rows and sending their ybctids to the query layer: 14%.
   Finding and reading the index rows is 8%, sending the ybctids is 5%, and
   reading the index's blocks is under 1%.
3. The query layer's work on each row that DocDB returns, the recheck
   included: 2%.

Each of the three shares grows with the fetched rows or with the rows that
DocDB returns, apart from fixed parts such as the first seek, block and
request. An error in the estimate of the fetched rows therefore carries over
to the cost almost in full.

## Why the cost has a function of its own

`yb_cost_index()` does not cost ybgin index scans, for two reasons. It
derives the number of rows that a scan reads from the scan's index
conditions, and it cannot do that for a ybgin index, where that number
depends on the entry that the scan looks up. Its body also has code for what
a ybgin index scan never is or has, for example an index-only, a bitmap or a
parallel scan, and a row limit that the query layer sends to DocDB for a
`LIMIT`. A ybgin index path would need a check at each of those places.

`yb_cost_index_range_fetch()` therefore takes the number of rows from its
caller and makes only the charges listed under [Cost](#cost). To keep one
copy of each formula, the two functions call the same functions for the unit
costs of a seek and of a next, for the split of a charge between startup cost
and run cost, for the block reads, the ybctid transfer, the table fetch and
the Storage Filters, for the number of responses, and for the record of the
estimates in the path. Each function decides for itself which charges it
makes, what one block costs, and the rows and blocks that each charge applies
to. A regress test compares the two results for scans that read the same
number of rows ([Checking the model](#checking-the-model)).

A ybgin index path keeps `cost_index()` as the function that costs it, where
an LSM index path has `yb_cost_index()` instead. The reason is that
`cost_index()` does three things for every index path that it costs, so ybgin
needs no code for them: it sets the path's row estimate, marks the path as
disabled when index scans are disabled, and charges the scan's filters and
the target list. In exchange, a ybgin index scan gets the charges of
`cost_index()` that an LSM index scan does not get ([Limits](#limits)).

## Keeping the estimate in step with the scan

The estimate of the fetched rows depends on which entry the scan looks up and
on the range of lexemes that the scan reads for a prefix. A second copy of
that logic would fall behind when the scan changes, so the estimate shares
two things with the scan's code in `ybginget.c`:

- `ybginGetEntryRange()` gives the range of entries that a lookup reads: one
  entry or, for a prefix, the range of the prefix. For a range that ybgin
  cannot read, it raises the scan's error, or returns false to a caller that
  asks for no error. `ybginSetupBinds()` binds the range that the function
  returns, and the estimate sums the frequencies of the entries of the
  column's statistics in that range.
- `YBGIN_LOOKUP_ENTRY_INDEX` is the position of the looked-up entry among the
  entries that the operator class extracts. `ybginGetQueryEntryRange()`,
  which only the estimate calls, reads the entry at that position.
  `ybginSetupBinds()` asserts that the entry that it binds is at that
  position.

A change that makes the scan look up an entry at another position, as
[#13554] asks, fails that assertion in a build with assertions. The failure
tells the author of the change that `ybginGetQueryEntryRange()` has to follow
the new choice. However, no assertion checks that the function then follows
it. For the scans of the regress test, the test's Estimates comparison fails
when the function does not ([Checking the model](#checking-the-model)).

For the entry and its range, the estimate also decides some things by itself.
When the scan changes in one of them, the estimate has to change too, and no
assertion fails when it does not. The known ones are these:

- `ybginGetQueryEntryRange()` calls the operator class's extractQuery
  function itself, for the first column of the index. From what the function
  returns, it reads whether the index condition has an entry at all and
  whether the lookup is that of a range. The scan's call is in
  `ginNewScanKey()`, which needs a scan, and the planner has none.
- The estimate has its own copies of three checks for which
  `ybginSetupBinds()` raises an error: more than one index condition, in
  `ybgin_required_entry_selectivity()`, and a search mode other than the
  default and a null entry, in `ybginGetQueryEntryRange()`. If the scan
  starts to run one of those, the estimate still reads no frequency for it
  until the copy is removed.
- The estimate takes the scan to look up one entry. `ybginSetupBinds()`
  raises an error for a scan that has to look up more than one entry, and the
  estimate has no such check. If the scan starts to read the rows of two
  entries, the assertion still passes and the estimate counts the rows of
  one.
- The estimate decides which entries of the column's statistics a lookup
  reads. It compares such an entry with the looked-up entry, or with the
  bounds of a prefix's range, by `ginCompareEntries()`, and takes the lower
  bound to be in the range and the upper bound not. The scan binds the entry
  or the bounds as conditions on the index's key in DocDB. The estimate
  relies on the two giving the same entries. For a prefix, they do only if
  `ginCompareEntries()` and the index's key in DocDB order the lexemes the
  same way, which holds for the prefixes that ybgin runs: they are text in
  the C collation.
- The estimate counts a table row once for each of the row's listed lexemes
  in the range of a prefix, as the scan fetches it. A change that makes the
  scan fetch such a row once has to change the count ([#40888] is about the
  duplicate rows).

## Limits

These are the known limits of the estimate of the fetched rows.
[Rows that a scan fetches](#rows-that-a-scan-fetches) defines the terms:

- **A scan for which the estimate reads no frequency.** The scan is estimated
  to fetch only the rows that satisfy the index condition, so it is costed
  too low when the looked-up entry is frequent. Examples are a searched value
  that is a parameter of a generic plan, a searched value from another table
  for which the estimate has no average, and an indexed column without
  statistics.
- **An entry of a column without element frequencies.** An entry gets its
  frequency only from the sample values that have it, and at the default
  statistics target a column has at most 201 sample values. An entry that is
  in none of them is estimated at a frequency of zero, which is too low when
  more rows have the entry than satisfy the index condition. An entry that is
  in one histogram bound is estimated at that bound's whole share of the
  rows: at most about 1% with the 101 bounds of that target, and more for a
  column with fewer bounds. That is too high when fewer rows have the entry.
- **An element that `ANALYZE` did not list.** Every such element of a column
  gets the same estimate. It is too high for an element that very few rows
  have, and too low for one that is almost as frequent as the least frequent
  listed element.
- **A prefix.** The estimate counts only the lexemes that `ANALYZE` listed. So
  a prefix with many unlisted lexemes in its range, for example the prefix of
  a unique identifier, is estimated too low. A scan fetches a row once for
  each of the row's lexemes in the range, and the estimate is capped at the
  table's rows, so a scan that fetches more rows than the table has is
  estimated too low as well.
- **A partial index.** An entry that is more frequent among the rows that
  satisfy the index's predicate than in the whole table is estimated too low,
  and one that is less frequent among them is estimated too high.
- **The average for a searched value from another table**
  ([A searched value from another table](#a-searched-value-from-another-table)).
  The average is over the whole outer table. It is off, in either direction,
  where a condition or another join of the query leaves outer rows with a
  different mix of values.
- **Outer rows without a sample value.** Outer rows that no sample value
  stands for add nothing to the average, which is then too low. The
  statistics leave such rows where they have no histogram and the most common
  values do not cover every non-null row.
- **The default selectivity of a join condition.** The estimate is no lower
  than the rows that satisfy the index condition, which is the join condition
  here. For a `@>` or `@@` join condition, PostgreSQL estimates those rows by
  a default: for each outer row, 0.5% of the table's rows for `@>` on an
  array and for `@@` on a tsvector, and 1% for `@>` on a jsonb value. A
  nested loop whose inner scan fetches fewer rows than that for each outer
  row is costed too high.

These are the known limits of the cost for a given number of fetched rows:

- **The charges of `cost_index()`.** A ybgin index scan is charged one heap
  page, and `cpu_tuple_cost` for each row that DocDB returns. An LSM index
  scan that does the same work is charged neither.
- **A Storage Filter.** `yb_cost_index_range_fetch()` charges a Storage Filter
  on each fetched row, and `cost_index()` charges it again as a filter of the
  query layer on each row that DocDB returns. A scan with a Storage Filter is
  costed too high by the second charge.
- **A filter that reads no column of the table.** DocDB evaluates such a
  filter, for example `random() > 0.5`, on the index rows, before the fetch,
  and EXPLAIN shows it as a `Storage Index Filter`. The cost treats it as a
  Storage Filter, so the scan is also charged for the fetch of the table rows
  that the filter removes.
- **A `LIMIT`.** A `LIMIT` is charged a scan's run cost in two parts. The part
  that the path marks as spread evenly over its rows (`yb_even_run_cost`) is
  charged in proportion to the rows that the `LIMIT` reads. The rest is taken
  to be the DocDB work for the later responses, and is charged in proportion
  to the rows that the `LIMIT` reads from them. The run cost that
  `cost_index()` adds, which is the heap page and the charges for each row,
  belongs to the first part, but it is added after `ybgincostestimate()`
  returns and is not marked. A `LIMIT` on a ybgin index scan is therefore
  charged too little, by at most the first response's share of that run
  cost.

A scan that cannot run, and that the planner does not mark as disabled, is
costed like a scan that can run ([What a scan does](#what-a-scan-does),
[#39775]).

The estimate also adds to planning time. For a column without element
frequencies, the planner extracts the entries of the column's sample values
each time it reads a frequency for a ybgin index path on the column. For a
query of `yb.orig.ybgin_cost_parity` on a jsonb column or on a text column
with a trigram index, the extraction added 0.02 to 0.04 ms to the planning
time. For a join of `yb.orig.ybgin_join_cost_parity`, computing the average
for a searched value from another table added 0.05 to 0.12 ms where the
indexed column is a text or a jsonb column, and 0.01 ms or less where it is
an array or a tsvector column. The added time grows with the statistics
target and with the number of entries of a value.

## Checking the model

`yb.orig.ybgin_cost_parity`, which
`org.yb.pgsql.TestPgRegressPlannerEstimates` runs, checks the model against
what scans do. Its tables `d` and `dC` hold the same 10,000 rows; `dC` is
colocated and `d` is not. Each has a ybgin index of each operator class that
[What a scan does](#what-a-scan-does) lists, and LSM indexes on some of the
same columns and on others. The test first checks its own setup: that each
hint pins its scan, and that every scan of a query returns the same number of
rows.

The test ranks the scans of one set of queries. It runs each of those queries
once with each scan that can serve it, pinned by a hint: ybgin index scans,
LSM index scans and a sequential scan. It measures a scan's work by the rows
that the scan reads from DocDB, index rows and table rows together, and,
between two scans that read the same number of rows, by the requests that the
scan sends to DocDB. A timed run of the ranked queries, made by hand,
supports that measure: in every pair of scans of one query that differ in
work, the scan with less work was the faster one. The test makes these
comparisons, in this order:

- **Choice.** For each ranked query it prints the scan that the planner
  chooses without a hint beside the scans that did the least work. The chosen
  scan is among them in every query.
- **Ranking.** It prints the ranked queries that the cost mis-ranks: a query
  is mis-ranked where the order of two of its scans by cost contradicts their
  order by work. It expects none.
- **Band.** A second set of queries, each run with one scan, forms pairs of a
  ybgin index scan and an LSM index scan that read the same number of rows
  and return the same number, from one row to two thirds of the table. In
  each pair, the cost of the ybgin index scan is within 0.95 to 1.2 times the
  cost of the LSM index scan. The band reaches further up than down because of
  the two charges of `cost_index()` that only the ybgin index scan gets: the
  heap page and `cpu_tuple_cost` ([Limits](#limits)). The pair of each table
  that returns two thirds of the table's rows is also compared when planned
  with a `LIMIT` that needs more rows than the first response of either scan.
  In one pair of each table, the ybgin index is a partial index, and its scan
  looks up an element that every row of the table has. That pair checks the
  scaling of the frequency by the selectivity of the index's predicate.
- **Estimates.** For each ybgin index scan of the two sets,
  `Estimated Table Roundtrips` plus `Estimated Index Roundtrips` equals the
  scan's requests, and `Estimated Nexts` is within a tenth, or within two
  rows, of the rows that the scan reads.

The test ends with four queries for which the estimate reads no frequency,
each only planned. Three of them guard against a crash of the backend: a text
search with no lexeme, an array that is a parameter of a generic plan, and a
query that qualifies for a partial index by the index's predicate alone. The
other one, on a table without statistics, checks that a scan without a
frequency still gets the charges for its work in DocDB: the planner chooses
the primary key index scan, which it does not when the ybgin index scan
costs almost nothing.

`yb.orig.ybgin_misc`, which `org.yb.pgsql.TestPgRegressGin` runs, has one
more query for the estimate. It plans a text search prefix in a database
whose default collation is not C, where a scan raises an error for a prefix.
Planning has to raise no error: the estimate gets no range from
`ybginGetEntryRange()` and reads no frequency.

`yb.orig.ybgin_join_cost_parity`, which `TestPgRegressPlannerEstimates` also
runs, checks the estimate for a searched value from another table. It joins a
50-row table, on the outer side, to `d` and to `dC`. It runs each join once
with each method that the test lists for it, pinned by hints, out of these:

- a nested loop whose inner side is a ybgin index scan or an LSM index scan
- a nested loop whose inner side is a sequential scan
- a batched nested loop whose inner side is an LSM index scan
- a hash join

Like `yb.orig.ybgin_cost_parity`, it first checks its own setup: that each
hint pins its method, and that the methods of a join return the same rows. It
measures the work of a method by the method's requests and by the rows that
the method reads from DocDB. The test's header says, for each join, which of
the two is compared first, and why. The test makes these comparisons:

- **Choice.** It prints the method that the planner chooses with only the
  join order pinned, beside the methods that did the least work. The chosen
  method is among them in every join. The test's database sets
  `yb_prefer_bnl` and `enable_memoize` off, so the choice is made with those
  settings.
- **Ranking.** It prints the joins that the cost mis-ranks, and expects none.
- **Estimates.** For the joins in which every outer row starts an inner scan
  and every inner scan runs to its end, it prints the ybgin index scans that
  read more than 1.1 times the rows that their `Estimated Nexts` predicts,
  and expects none.

No output of these tests depends on the parts of the model in this list, so
the tests do not show a change that breaks one of them. These are the known
ones. Where a test of a part needs something that the test's tables do not
have, the item says what:

- **The non-null fraction.** An entry's frequency is scaled by the indexed
  column's fraction of non-null rows. The factor is 1 in the test. A test
  needs an indexed column with NULLs.
- **The cap for an element that is not listed.** A test of the 0.5% cap needs
  a column for which `ANALYZE` stores a minimum element frequency above 1%.
- **A looked-up entry that is null.** The estimate reads no frequency for a
  searched array whose first element is NULL. A test that fails without that
  check needs an array whose element type is passed by reference.
- **Cases that no query of the test has.** A search mode other than the
  default and a searched constant that is NULL, for which the estimate reads
  no frequency, and a prefix without a greater string, whose range ends at
  the end of the index.
- **The permission checks.** They are made before the estimate runs the
  operator class's functions on the statistics that it reads. A test needs a
  second role.
- **The recheck charge.** It is too small to change a ranking or to move a
  pair out of the band.
- **The cap of a prefix's estimate at the table's rows.** A test needs rows
  with two lexemes in the range of one prefix.

Run both parity tests after a change to the entry that a scan looks up, to
the estimate of the fetched rows, to `yb_cost_index_range_fetch()` or to a
charge that `yb_cost_index()` makes for a secondary index scan.
`TestPgRegressPlannerEstimates` runs only on a release build, which compiles
out the assertion of `ybginSetupBinds()`. A pair that leaves the band after a
change to `yb_cost_index()` means that the change added or changed a charge
there and not in `yb_cost_index_range_fetch()`. If a ybgin index scan does
that work too, `yb_cost_index_range_fetch()` needs the same charge.

[#13554]: https://github.com/yugabyte/yugabyte-db/issues/13554
[#39775]: https://github.com/yugabyte/yugabyte-db/issues/39775
[#40888]: https://github.com/yugabyte/yugabyte-db/issues/40888
