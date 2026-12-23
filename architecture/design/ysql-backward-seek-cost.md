# Costing the seeks of a backward index scan in YSQL

## Introduction

A seek takes longer in a backward index scan than in a forward one. The
RocksDB in YugabyteDB has no backward seek, so a backward scan reaches a key by
seeking forward past the key and stepping back one entry. The seek positions
the iterator of every SST file of the tablet, and the step back positions all
but one of those iterators a second time. A seek of a forward scan moves only
the iterators that are behind the target. In the measurements below a backward
distinct index scan took 1.3 to 3.8 times as long as the forward scan of the
same index, although the backward scan makes the same number of seeks and fewer
steps between them.

The cost model adds a fixed cost of 0.25 to each seek of a backward scan.
Without the charge the model estimates a backward distinct index scan as
cheaper than the forward one, and the planner picks the backward scan for a
`SELECT DISTINCT` that has no `ORDER BY` (#41346).

The charge is a constant because the extra time of a backward seek follows the
number of SST files, which the planner does not know, and does not follow the
size of the index. The value is the round number next to the charge with the
smallest worst-case slowdown from a wrong plan choice at 1, 2 and 4 SST files,
about 1.8 times.

This document records what the model charges, why a backward seek takes
longer, the measurements behind the value, how the value was chosen, what the
measurements leave out, and how to redo them.

## The model

`yb_cost_index()` in `src/postgres/src/backend/optimizer/path/costsize.c` adds,
for a backward index scan:

```
num_backward_seeks * YB_BACKWARD_SEEK_EXTRA_CPU_CYCLES * cpu_operator_cost
```

`YB_BACKWARD_SEEK_EXTRA_CPU_CYCLES` is 100, defined in
`src/postgres/src/include/optimizer/cost.h`. At the default `cpu_operator_cost`
of 0.0025 the charge is 0.25 for each backward seek. There is no GUC for it.
For scale, on an index of 1,000,000 rows the model costs the seek itself at
about 0.10, a next at 0.05 and a prev at 0.0675.

`num_backward_seeks` counts:

- Every seek of the scan: the seek that starts the scan, the seek to each
  range or `IN` list value of the index conditions, and each skip of a distinct
  index scan that leaves a group with a seek.
- For a distinct index scan, each skip that leaves a group from the group's
  first row. DocDB sends that skip through `PreparePrev()` as well. With the
  fast backward scan a next onto the row replaces the seek, and the model
  counts that next and the prev after it.
- With the fast backward scan off (the `use_fast_backward_scan` tserver flag),
  one more for each row that a scan other than a distinct index scan reads,
  because DocDB then seeks back to the first key-value pair of the row before
  it steps to the previous row.

The charge is divided between startup cost and run cost by the fraction of the
scan that the first batch covers, as the seek, next and prev costs are. The
seek that starts each page after the first is not charged, because the
roundtrip of the page is far larger.

## Why a backward seek takes longer

`HybridScanChoices::SeekToCurrentTarget()` in
`src/yb/docdb/hybrid_scan_choices.cc` moves a scan to its next target key. A
forward scan calls `IntentAwareIterator::SeekForward()`. A backward scan calls
`IntentAwareIterator::SeekPrevDocKey()`, which goes through `PreparePrev()` in
`src/yb/docdb/intent_aware_iterator.cc`: a forward seek to the first key past
the target, then `Prev()`.

RocksDB reads a tablet through a merging iterator that has one child iterator
for each SST file and memtable. `MergingIteratorBase::Seek()` in
`src/yb/rocksdb/table/merger.cc` has two paths. While the merging iterator
moves forward and the target is past the current key, `Seek()` moves only the
children that are behind the target. Otherwise `Seek()` seeks every child. A
backward scan always takes the second path: its target is before the current
key, and the `Prev()` before the seek left the merging iterator in the reverse
direction. The `Prev()` after the seek changes the direction once more, and on
a change of direction `MergingIteratorBase::Prev()` seeks every child but the
current one to the current key and steps each of them back. A backward seek is
therefore a seek of every child, a second seek of every child but one, and a
step back. #41549 proposes dropping the second round of seeks. Its CPU profile
of a backward distinct index scan at 4 SST files has 49% of the read time in
the first round of seeks and 31% in the second.

The steps of the two directions differ as well. A forward skip tries two nexts
and seeks only when the next group is farther, so a forward distinct index scan
leaves a group of four or more rows with one seek and three nexts. A backward
distinct index scan leaves a group of two or more rows with one seek and two
prevs. Actual counts of the scans measured below, from
`EXPLAIN (ANALYZE, DIST, DEBUG)`, the same at 1, 2 and 4 SST files:

| rows per group | groups | seeks, either direction | nexts, forward | prevs, backward |
| ---: | ---: | ---: | ---: | ---: |
| 4 | 250,000 | 250,245 | 750,244 | 500,489 |
| 10 | 100,000 | 100,098 | 300,097 | 200,195 |
| 100 | 10,000 | 10,010 | 30,009 | 20,019 |

The seeks above the group count are the seeks that start each page. The model
costs three nexts at 0.150 and two prevs at 0.135, so without the charge the
backward scan is estimated 0.015 per group cheaper than the forward scan.

## Measurements

Taken 2026-12-21 on a laptop: Apple M5 Pro (18 cores), macOS 26.7, one node,
RF1, a release build of master at `21a23f2f052e19eacef0272d063ef18410168ce5`
with a draft of the charge. Every plan was forced, so the times do not depend
on the cost model.

Method: colocated databases, so that all tables of a database are in one tablet
and the tablet's SST file count can be set. Each table is
`(id int, k int, PRIMARY KEY (id ASC))` with an index on `(k ASC)`, analyzed.
Every value of `k` has the same number of rows: 4, 10 or 100 in the tables of
1,000,000 rows. The file count was set by loading the rows in batches and
flushing the tablet after each batch with `yb-ts-cli flush_tablet`, or by
compacting the tablet to one file with `yb-ts-cli compact_tablet`, and
confirmed by listing the tablet's data directory before and after each run. In
the databases with several files the first file holds most of the rows: 186 and
14 MB in the 2-file database, and 145, 26, 17 and 11 MB in the 4-file one.

Four plans of `SELECT DISTINCT k FROM t` were timed:

- **forward:** `ORDER BY k`, a Distinct Index Only Scan.
- **backward:** `ORDER BY k DESC` with `enable_sort` off and a
  `Set(yb_fetch_row_limit 16)` hint, a Distinct Index Only Scan Backward. The
  hint changes the page size that the planner assumes and not the page size of
  the execution, and keeps the planner from the plain backward scan.
- **plain backward:** `ORDER BY k DESC` with `yb_enable_distinct_pushdown`,
  `enable_sort` and `enable_hashagg` off, an Index Only Scan Backward that
  reads every row and a Unique that removes the duplicates.
- **forward + Sort:** the forward query as a subquery with `OFFSET 0` and an
  outer `ORDER BY k DESC`, a Sort whose input is the forward Distinct Index
  Only Scan.

Each cell is `EXPLAIN (ANALYZE, DIST, TIMING OFF)` run six times in one session
with `max_parallel_workers_per_gather` at 0, and the fastest Execution Time of
the last five runs. Ratios and differences are computed from the unrounded
times. A distinct index scan made 245, 98 and 10 read requests for groups of 4,
10 and 100 rows in either direction, and the plain backward scan made 977.

### Group size and SST file count

Execution time in milliseconds on an index of 1,000,000 rows. The extra time
for each backward seek is the backward time less the forward time, divided by
the number of groups, in microseconds. It includes two prevs in place of three
nexts, so it is not the extra time of the seek alone:

| rows per group | SST files | forward | backward | plain backward | forward + Sort | extra for each backward seek | backward / forward |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 1 | 128.2 | 183.8 | 252.2 | 159.9 | 0.22 | 1.4 |
| 4 | 2 | 131.5 | 357.9 | 257.2 | 162.5 | 0.91 | 2.7 |
| 4 | 4 | 147.6 | 561.9 | 278.7 | 176.9 | 1.66 | 3.8 |
| 10 | 1 | 56.3 | 76.6 | 253.7 | 65.4 | 0.20 | 1.4 |
| 10 | 2 | 56.2 | 145.9 | 260.0 | 66.6 | 0.90 | 2.6 |
| 10 | 4 | 85.7 | 238.4 | 275.9 | 97.4 | 1.53 | 2.8 |
| 100 | 1 | 7.4 | 10.0 | 254.6 | 8.6 | 0.26 | 1.3 |
| 100 | 2 | 10.3 | 17.0 | 270.2 | 11.6 | 0.67 | 1.6 |
| 100 | 4 | 15.6 | 29.1 | 281.3 | 16.5 | 1.35 | 1.9 |

The same queries with a `LIMIT` of 10% and 30% of the groups, in milliseconds:

| rows per group | SST files | backward, 10% | backward, 30% | backward, no LIMIT | forward + Sort, 10% | forward + Sort, 30% | forward + Sort, no LIMIT |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 1 | 18.4 | 55.6 | 183.8 | 136.8 | 152.9 | 159.9 |
| 4 | 2 | 36.1 | 108.9 | 357.9 | 139.7 | 154.3 | 162.5 |
| 4 | 4 | 56.5 | 175.7 | 561.9 | 155.5 | 167.6 | 176.9 |
| 10 | 1 | 8.0 | 23.4 | 76.6 | 58.8 | 67.5 | 65.4 |
| 10 | 2 | 15.0 | 44.1 | 145.9 | 58.7 | 64.1 | 66.6 |
| 10 | 4 | 24.4 | 72.0 | 238.4 | 89.0 | 94.0 | 97.4 |
| 100 | 1 | 1.2 | 2.9 | 10.0 | 7.8 | 8.3 | 8.6 |
| 100 | 2 | 1.8 | 4.9 | 17.0 | 10.8 | 11.3 | 11.6 |
| 100 | 4 | 2.9 | 8.6 | 29.1 | 15.7 | 15.9 | 16.5 |

The time of the backward distinct index scan is proportional to the `LIMIT`:
at 30% it took 0.29 to 0.31 of its time with no `LIMIT`. The plain backward
scan, which the table leaves out, is proportional in the same way, 0.30 to
0.31. The forward + Sort plan
reads every group whatever the `LIMIT`, and at 10% it still took 0.86 to 0.95
of its time with no `LIMIT`.

### Index size

Tables of 100,000, 1,000,000 and 10,000,000 rows with 10 rows for each value of
`k`, in one database. The three tables were timed at 1 SST file, again after 4%
more rows and a flush, and again after another 4% and a flush. Time for each
group in microseconds:

| SST files | index rows | forward | backward | extra for each backward seek |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 100,000 | 0.55 | 0.76 | 0.21 |
| 1 | 1,000,000 | 0.54 | 0.76 | 0.22 |
| 1 | 10,000,000 | 0.54 | 0.77 | 0.23 |
| 2 | 100,000 | 0.71 | 1.26 | 0.55 |
| 2 | 1,000,000 | 0.72 | 1.31 | 0.59 |
| 2 | 10,000,000 | 0.72 | 1.29 | 0.57 |
| 3 | 100,000 | 0.61 | 1.95 | 1.34 |
| 3 | 1,000,000 | 0.63 | 1.83 | 1.20 |
| 3 | 10,000,000 | 0.65 | 1.75 | 1.10 |

### An IN list

`SELECT k FROM t WHERE k IN (...) ORDER BY k` and `ORDER BY k DESC` with 5,000
values, on the table with 10 rows for each value, as an Index Only Scan. Either
direction made 5,048 seeks and 49 read requests. The forward scan made 60,046
nexts and the backward scan 55,096 prevs.

| SST files | forward, ms | backward, ms | difference for each seek, microseconds |
| ---: | ---: | ---: | ---: |
| 1 | 15.4 | 18.5 | 0.62 |
| 2 | 16.5 | 22.7 | 1.23 |
| 4 | 19.9 | 29.7 | 1.95 |

The difference for each seek includes 11 prevs in place of 12 nexts, so it is
not the extra time of the seek alone.

### What the measurements establish

- **The forward distinct index scan is faster than the backward one in every
  cell.** No group size, file count or index size has the backward scan ahead.
  Without the charge the model has the backward scan cheaper for every group of
  four or more rows.
- **The extra time of a backward seek does not follow the index size.** An
  index 100 times larger changed it by +10% at 1 SST file, +4% at 2 and -18% at
  3. The cost of a seek in the model grows with the logarithm of the index
  rows, by 22% from 100,000 rows to 10,000,000.
- **The extra time follows the SST file count.** It was 0.20 to 0.26
  microseconds at 1 file, 0.55 to 0.91 at 2, 1.10 to 1.34 at 3 and 1.35 to 1.66
  at 4. How the rows are spread over the files matters as well: at 2 files the
  three tables whose second file held 4% of the rows had 0.55 to 0.59, and the
  tables of the 2-file database had 0.67 to 0.91.
- **Between group sizes the extra time differs by about a quarter** at one
  file count, and at 2 and 4 files it is lower for larger groups. A cost for
  each seek takes it as the same at every group size.
- **The forward scan slows down with the file count by less.** From 1 file to 4
  the forward time grew 1.15 to 2.1 times and the backward time 2.9 to 3.1
  times.
- **A seek between `IN` list values takes longer backward as well**, and the
  difference grows with the file count as in the distinct index scan of the
  same table: 0.62, 1.23 and 1.95 microseconds at 1, 2 and 4 files, against
  0.20, 0.90 and 1.53. The charge applies to every seek of a backward scan for
  that reason, not only to the skips of a distinct index scan.

## How the value was chosen

### A constant for each seek

The model costs a prev as a multiple of the iterator step of a next
(`yb_prev_cost_factor`). The matching form for a backward seek would be a
multiple of the seek cost, and the measurements do not support it. The seek
cost grows with the logarithm of the index rows, by 22% from 100,000 rows to
10,000,000, and the extra time of a backward seek does not follow the index
size. The seek cost also multiplies by the SST file count, which the extra time
does follow, but the planner has no file count: the seek cost uses the constant
`YB_DEFAULT_NUM_SST_FILES_PER_TABLE` of 3 for every index, so a multiple would
not follow the file count either.

### No single value fits

The time of a plan converts to cost at a different ratio for each plan the
backward scan competes with. At 1 SST file the forward distinct index scan is
estimated at 0.50 to 0.53 cost units for each microsecond it took, and the
plain backward scan at 0.37. At those ratios the extra time of a backward seek
is worth about 0.1 at 1 file, 0.2 to 0.45 at 2 files and 0.5 to 0.8 at 4.

### The plan choices the charge decides

With no `ORDER BY`, any charge above 0.015 makes the forward distinct index
scan the cheaper direction, which is the faster one.

With `ORDER BY ... DESC` and no `LIMIT`, a charge of 0.12 or more makes the
model pick the forward + Sort plan. That plan was the fastest in every cell:
the backward distinct index scan took 1.15 to 3.2 times as long.

With `ORDER BY ... DESC` and a `LIMIT`, three plans compete and the charge
sets two thresholds:

- **Group size.** The plain backward scan takes time in proportion to the rows
  in a group and the backward distinct index scan does not, so the plain scan
  is faster below some group size.
- **`LIMIT`.** The forward + Sort plan takes nearly the same time at any
  `LIMIT`, so it is faster above some fraction of the groups.

Where each threshold lies by the measured times:

| SST files | plain backward scan faster below, rows per group | forward + Sort faster above, 10 rows per group | forward + Sort faster above, 100 rows per group |
| ---: | ---: | ---: | ---: |
| 1 | 2.9 | 86% | 86% |
| 2 | 5.6 | 45% | 68% |
| 4 | 8.1 | 40% | 56% |

Where the model puts each threshold for a candidate charge, and the worst
slowdown that follows. The slowdown is the time of the plan the model picks
divided by the time of the fastest plan. It is taken over every `LIMIT` from 1%
to 100% of the groups for 10 and 100 rows in a group, and over the group sizes
between the model's threshold and the measured one:

| charge | plain backward scan picked below, rows per group | forward + Sort picked above, 10 rows per group | forward + Sort picked above, 100 rows per group | worst slowdown, 1 SST file | worst slowdown, 2 SST files | worst slowdown, 4 SST files |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 2.7 | never | never | 1.17 | 2.19 | 2.97 |
| 0.10 | 3.8 | 100% | 97% | 1.29 | 2.17 | 2.42 |
| 0.15 | 4.3 | 88% | 87% | 1.48 | 1.92 | 2.14 |
| 0.20 | 4.8 | 78% | 79% | 1.66 | 1.71 | 1.91 |
| **0.25** | 5.4 | 71% | 73% | 1.84 | 1.56 | 1.74 |
| 0.30 | 5.9 | 64% | 67% | 2.02 | 1.41 | 1.57 |
| 0.35 | 6.4 | 59% | 63% | 2.20 | 1.30 | 1.45 |
| 0.45 | 7.5 | 51% | 55% | 2.57 | 1.34 | 1.26 |
| 0.60 | 9.1 | 42% | 46% | 3.11 | 1.63 | 1.20 |

The best charge for one file count is 0 at 1 file (1.17), 0.38 at 2 files
(1.23) and 0.54 at 4 files (1.13). The charge with the smallest worst case
over all three is 0.24, at 1.80, and the model uses 0.25. A charge of 0.42
would be the best for 2 and 4 files (1.30) and would cost 2.46 at 1 file. A
tablet has one file after a full compaction and gains a file with each flush
until a compaction merges them, so neither end of the range can be left out.

The table rests on these inputs:

- **Estimated costs** of the forward distinct index scan, of the forward +
  Sort plan at each `LIMIT`, and of the plain backward scan are read from the
  plans of the 1-file database. The cost of the backward distinct index
  scan is computed from the forward scan's cost: 0.015 less for each group,
  plus the charge.
- **Times and costs of the two backward plans with a `LIMIT`** are taken as
  proportional to the `LIMIT`, and the forward + Sort plan is interpolated
  between its values at 10%, 30% and no `LIMIT`.
- **The time of the backward distinct index scan for each group** is taken as
  the same at every group size when the group-size threshold is computed. It
  was 0.74 to 1.00 microseconds from 4 to 100 rows at 1 file.

## What the measurements leave out

Every measurement above is an Index Only Scan of a range-sharded secondary
index in a colocated database with one tablet, with the fast backward scan on
and no concurrent writes. The statements below about the other cases are
according to the code and are not timed.

- **A hash-sharded index.** DocDB uses the same `HybridScanChoices` code for
  hash-sharded and range-sharded keys, so a backward seek does the same work.
  The planner gives a scan of a hash-sharded index a sort order only when
  every hash column is bound to a constant or to an `IN` list that a merge scan
  reads as separate streams, or when the query orders by `yb_hash_code()` of
  the hash columns or equates it to a constant. A `SELECT DISTINCT` of a hash
  column with none of these has no backward path.
- **A table that is not colocated.** The code path is the same. What differs
  is which SST files a scan reads. The one tablet of a colocated database holds
  every colocated table, so the file count is the tablet's and a write to any
  of those tables can add a file. An index that is not colocated has its own
  tablets, and a scan of it reads only the files of those tablets. Every file
  of the measured databases held rows of every table, so a file without rows of
  the scanned index was not measured.
- **An Index Scan that fetches table rows.** The charge counts the seeks in the
  index. DocDB fetches the table rows by their keys through a separate
  iterator, which does not go through `PreparePrev()`, so the table fetch costs
  the same in either direction, in DocDB and in the model.
- **A scan of the primary key.** The primary key index is the table, and a
  backward scan of it goes through `PreparePrev()` like a scan of a secondary
  index. The model applies the same charge.
- **The fast backward scan off.** For a scan other than a distinct index scan
  the model counts one more backward seek for each row read. The time of that
  seek was not measured.
- **Concurrent writes.** The active memtable is always a child of the merging
  iterator. With writes it has entries to seek, and each memtable that is being
  flushed is one more child. While a transaction is running on the tablet,
  `PreparePrev()` also positions the iterator of the intents RocksDB.
- **More than 4 SST files.**

`yb.orig.seeknext_estimate` in `org.yb.pgsql.TestPgRegressPlannerEstimates`
compares the estimated seeks, nexts and prevs of backward distinct index scans
with the actual counts, for a secondary index with and without the table fetch
and for a primary key prefix, each on a colocated table and on a table that is
not colocated. It has no backward scan of a hash-sharded index.

## When to recalibrate

Recalibrate when any of the following changes:

- **How DocDB positions a backward scan**: a change to `PreparePrev()` or to
  the seeks of the merging iterator, such as the removal of the second round of
  seeks in `MergingIteratorBase::Prev()` (#41549), or a backward seek in
  RocksDB.
- **What the planner knows about SST files.** With a file count (#19650) the
  constant becomes a function of the count.
- **The seek, next or prev costs** of the model (`yb_seek_cost_factor`,
  `yb_prev_cost_factor`, `yb_docdb_next_cpu_cycles`,
  `yb_docdb_merge_cpu_cycles`), or the cost of a Sort, because the charge was
  chosen against the plans that those costs produce.
- **The compaction policy**, if it changes how many SST files a tablet usually
  has.

## How to recalibrate

1. Create a single-node cluster and a colocated database. Create tables with
   an index on a column that has a fixed number of rows for each value, for
   several group sizes from 4 to 100, and analyze them.
2. Set the SST file count of the tablet: compact it to one file with
   `yb-ts-cli compact_tablet`, then add rows and run `yb-ts-cli flush_tablet`
   once for each further file. List the `.sst` files in the tablet's data
   directory before and after each run, because a background compaction
   changes the count.
3. At each file count, time the four plans of the Measurements section for
   each table, with no `LIMIT` and with a `LIMIT` of 10% and 30% of the groups.
   Check the plan in every output.
4. Run each query at least six times and take the fastest run after the first.
5. Run each distinct index scan once with `EXPLAIN (ANALYZE, DIST, DEBUG)` and
   check that a group costs one seek and three nexts forward and one seek and
   two prevs backward. Other counts mean that DocDB moves between groups
   differently and the charge may need a different shape.
6. Divide the backward time less the forward time by the number of groups.
   Repeat on an index 10 and 100 times larger to check that the result still
   does not follow the index size.
7. Read the estimated cost of each plan from the same outputs. For each
   candidate charge work out which plan the model picks at each `LIMIT` and
   group size, and divide that plan's time by the time of the fastest plan.
   Take the charge with the smallest worst case over the file counts.
8. Run `org.yb.pgsql.TestPgRegressPlannerEstimates` and
   `org.yb.pgsql.TestPgRegressDistinctPushdown`.

A different value moves the choice between a backward index scan and a Sort,
so the expected output of every regress test with a backward index scan needs
review after a change.

## Future direction

Giving the planner the SST file count (#19650) would allow a charge for each
file count: about 0 at one file and 0.4 to 0.55 at two to four. By the table
above that lowers the worst slowdown from about 1.8 to about 1.2 times. The
cost of a forward seek multiplies by the file count, while the forward scans
measured here slowed down 1.15 to 2.1 times from 1 file to 4, so the seek cost
needs recalibrating before the count is used.

Dropping the second round of seeks in DocDB (#41549) would remove up to 31% of
the read time of a backward distinct index scan at 4 SST files and 4 rows in a
group. The backward scan would still take more than twice the forward time
there, so the charge would become smaller and would not go away.
