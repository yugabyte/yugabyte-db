# Costing the seeks of a backward index scan in YSQL

## Introduction

A seek takes longer in a backward index scan than in a forward one. The
RocksDB in YugabyteDB has no backward seek, so a backward scan reaches a key by
seeking forward past the key and stepping back one entry. The seek positions
the iterators of the tablet's SST files, and the step back positions all but
one of those iterators a second time. A seek of a forward scan moves only the
iterators that are behind the target. In the measurements below a backward
distinct index scan took 1.3 to 3.8 times as long as the forward scan of the
same index, although the backward scan makes the same number of seeks and fewer
steps between them.

The cost model adds a fixed cost of 0.25 for each time a backward scan seeks to
a key and steps back. Without the charge the model estimates a backward
distinct index scan as cheaper than the forward one where a group has four or
more rows, and the planner picks the backward scan for a `SELECT DISTINCT` that
has no `ORDER BY` (#41346).

The charge is a constant. The other form considered was a multiple of the seek
cost. The two forms charge nearly the same, because the model's seek cost
differs between indexes only by the logarithm of the index rows: a multiple
that charges 0.25 at 1,000,000 index rows would charge 0.23 at 100,000 and 0.27
at 10,000,000. The extra time of a backward seek did not follow the index size,
so a multiple would fit no better, and the simpler form was taken.

The extra time grows with the number of SST files of the tablet, which the
planner does not know. The value is therefore a compromise over 1, 2 and 4 SST
files. The charge with the smallest worst-case slowdown from a wrong plan
choice is 0.24, at about 1.8 times, and the model uses the round number next to
it.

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

`num_backward_seeks` counts the moves that DocDB makes through
`PreparePrev()`:

- The seeks of the scan: the seek that starts the scan, the seek to each range
  or `IN` list value of the index conditions, and each skip of a distinct index
  scan that leaves a group with a seek. The seek that starts each page after
  the first is not counted, because the roundtrip of the page is far larger.
- For a distinct index scan, each skip from a row that is the first of its
  group in key order, as in a group of one row. With the fast backward scan a
  next onto that row replaces the seek of the skip, and the model counts that
  next and the prev after it.
- With the fast backward scan off (the `use_fast_backward_scan` tserver flag),
  one more for each row that a scan other than a distinct index scan reads.
  DocDB then reads each row forward and seeks back to the row's first
  key-value pair, and the step to the previous row follows that seek.

The charge is divided between startup cost and run cost by the fraction of the
scan that the first batch covers.

## Why a backward seek takes longer

`HybridScanChoices::SeekToCurrentTarget()` in
`src/yb/docdb/hybrid_scan_choices.cc` moves a scan to its next target key. A
forward scan calls `IntentAwareIterator::SeekForward()`. A backward scan calls
`IntentAwareIterator::SeekPrevDocKey()`, which goes through `PreparePrev()` in
`src/yb/docdb/intent_aware_iterator.cc`: a forward seek to the first key past
the target, then `Prev()`.

RocksDB reads a tablet through a merging iterator that has one child iterator
for the active memtable, one for each immutable memtable that waits for its
flush and one for each SST file. A scan with a condition on the key columns can
have fewer children, because DocDB leaves out the SST files that the key bounds
of the condition or a bloom filter rule out.

The merging iterator keeps the children in a heap that is ordered by their
current keys. `MergingIteratorBase::Seek()` in
`src/yb/rocksdb/table/merger.cc` moves the children in one of two ways. While
the merging iterator moves forward and the target is past the current key,
`Seek()` seeks only the children that stand before the target, and keeps the
heap. When the target is before the current key, or the merging iterator moves
in the reverse direction, `Seek()` seeks every child and builds the heap again.

A seek of a backward scan always goes the second way: its target is before the
current key, and the `Prev()` before the seek left the merging iterator in the
reverse direction. The `Prev()` after the seek changes the direction once more.
On a change of direction `MergingIteratorBase::Prev()` seeks every child but
the current one to the current key, moves each of them to its last entry before
that key, and builds the heap again.

The list counts the child seeks that one seek of a scan makes, with N children:

- **Forward:** one for each child that stands before the target. That is at
  least the current child, and all N when every child holds an entry from the
  current key up to the target.
- **Backward:** N in `Seek()` and N - 1 in `Prev()`.

A backward seek therefore makes 2N - 1 child seeks, N - 1 to 2N - 2 more than a
forward seek, and builds the heap twice. A tablet with one SST file and no
unflushed writes has two children, the file and the empty active memtable, so a
backward seek seeks the SST file once there, as a forward seek does. Each
further SST file among the children adds two child seeks to a backward seek,
whether or not the file holds entries of the scanned index.

Two more differences come from the code and were not timed apart from the seek:

- **The skip from the first row of a group** (the second bullet of "The
  model") makes no `Seek()` with the fast backward scan, and still changes the
  direction twice. The next reverses the merging iterator to forward and the
  prev reverses it back, and each reversal seeks the N - 1 other children.
- **The bloom filter check at a seek.** A forward scan that seeks to fixed
  values of the bloom filter key, as for an `IN` list, checks the bloom filter
  of an SST file before it seeks the file's iterator, and does not seek a file
  that the filter rejects. A backward scan does not make that check. The bloom
  filter key is the hash columns, or the first range column of a key without
  hash columns.

#41549 proposes dropping the N - 1 child seeks in `Prev()`. Its CPU profile of
a backward distinct index scan at 4 SST files has 49% of the read time in
`Seek()` and 31% in the child seeks of `Prev()`.

The steps of the two directions differ as well. A forward distinct index scan
steps off the row it read with a next, tries two more nexts
(`max_nexts_to_avoid_seek`), and seeks when the next group is farther, so it
leaves a group of four or more rows with three nexts and one seek. A backward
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
and share its SST files. Each table is `(id int, k int, PRIMARY KEY (id ASC))`
with an index on `(k ASC)`, analyzed. Every value of `k` has the same number of
rows: 4, 10 or 100 in the tables of 1,000,000 rows.

Three databases hold those three tables at 1, 2 and 4 SST files. Each also
holds other tables, among them a copy of the table of #41346 with its indexes,
and the file sizes below include them. The 1-file database was compacted with
`yb-ts-cli compact_tablet`. The files of the other two are what the flushes
during the load (`yb-ts-cli flush_tablet`) and the compactions after them left:
186 and 14 MB in the 2-file database, and 145, 26, 17 and 11 MB in the 4-file
one.

The files do not all hold entries of every index. The table has the share of
each index's entries in each file, read with `sst_dump` after the runs, with
the files in the order of the sizes above. A file that holds entries of an
index holds them from the whole range of `k`:

| SST files | rows per group | share of the index entries in each file |
| ---: | ---: | :--- |
| 2 | 4 | 100%, 0 |
| 2 | 10 | 100%, 0 |
| 2 | 100 | 67%, 33% |
| 4 | 4 | 70%, 10%, 0, 20% |
| 4 | 10 | 55%, 45%, 0, 0 |
| 4 | 100 | 50%, 5%, 40%, 5% |

Four plans of `SELECT DISTINCT k FROM t` were timed:

- **forward:** `ORDER BY k`, a Distinct Index Only Scan.
- **backward:** `ORDER BY k DESC` with `enable_sort` off and a
  `Set(yb_fetch_row_limit 16)` hint, a Distinct Index Only Scan Backward. The
  hint changes the page size that the planner assumes and not the page size of
  the execution. With the smaller page the planner estimates many more read
  requests for the plain backward scan, which fetches every row, and keeps the
  distinct index scan.
- **plain backward:** `ORDER BY k DESC` with `yb_enable_distinct_pushdown`,
  `enable_sort` and `enable_hashagg` off, an Index Only Scan Backward that
  reads every row and a Unique that removes the duplicates.
- **forward + Sort:** the forward query as a subquery with `OFFSET 0` and an
  outer `ORDER BY k DESC`, a Sort whose input is the forward distinct plan.
  With no `LIMIT` the Sort spilled to disk for 4 rows in a group (250,000
  groups) and ran in memory for the other two tables. With a `LIMIT` it was a
  top-N sort in memory for every table.

Each time is the fastest Execution Time of `EXPLAIN (ANALYZE, DIST, TIMING
OFF)` over the runs after the first. A query ran six times in one session, and
five to eight times in "Index size", with `max_parallel_workers_per_gather` at
0. Ratios and differences are computed from the unrounded times.

A distinct index scan made 245, 98 and 10 read requests for groups of 4, 10 and
100 rows in either direction, and the plain backward scan made 977.

### Group size and SST file count

Execution time in milliseconds on an index of 1,000,000 rows. The extra time
for each backward seek is the backward time less the forward time, divided by
the number of groups, in microseconds. This document calls it the extra time
of a backward seek, although it also includes two prevs in place of three
nexts:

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
scan, which the table leaves out, is proportional in the same way, at 0.30. The
forward + Sort plan reads every group whatever the `LIMIT`, and at 10% it still
took 0.86 to 0.95 of its time with no `LIMIT`.

### Index size

Tables of 100,000, 1,000,000 and 10,000,000 rows with 10 rows for each value of
`k`, in one database. The three tables were timed three times:

- **1 SST file**, after a compaction.
- **3 SST files**, after 4% more rows in each table and a flush. What each of
  the three files held was not recorded.
- **2 SST files**, after another 4% and a flush. A compaction had merged the
  added rows into a second file, which holds 7% of the entries of each index.

Time for each group in microseconds, by the index rows at 1 SST file:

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

These runs used `EXPLAIN (ANALYZE, DIST, DEBUG)` with timing on, five runs for
each direction. The table has the fastest Execution Time after the first run,
in milliseconds, and the difference divided by the seeks:

| SST files | forward | backward | difference for each seek, microseconds |
| ---: | ---: | ---: | ---: |
| 1 | 25.8 | 28.8 | 0.61 |
| 2 | 27.0 | 33.2 | 1.24 |
| 4 | 30.2 | 40.3 | 1.99 |

The difference for each seek is not the extra time of the seek alone. It
includes 11 prevs in place of 12 nexts. It also includes the bloom filters,
which only the forward scan used: it checked 5,048, 7,826 and 15,911 filters at
1, 2 and 4 files, and 0, 2,739 and 5,757 of the checks rejected a file.

### What the measurements establish

The charge rests on these results:

- **The forward distinct index scan was faster than the backward one in every
  cell.** Without the charge the model has the backward scan cheaper for every
  group of four or more rows.
- **The extra time of a backward seek follows the SST file count of the
  tablet.** It was 0.20 to 0.26 microseconds at 1 file, 0.55 to 0.91 at 2, 1.10
  to 1.34 at 3 and 1.35 to 1.66 at 4.
- **A file adds to the extra time whether or not it holds entries of the
  scanned index.** The second file of the 2-file database holds no entries of
  the indexes with 4 and 10 rows in a group. Their extra time was 0.22 and 0.20
  microseconds at 1 file and 0.91 and 0.90 at 2, and their forward time for
  each group changed by 0.013 or less.
- **The extra time does not follow the index size.** An index 100 times larger
  changed it by +8% at 1 SST file, +4% at 2 and -18% at 3. The forward time for
  each group changed by -1%, +1% and +6%.
- **Between group sizes the extra time differs by 1.2 to 1.35 times** at the
  same file count, and at 2 and 4 files it is lower for the larger groups. A
  cost for each seek takes it as the same at every group size.
- **The forward scan slows down with the file count by less.** From 1 file to 4
  the forward time grew 1.15 to 2.1 times and the backward time 2.9 to 3.1
  times. From 1 file to 2 the forward time for each group grew by 0.29
  microseconds for the index that has entries in the second file, and by 0.013
  or less for the other two.
- **A seek between `IN` list values takes longer backward as well**, and the
  difference grows with the file count as in the distinct index scan of the
  same table: 0.61, 1.24 and 1.99 microseconds at 1, 2 and 4 files, against
  0.20, 0.90 and 1.53. The charge applies to every seek of a backward scan for
  that reason, not only to the skips of a distinct index scan.

### Times against the child seek counts

A file seek below is one seek of the iterator of one SST file. The runs did not
count file seeks. For one seek of a forward scan and one of a backward scan,
the table has the number of file seeks that follows from "Why a backward seek
takes longer" and the file shares in "Measurements", beside the measured times
for each group in microseconds. A backward seek makes 2F - 1 file seeks with F
SST files. A forward scan stands on the fourth row of the group when it seeks,
so the seek moves the iterator of that row's file and of each other file that
holds a later row of the group:

| rows per group | SST files | file seeks, forward | file seeks, backward | forward time | extra time |
| ---: | ---: | ---: | ---: | ---: | ---: |
| 4 | 1 | 1 | 1 | 0.51 | 0.22 |
| 4 | 2 | 1 | 3 | 0.53 | 0.91 |
| 4 | 4 | 1 | 7 | 0.59 | 1.66 |
| 10 | 1 | 1 | 1 | 0.56 | 0.20 |
| 10 | 2 | 1 | 3 | 0.56 | 0.90 |
| 10 | 4 | about 2 | 7 | 0.86 | 1.53 |
| 100 | 1 | 1 | 1 | 0.74 | 0.26 |
| 100 | 2 | about 2 | 3 | 1.03 | 0.67 |
| 100 | 4 | about 4 | 7 | 1.56 | 1.35 |

The times follow the counts in order and not in proportion. Where the forward
count stayed at 1 the forward time grew by 0.08 microseconds or less, and each
step in which the count rose added 0.29 to 0.53. At the same file count the
extra time is larger where the backward seek makes more file seeks than the
forward seek: 2 more against about 1 more gave 0.91 and 0.90 against 0.67, and
6, about 5 and about 3 more gave 1.66, 1.53 and 1.35.

## How the value was chosen

### A constant for each seek

The model costs the iterator step of a prev as a multiple of the step of a next
(`yb_prev_cost_factor`). That form fits a prev, which does the work of a next
in the other direction: one step of the current child iterator and an update of
the heap.

The corresponding form for a backward seek is a multiple of the seek cost. With
the inputs that the planner has, a multiple and a constant differ only in
whether the charge follows the index size. The model's seek cost uses the same
SST file count for every index (`YB_DEFAULT_NUM_SST_FILES_PER_TABLE`, 3), so it
differs between indexes only by the logarithm of the index rows: by 22% from
100,000 rows to 10,000,000.

The extra time did not follow the index size: it changed by +8%, +4% and -18%
over that range, so a multiple would fit no better. A multiple fitted at
1,000,000 rows would charge 0.23 at 100,000 rows and 0.27 at 10,000,000. By the
times and costs behind the table in "The plan choices the charge decides",
which are of indexes of 1,000,000 rows, the worst slowdown over the three file
counts is 1.81 at a charge of 0.23 and 1.91 at 0.27, against 1.84 at 0.25. The
two forms therefore differ little in the worst slowdown, and the simpler one
was taken.

The measurements do not decide between the two forms beyond that. Every table
of "Group size and SST file count" has 1,000,000 index rows, so a multiple and
a constant charge the same in all of its cells.

### No single value fits

The time of a plan converts to cost at a different ratio for each plan the
backward scan competes with. At 1 SST file the forward distinct index scan is
estimated at 0.50 to 0.53 cost units for each microsecond it took, and the
plain backward scan at 0.37. At those ratios the extra time of a backward seek
is worth about 0.1 at 1 file, 0.2 to 0.5 at 2 files and 0.5 to 0.9 at 4.

### The plan choices the charge decides

With no `ORDER BY`, any charge above 0.015 makes the forward distinct index
scan the cheaper direction, which is the faster one.

With `ORDER BY ... DESC` and no `LIMIT`, the model picks the forward + Sort
plan when the charge is above 0.12 for 4 rows in a group, 0.10 for 10 rows and
0.08 for 100 rows. That plan was the fastest in every cell: the backward
distinct index scan took 1.15 to 3.2 times as long.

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

The next table has, for each candidate charge, where the model puts each
threshold and the worst slowdown that follows. A slowdown is the time of the
plan the model picks divided by the time of the fastest plan. The worst
slowdown is the largest over every `LIMIT` from 1% to 100% of the groups for 4,
10 and 100 rows in a group, and over the group sizes between the model's
threshold and the measured one:

| charge | plain backward scan picked below, rows per group | forward + Sort picked above, 10 rows per group | forward + Sort picked above, 100 rows per group | worst slowdown, 1 SST file | worst slowdown, 2 SST files | worst slowdown, 4 SST files |
| ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| 0 | 2.7 | never | never | 1.17 | 2.20 | 3.18 |
| 0.10 | 3.8 | 100% | 97% | 1.29 | 2.20 | 3.18 |
| 0.15 | 4.3 | 88% | 87% | 1.55 | 1.92 | 2.14 |
| 0.20 | 4.8 | 78% | 79% | 1.66 | 1.71 | 1.91 |
| **0.25** | 5.4 | 71% | 73% | 1.84 | 1.56 | 1.74 |
| 0.30 | 5.9 | 64% | 67% | 2.02 | 1.55 | 1.57 |
| 0.35 | 6.4 | 59% | 63% | 2.20 | 1.55 | 1.55 |
| 0.45 | 7.5 | 51% | 55% | 2.57 | 1.55 | 1.55 |
| 0.60 | 9.1 | 42% | 46% | 3.11 | 1.63 | 1.55 |

The charge with the smallest worst slowdown over the three file counts is 0.24,
at 1.80, and the model uses 0.25, which has 1.84. Taken for each file count
alone, the smallest is 1.17 at 1 file, with a charge up to 0.06, and 1.55 at 2
and at 4 files, with a charge from 0.26 and from 0.31. A charge of 0.31 has
2.06 at 1 file. A tablet has one file after a full compaction and gains a file
with each flush until a compaction merges them, so neither 1 file nor 4 can be
left out.

Two remarks on the table:

- **A query with no `ORDER BY` is not in it.** The table covers `ORDER BY ...
  DESC`. A charge of 0.015 or less also gives the backward scan to a query with
  no `ORDER BY`, which then takes 1.3 to 3.8 times as long.
- **Every 1.55 is one choice, which a charge above 0.12 does not change.** At 4
  rows in a group and a `LIMIT` of 98% of the groups the model picks the plain
  backward scan, which takes 1.55 times as long as the forward + Sort plan.
  Above 0.12 the model no longer picks the backward distinct index scan at 4
  rows in a group, and the charge applies to one seek of the plain backward
  scan and to none of the forward + Sort plan.

The table rests on these inputs:

- **Estimated costs** of the forward distinct index scan, of the forward +
  Sort plan at each `LIMIT`, and of the plain backward scan are read from the
  plans of the 1-file database. The cost of the backward distinct index
  scan is computed from the forward scan's cost: for each group, 0.015 less
  and the charge more.
- **Times and costs of the two backward plans with a `LIMIT`** are taken as
  proportional to the `LIMIT`, and the forward + Sort plan is interpolated
  between its values at 10%, 30% and no `LIMIT`. For 4 rows in a group the
  Sort changes from a top-N sort in memory to a sort on disk between 30% and
  no `LIMIT`, so the 98% above rests on an interpolation across that change.
- **The time of the backward distinct index scan for each group** is taken as
  the same at every group size when the group-size threshold is computed. It
  was 0.74 to 1.00 microseconds from 4 to 100 rows at 1 file.

## What the measurements leave out

Every measurement above is an Index Only Scan of a range-sharded secondary
index in a colocated database with one tablet, with the fast backward scan on
and no concurrent writes. The statements below about the other cases are
according to the code and are not timed.

- **A hash-sharded index.** DocDB uses the same `HybridScanChoices` code for
  hash-sharded and range-sharded keys. `build_index_pathkeys()` gives a scan of
  a hash-sharded index a sort order, and with it a backward path, when its hash
  columns are bound to constants or to `IN` lists that a merge scan reads as
  separate streams, or when the query orders by or fixes `yb_hash_code()` of
  the hash columns. With the hash columns bound to constants, the SST files
  whose bloom filter rejects those values are not children of the merging
  iterator.
- **A table that is not colocated.** The code path is the same. What differs
  is which SST files the tablet has. The one tablet of a colocated database
  holds every colocated table, so a flush after a write to any of them adds a
  file. The 2-file database shows that a backward seek of another index in the
  database then takes longer. An index that is not colocated has its own
  tablets, whose files hold entries of that index only. A tablet of that kind
  was not measured.
- **A scan whose condition rules out SST files.** DocDB leaves out of the
  merging iterator the SST files that the scan's file filter rejects by their
  key column bounds (`CreateFileFilter()`). When every key that the scan can
  return has the same bloom filter key, DocDB also leaves out the files whose
  bloom filter rejects that key, in either scan direction. Such a scan can have
  fewer children than the tablet has files.
- **An Index Scan that fetches table rows.** The charge counts the seeks in the
  index. DocDB fetches the table rows by their keys with seeks that do not go
  through `PreparePrev()`, and the model costs the fetch the same in either
  direction. The fetch was not timed in either direction.
- **A scan of the primary key.** The primary key index is the table, and a
  backward scan of it goes through `PreparePrev()` like a scan of a secondary
  index. The model applies the same charge.
- **The fast backward scan off.** For a scan other than a distinct index scan
  the model counts one more backward seek for each row read.
- **Concurrent writes.** The active memtable is always a child of the merging
  iterator. With writes it has entries to seek, and each immutable memtable is
  one more child. While a transaction is running on the tablet, `PreparePrev()`
  also positions the iterator of the intents RocksDB.
- **Groups of fewer than 4 rows.** The runs behind the tables above have none.
  The skip from the first row of a group was not timed, and
  `yb.orig.seeknext_estimate` checks its counts. The group size thresholds
  below 4 rows rest on taking the time for each group as the same at every
  group size.
- **More than 4 SST files.** No tablet had them.

`yb.orig.seeknext_estimate` in `org.yb.pgsql.TestPgRegressPlannerEstimates`
compares the estimated seeks, nexts and prevs of backward distinct index scans
with the actual counts, for a secondary index with and without the table fetch
and for a primary key prefix, each on a colocated table and on a table that is
not colocated. It has no backward scan of a hash-sharded index.

## When to recalibrate

Recalibrate when any of the following changes:

- **How DocDB positions a backward scan**: a change to `PreparePrev()` or to
  the seeks of the merging iterator, such as the removal of the child seeks in
  `MergingIteratorBase::Prev()` (#41549), or a backward seek in RocksDB.
- **What the planner knows about SST files.** With a file count (#19650) the
  constant becomes a base amount and an amount for each further file.
- **The seek, next or prev costs** of the model (`yb_seek_cost_factor`,
  `yb_prev_cost_factor`, `yb_docdb_next_cpu_cycles`,
  `yb_docdb_merge_cpu_cycles`), or the cost of a Sort, because the charge was
  chosen against the plans that those costs produce.
- **The compaction policy**, if it changes how many SST files a tablet usually
  has.

## How to recalibrate

The steps repeat the measurements above and the choice of the value:

1. Create a single-node cluster and a colocated database. Create tables with
   an index on a column that has a fixed number of rows for each value, for
   several group sizes from 4 to 100, and analyze them.
2. Set the SST file count of the tablet: compact it to one file with
   `yb-ts-cli compact_tablet`, then add rows and run `yb-ts-cli flush_tablet`
   once for each further file. List the `.sst` files in the tablet's data
   directory before and after each run, because a background compaction
   changes the count. Read with `sst_dump` which files hold entries of each
   index, because the forward time depends on it.
3. At each file count, time the four plans of the Measurements section for
   each table, with no `LIMIT` and with a `LIMIT` of 10% and 30% of the groups.
   Check the plan in every output.
4. Run each query at least six times and take the fastest run after the first.
5. Run each distinct index scan once with `EXPLAIN (ANALYZE, DIST, DEBUG)` and
   check that a group costs one seek and three nexts forward and one seek and
   two prevs backward. Other counts mean that DocDB moves between groups
   differently and the charge may need a different form.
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
file count: 0.02 to 0.06 at one file and 0.31 to 0.56 at two and at four. By
the worst slowdowns in "The plan choices the charge decides" that lowers the
largest of them from 1.84 to 1.55, and the 1.55 is the choice between the plain
backward scan and the forward + Sort plan, which a charge above 0.12 does not
change.

Two results above bear on how a count would be used:

- **The charge needs a base amount and an amount for each further SST file.**
  The extra time was 0.20 to 0.26 microseconds at 1 file and grew by 0.3 to 0.8
  with each further file.
- **A backward seek and a forward seek need different counts.** A backward
  seek pays for every SST file among the children of the merging iterator. A
  forward seek pays for the files that hold entries of the index near its
  target: the file without entries of the scanned index added nothing to the
  forward time. The model's seek cost uses a single file count, and a charge
  that is a multiple of the seek cost would share it.

Dropping the child seeks in `Prev()` (#41549) would remove up to 31% of the
read time of a backward distinct index scan at 4 SST files and 4 rows in a
group. The backward scan would still take more than twice the forward time
there, so the charge would become smaller and would not go away.
