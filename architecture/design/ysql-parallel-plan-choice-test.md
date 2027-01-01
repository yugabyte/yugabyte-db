# Testing the choice between a serial and a parallel plan in YSQL

## Goals

`yb.orig.parallel_cost_parity` tests the planner's choice between the serial
plan and the parallel plan of a query, and between parallel plans with
different scans. It runs the plans and computes the work of each run, a figure
that stands in for the time of the run. It has two goals.

1. **Relate the estimated costs of the plans to their actual work.** The
   planner chooses the plan with the lowest cost. The choice is wrong when
   another plan does clearly less work, that is, when the chosen plan does
   more than 1.5 times the work of the other. The test reports two things: a
   wrong choice, and two plans whose costs are out of proportion to their work
   by a factor of more than 3. It reports the second even where the choice is
   right or where neither plan does clearly more work.
2. **Give the same output on every machine and in every run.** The time of a
   run depends on the machine and on its load, so the test compares no times.
   `plan_work()` computes the work, with fixed weights, from figures that
   `EXPLAIN (ANALYZE, DIST, DEBUG)` prints for a run of the plan and that are
   not times: seeks, nexts, bytes read, read requests and rows. The reports
   print verdicts (which plan does less work, and whether the planner chooses
   it), not the work or the costs, so that a small change of a figure changes
   no line of the output. Where neither plan does clearly more work, the
   verdict is a tie.

The work has no unit. The weights were fitted to measured times so that the
ratio of the work of two plans estimates the ratio of their times, and the
test uses the work only in the ratio of two plans of one query. The verdicts
are right only as far as the ratio of work follows the ratio of the two times:
"How closely the work follows the time" has the comparison, and "What the work
depends on" has the conditions under which it holds.

The test runs in `yb_planner_estimates_schedule`
(`org.yb.pgsql.TestPgRegressPlannerEstimates`). Most tests of that schedule
compare one estimate of the planner with a counter of a run. This test, like
`yb.orig.bnl_cost_parity`, covers what those tests cannot isolate to a single
path: a choice between plans.

## What the test compares

The queries are on `t1m`, a colocated table of 1,000,000 rows of about 1.6kB
with a secondary index. In this note, `Gather` stands for `Gather` and `Gather
Merge`.

### A serial plan against a parallel plan

Each of 36 queries is run twice:

- with its cheapest serial plan, under `max_parallel_workers_per_gather = 0`;
- with its parallel plan, which is the plan with a `Gather` that the planner
  makes under `yb_test_force_parallel = prefer`.

Neither setting changes a cost, so the costs of the two plans are the costs
that the planner compares when it plans the query with neither setting.
Queries 401 and 402 compare the two plans of a batched nested loop join. Under
`prefer` the planner keeps a plan with a Parallel Hash Join even when another
plan with a `Gather` is cheaper, so both runs of the two queries carry a hint
for the batched nested loop join.

The report has three columns for each query.

- `faster` is the verdict by work. The ratio of work is the work of the serial
  plan divided by the work of the parallel plan. The verdict is `parallel`
  when the ratio is above 1.5, `serial` when it is below 1/1.5, and `tie`
  otherwise.
- `chosen` says whether the plan that the planner chooses with neither setting
  (and with the hint, for 401 and 402) is of the faster kind: a plan with a
  `Gather` when the verdict is `parallel`, a plan without one when it is
  `serial`. For a tie either choice is right, so `chosen` is empty.
- `parallel_cost` says whether the two costs are in proportion to the work.
  `cost_to_work` is the serial plan's cost divided by the parallel plan's
  cost, divided by the ratio of work. The column says `too high` when
  `cost_to_work` is below 1/3: the ratio of the parallel plan's cost to the
  serial plan's cost is more than 3 times the same ratio of their work. It
  says `too low` when `cost_to_work` is above 3.

### Parallel plans against each other

Each of the five 7xx queries is run once for each scan of `t1m` in its list: a
`Parallel Seq Scan`, a `Parallel Index Scan` by the primary key or by the
secondary index, or a `Parallel Index Only Scan`. A scan hint and
`yb_test_force_parallel = prefer` give the plan. The report prints the plans
of each query in the order of their cost and in the order of their work. In
the order by work, `=` joins a plan to the plan before it when its work is
within 1.5 times the work of that plan. The column `agrees` is `NO` when a
plan costs more than another plan of the query that does more than 1.5 times
its work.

### The executors of a parallel index scan

