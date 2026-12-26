# Testing the choice between a serial and a parallel plan in YSQL

## Introduction

`yb.orig.parallel_cost_parity` checks that the planner chooses the faster of
a query's serial plan and its parallel plan. The times of the two plans
depend on the machine and on its load, so the test does not compare them. It
compares the work of the two plans. The work of a plan is a number of
milliseconds that `plan_work()` computes, with fixed weights, from what
`EXPLAIN (ANALYZE, DIST, DEBUG)` prints for a run of the plan.

The weights were fitted to measured times. The test is therefore right only
as far as the work of a plan follows its time, and only under the conditions
that "What a verdict depends on" lists.

The test runs in `yb_planner_estimates_schedule`
(`org.yb.pgsql.TestPgRegressPlannerEstimates`). Most tests of that schedule
compare one estimate of the planner with a counter of a run. The parity
tests of the schedule, this one among them, cover what those tests cannot
isolate to a single path: a choice between plans.

## How the test reaches a verdict

The test has 36 queries on `t1m`, a colocated table of 1,000,000 rows of
about 1.6kB with a secondary index. Each query is run twice:

- with its cheapest serial plan, under `max_parallel_workers_per_gather = 0`;
- with the plan that the planner makes under
  `yb_test_force_parallel = prefer`, which has a `Gather` or a
  `Gather Merge`. This plan is the query's parallel plan. In the rest of this
  note, `Gather` stands for both nodes.

Neither setting changes a cost, so the costs of the two plans are the costs
that the planner compares when it plans the query with neither setting.

Under `prefer` the planner keeps a plan with a Parallel Hash Join even when
another plan with a `Gather` is cheaper. Queries 401 and 402 compare the
serial plan and the parallel plan of a batched nested loop join, and with
`prefer` alone their parallel plan is a hash join. Both runs of the two
queries therefore carry a hint for the batched nested loop join.

The ratio of work of a query is the work of its serial plan divided by the
work of its parallel plan. The verdict of a query is `parallel` when the
ratio is above 1.5, `serial` when the ratio is below 1/1.5, and `tie`
otherwise. `work_tie_band()` holds the 1.5.

The test's report prints the verdict of each query in the column `faster`.
The column `chosen` says whether the plan that the planner chooses with
neither setting (and with the hint, for 401 and 402) is of the faster kind: a
plan with a `Gather` when the verdict is `parallel`, a plan without one when
the verdict is `serial`. For a tie either choice is right, so `chosen` is
empty.

Before the report, the test prints two lists of the queries whose row in the
report is not reliable. The expected output has no row in either list.

1. Queries whose runs do not compare a serial plan with a parallel plan of
   the same result: the serial plan has a `Gather`, the parallel plan has
   none, a `Gather` launched fewer workers than planned, or the two runs
   returned different numbers of rows.
2. Queries whose ratio of work is within 10% of 1.5 or of 1/1.5. A small
   change of a counter can change the verdict of such a query. The remedy is
   to change the number of rows that the query reads, not to change
   `work_tie_band()`.

The last section of the test runs no query. It checks the costs of a
parallel index scan: the planner divides the work of the scan among no more
executors (the workers and the leader of the `Gather`) than the number of
parallel ranges that it estimates for the scan.

## The work of a plan

The work of a plan is the sum of the work of its nodes. The work of a node is
a weighted sum of five quantities of the node, times the node's loops,
because EXPLAIN prints each quantity as the mean of the loops.

| Quantity | Weight, in ms |
|---|---|
| a seek in DocDB | 0.0023 |
| a next in DocDB | 0.00016 |
| a megabyte that DocDB read | 0.13 |
| a read request | 0.13 |
| a megabyte that DocDB returned to the node | 1.2 |

EXPLAIN does not print the size of the responses, so the megabytes returned
are a stand-in: a number of rows times a width in bytes. The rows are the
node's rows plus the rows that its filter and its index recheck removed. A
scan whose parent stops reading before the scan ends receives more rows from
DocDB than that, so its megabytes returned, and with them its work, are too
low. The width is the node's
`Estimated Docdb Result Width`, the planner's estimate of the bytes of a row
in a response.

The executors of a `Gather` share the work of the `Gather`'s input, and a
`Gather` whose parent reads all of its rows returns the last row only when
the last executor finishes. The time of the input is therefore the time of
the executor that does the most. `plan_work()` counts the input at 1.4 times
an equal share: the work of the input, divided by the number of executors,
times 1.4. Launching the workers adds 14 for the `Gather` and 1.5 for each
worker launched.

The rows of each executor differ from run to run, and the expected output
has to be the same in every run, so the 1.4 is a constant and `plan_work()`
does not read those rows. The work of a parallel plan is therefore too low
when one executor does more than 1.4 times an equal share.

## How the weights were measured

The weights are a least-squares fit on the relative error. The data were the
times of the serial plan and of the parallel plan of each of the 41
statements of `yb.orig.parallel_plans`, on a single-node cluster. That test
is the one that this test replaced; its file is in the repository's history,
and its database had the settings that this test's database has. Each time
was the fastest of three runs.

- The five weights of the table come from the serial plans alone.
- With those five weights fixed, the parallel plans give the factor 1.4 and
  the launch time of a `Gather` with two workers, 17 ms. `plan_work()` has
  the 17 as 14 plus 1.5 for each worker; the fit does not give that split.