The 6xx queries are planned and not run. They check that the planner divides
the cost of a parallel index scan among no more executors (the workers and the
leader of the `Gather`) than the number of parallel ranges that it estimates
for the scan. This check does not use the work.

## What keeps the output the same in every run

The test does the following so that its output is the same in every run.

- **A tie band.** The 1.5, which `work_tie_band()` holds, covers the error of
  `plan_work()` in the ratio of two plans of one query, so a difference in
  work within that error gives the verdict `tie`. The 3, which
  `cost_mismatch_factor()` holds, is twice the 1.5, so that the error of
  `plan_work()` alone does not fill the column `parallel_cost`.
- **Lists of the rows that are not reliable.** The test prints them before
  each of the two reports that use the work, and the expected output has no
  row in any of them. One kind of list has the runs that are not the intended
  plans: a serial plan with a `Gather`, a parallel plan without one or without
  the hinted scan, a `Gather` that launched fewer workers than planned, or two
  runs of a query that returned different numbers of rows. The other kind has
  the queries within 10% of a threshold: 1.5 or 1/1.5 for a ratio of work, and
  3 or 1/3 for `cost_to_work`. The remedy for such a query is to change the
  number of rows that it reads, not to change the threshold.
- **A wider margin for a LIMIT.** Between runs, the work of 69 of the 72 plans
  of the 36 queries differed by less than 0.5%. The work of the other three
  differed by up to 11%: they are the parallel plans of queries 501, 504 and
  506, three of the six queries with a LIMIT. The lists use the 10% for those
  queries as well, so a new query with a LIMIT has to be sized with a ratio of
  work further from 1.5 and from 1/1.5 than the lists require. The 5xx queries
  have no `cost_to_work`, because 11% is too much for a ratio of two ratios.
- **A fixed layout of the data.** A colocated database gives each relation a
  random colocation ID, and the IDs order the relations in the tablet. `t1m`
  and its index have fixed IDs, between those of two one-row tables, so that
  every run scans the same layout and neither relation begins or ends the
  tablet. `TestPgRegressPlannerEstimates` sets the tserver flag
  `memstore_size_mb` to 1, which makes the tservers flush the loaded rows and
  keeps the storage counters the same from run to run.

## The work of a plan

The work of a plan is the sum of the work of its nodes. The work of a node is
a weighted sum of five quantities of the node, times the node's loops, because
EXPLAIN prints each quantity as the mean of the loops.

| Quantity | Weight |
|---|---|
| a seek in DocDB | 0.0023 |
| a next in DocDB | 0.00016 |
| a megabyte that DocDB read | 0.13 |
| a read request | 0.13 |
| a megabyte that DocDB returned to the node | 1.2 |

EXPLAIN does not print the size of the responses, so the megabytes returned
are a stand-in: the node's rows, plus the rows that its filter and its index
recheck removed, times the node's `Estimated Docdb Result Width`. A scan whose
parent stops reading before the scan ends receives more rows from DocDB than
that, so its work is too low.

The executors of a `Gather` share the work of the `Gather`'s input, and a
`Gather` whose parent reads all of its rows returns the last row only when the
last executor finishes. The time of the input is therefore the time of the
executor that does the most. `plan_work()` counts the input at 1.4 times an
equal share. The rows of each executor differ from run to run, so the 1.4 is a
constant, and the work of a parallel plan is too low when one executor does
more than 1.4 times an equal share. Launching the workers adds 14 for the
`Gather` and 1.5 for each worker launched.

The weights are a least-squares fit on the relative error, rounded to two
digits. The data were the times of the serial plan and of the parallel plan of
41 queries on `t1m`, each the fastest of three runs on a single-node cluster
at the settings of this test's database. The five weights of the table come
from the serial plans alone. With those fixed, the parallel plans give the 1.4
and the work of launching a `Gather` with two workers, 17, which `plan_work()`
has as 14 plus 1.5 for each worker. The fit also had a weight for each row
that passes from a worker to the `Gather`. That weight came out as 0, and
`plan_work()` has none.

## How closely the work follows the time

The verdict by time of a query is the verdict that the same 1.5 gives on the
ratio of the fastest times of its two plans. Two sets of timing runs on a
single-node cluster on a laptop compared it with the verdict by work, which
was the same in both sets.

| Timing runs | Queries whose verdict by time is not the verdict by work |
|---|---|
| the first set: five of each plan | 116, 401 |
| the second set: three of each plan, on another load of `t1m` | 113, 203, 205, 206, 401, 506 |

For each of those queries, one of the two verdicts is a tie. No query has
`serial` as one verdict and `parallel` as the other.

- **The tie band.** In the first set, 1.5 gave fewer queries whose two
  verdicts differ than five other values from 1.25 to 2.0, which gave 3 to 8.
  1.5 and 1/1.5 also lie in gaps of the ratios of work: no query has a ratio
  between 1.31 and 1.71, or between 0.53 and 0.75.
- **The comparison of costs.** In the second set, with the ratio of the times
  in place of the ratio of work, `parallel_cost` is `too high` for the four
  queries for which the report prints it, and for 108 and 110.
- **The 7xx queries.** In five runs on the load of the second set, the order
  of the plans of each query by work is their order by time, with the same
  ties. 705 is not run with a `Parallel Index Scan` by the secondary index as
  the input of a `Gather Merge`: that plan took 227 ms, about the time of the
  plan that sorts the rows of a `Parallel Seq Scan`, but its work is 94
  against 285.

## What the work depends on

The ratio of the work of two plans follows the ratio of their times only under
the following conditions. After a change to one of them, the comparison has to
be made again.

- **The overlap of a scan's requests with the rest of the plan.** pggate sends
  DocDB the request for a scan's next response as soon as it has processed a
  response, unless the scan has ended or has reached a row bound of the plan.
  DocDB therefore reads the next rows while the plan works on the rows of the
  processed response. A scan that gets all its rows from DocDB in one response
  has no such overlap. The work of a plan is a sum, with no term for the
  overlap, so it follows the time only at the response limits that the weights
  were fitted at.
- **The row and size limits of a response.** They decide the number of
  responses of a scan, together with the scan's parallel ranges: a parallel
  scan makes at least one request for each range that it reads. The test's
  database sets `yb_fetch_row_limit = 0` and `yb_fetch_size_limit = '1MB'`,
  and leaves `yb_parallel_fetch_row_limit` and `yb_parallel_fetch_size_limit`
  at their defaults: 1,024 rows and no size limit. A scan that is not parallel
  takes the parallel limits as well once a parallel scan of its statement has
  run (#34903). With the two parallel limits set to 0 rows and 1MB, the work
  of the parallel plans of queries 205 and 206 is a third lower and their
  verdict by work is `parallel`, while their times are higher and the verdict
  by time is a tie.
- **`Estimated Docdb Result Width`.** A change of that estimate changes the
  megabytes returned of both plans of a query, and with them the ratio of
  work, without a change of either time.

## What the expected output records

- **`NO` for query 402.** The planner costs the serial plan of the join 2 to
  3% lower than the parallel plan and chooses it, and the ratio of work is
  1.74. #41842 has the times and a repro.
- **`too high` for queries 109, 201, 205 and 206.** In each, the workers pass
  600,000 rows or more to the `Gather`, and `parallel_tuple_cost` for those
  rows is 71% to 88% of the parallel plan's cost, while the work of a `Gather`
  does not grow with its rows. The planner costs the serial plan of each at
  0.25 to 0.37 times the parallel plan and chooses it. The work of the serial
  plan is 1.13 to 1.31 times that of the parallel plan.

The column `parallel_cost` responds to the two cost parameters of a `Gather`.
With `parallel_tuple_cost` at 0.05 in place of its default of 0.22, the column
is empty and the planner chooses the parallel plan of query 402. With
`parallel_setup_cost` at 1700 in place of its default of 4080, the column says
`too low` for queries 101 and 102, and the planner chooses the slower plan of
query 501.

## How to redo the comparison

1. Start a single-node cluster with the tserver flags `memstore_size_mb=1` and
   `ysql_enable_auto_analyze=false`.
2. Execute the part of `yb.orig.parallel_cost_parity.sql` that loads `t1m`, up
   to the second `\c colocated_db`, once with `ysqlsh`.
3. Make a copy of the rest of the file whose `parity_runs` and `variant_runs`
   tables also keep `Actual Total Time` and the plan of each run, and which
   ends before `drop view parity`. Execute the copy at least five times, and
   save the rows of the two tables each time.
4. Take the fastest time of each plan, and compare each query's verdict by
   time with its verdict by work.
5. The weights need a new fit when a query has `serial` as one verdict and
   `parallel` as the other. Fit them on the saved plans as "The work of a
   plan" describes, then choose the value of `work_tie_band()` as "How closely
   the work follows the time" describes.
6. Run `org.yb.pgsql.TestPgRegressPlannerEstimates` several times. The reports
   have to be the same each time, and the lists before them empty.