- The fit of the parallel plans also had a weight for each row that passes
  from a worker to the `Gather`. That weight came out as 0, and `plan_work()`
  has none.

The values in `plan_work()` are the fitted values, rounded to two digits.

## How closely the work follows the time

Both plans of the 36 queries were timed five times on a single-node cluster,
on a laptop at a load average of about 25. The fastest time of each plan was
compared with the plan's work. The verdict by time is the verdict that the
same 1.5 gives on the ratio of the two times.

- For 34 queries, the verdict by time is the verdict by work. For query 116
  the verdict by time is a tie and the verdict by work is `parallel`. For
  query 401 the verdict by time is `parallel` and the verdict by work is a
  tie. No query has `serial` as one verdict and `parallel` as the other.
- The work of a plan is within 30% of the plan's time for 25 of the 36 serial
  plans and for 25 of the 36 parallel plans, and within a factor of 2 for 33
  of each. These counts are rough: a second set of five runs gave 18 for the
  serial plans within 30%.

The table has, for 1.5 and for five other values of `work_tie_band()`, the
number of queries whose verdict by time and verdict by work differ in those
runs. No other value in the table has a lower number.

| Value | Queries whose verdict by time and verdict by work differ |
|---|---|
| 1.25 | 4 |
| 1.35 | 3 |
| 1.5 | 2 |
| 1.65 | 4 |
| 1.8 | 8 |
| 2.0 | 7 |

1.5 and 1/1.5 also lie in gaps of the ratios of work: no query has a ratio
between 1.31 and 1.71, or between 0.53 and 0.75.

The 10% margin of list 2 in "How the test reaches a verdict" is a chosen
value. In the five timing runs, the work of 69 of the 72 plans differed by
less than 0.5% between runs. The other three are the parallel plans of
queries 501, 504 and
506, which have a LIMIT; their work differed by up to 11% between two runs.
A query with a LIMIT therefore needs a ratio of work further from 1.5 and
from 1/1.5 than the margin.

## What a verdict depends on

The work of a plan follows its time only under the following conditions.
After a change to one of them, the comparison of "How closely the work
follows the time" has to be made again.

- **The overlap of a scan's requests with the rest of the plan.** pggate
  sends DocDB the request for a scan's next response as soon as it has
  processed a response, unless the scan has ended or has reached a row bound
  of the plan. DocDB therefore reads the next rows while the plan works on
  the rows of the processed response. A scan that gets all its rows from
  DocDB in one response has no such overlap. The work of a plan is a sum,
  with no term for the overlap, so it follows the time only at the response
  limits that the weights were fitted at.
- **The row and size limits of a response.** They decide the number of
  responses of a scan, together with the scan's parallel ranges: a parallel
  scan makes at least one request for each range that it reads. The test's
  database sets `yb_fetch_row_limit = 0` and `yb_fetch_size_limit = '1MB'`. A
  parallel scan takes its limits from `yb_parallel_fetch_row_limit` and
  `yb_parallel_fetch_size_limit`, which the test leaves at their defaults:
  1,024 rows and no size limit. A scan that is not parallel takes them as
  well once a parallel scan of its statement has run (#34903). With the two
  parallel limits set to 0 rows and 1MB, the verdict by work of queries 205
  and 206, among others, no longer is the verdict by time. The parallel plans
  of the two queries then make fewer requests. Their work is a third lower
  than at the defaults, and the verdict by work is `parallel`, at ratios of
  1.8. Their times are higher than at the defaults, not lower, and the
  verdict by time is a tie.
- **`Estimated Docdb Result Width`.** A change of that estimate changes the
  megabytes returned of both plans of a query, and with them the ratio of
  work, without a change of either time.
- **The layout of the data.** `t1m` and its index have fixed colocation IDs,
  between those of two one-row tables, so that every run scans the same
  layout. `TestPgRegressPlannerEstimates` sets the tserver flag
  `memstore_size_mb` to 1. The flag makes the tservers flush the loaded rows,
  which keeps the storage counters of a run the same from run to run.

## Known wrong choice

The report prints `NO` for query 402. The planner costs the serial plan of
the join 2 to 3% lower than the parallel plan and chooses the serial plan.
The ratio of work is 1.74. In the timing runs the serial plan took 238 ms
and the parallel plan 76 ms. At the test's limits the outer scan of the
serial plan gets its 33,000 rows from DocDB in one response, and the outer
scan of the parallel plan gets them in 75. #41842 has a repro.

## How to redo the comparison

1. Start a single-node cluster with the tserver flags `memstore_size_mb=1`
   and `ysql_enable_auto_analyze=false`.
2. Make a copy of `yb.orig.parallel_cost_parity.sql` whose `parity_runs`
   table also keeps `Actual Total Time` and the plan of each run, and which
   ends before `drop view parity`.
3. Execute the copy at least five times with `ysqlsh`, and save the rows of
   `parity_runs` each time.
4. Take the fastest time of each plan. Compare each plan's time with its
   work, and each query's verdict by time with its verdict by work.
5. The weights need a new fit when a query has `serial` as one verdict and
   `parallel` as the other. Fit them on the saved plans by
   the method of "How the weights were measured". Then choose the value of
   `work_tie_band()` from a table like the one in "How closely the work
   follows the time".
6. Run `org.yb.pgsql.TestPgRegressPlannerEstimates` several times. The
   report has to be the same each time, and the two lists before it empty.
