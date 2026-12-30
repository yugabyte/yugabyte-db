# Filing YSQL issues

The goal is a **minimal reproducer** that a YSQL developer can run and
understand quickly. The layout in [filing-issues.md](filing-issues.md) is
fixed; what goes into its parts is a framework, not a form: include what
this issue needs, and write for developer readability.

Where to file, how to handle duplicates, links, the body layout and the
label are the same for every core DB component; see filing-issues.md. This
guide adds what a YSQL issue covers within that layout. A comment on an
existing issue (a duplicate with a materially different repro) covers the
same. For a correctness bug, name the reference listed under "Correctness"
below: in the result comment, or in Expected / Actual if there is one.

## Reduce first

Before drafting, try to reduce the issue to its minimal form: the fewest
objects, rows, statements, sessions and non-default settings that still show
the problem. Check that it still shows the problem after each cut.

If you can't reduce it within reason, file it anyway and say so ("not yet
minimized"). A bloated issue is better than an unfiled one.

## Always cover

- **Categories stack.** The issue has one `kind/*` label, but the categories
  below can stack in the body, for example a correctness bug that only
  appears under concurrency.
- **Environment, only what's needed to reproduce it.** At the top of Repro,
  list the non-default GUCs, gflags, cluster shape (nodes, RF, colocation)
  and connection manager settings that the repro depends on, and the client
  when it matters: the driver, ORM or tool and its version (for example
  JDBC, psycopg or `ysqlsh`). Omit everything that doesn't change the outcome.
- **Repro.** SQL or steps that run as written against a fresh cluster, using
  generic names (`t1`, `id`, `v`). Put all of the SQL in one code block:
  schema setup, seed data and the statements that trigger the issue. If
  separate sessions have to interleave by hand, the block holds the setup
  and the step table under "Concurrency" holds the rest. Start
  each part with one short `--` comment that someone outside the component
  understands. Next to each statement that shows the bug, or on the line
  below when the statement is long, put its actual result and the expected
  one. After an error message, put the expected result on its own line, so
  that searches match the message. No other comments: don't restate the SQL
  or explain internals; the cause goes under "Where the fault is":

  ```sql
  -- Setup: a table with one indexed row
  CREATE TABLE t1 (id INT PRIMARY KEY, v INT);
  CREATE INDEX ON t1 (v);
  INSERT INTO t1 VALUES (1, 10);

  -- Bug: the updated row is missing from the result
  UPDATE t1 SET v = 20 WHERE id = 1;
  SELECT * FROM t1 WHERE v = 20;  -- 0 rows, expected (1, 20) as in PG 15.12
  ```

  Only output too long for a comment goes in Expected / Actual; otherwise
  the issue has no such section. Optionally show `\d` (or equivalent)
  output for the objects involved, in a separate block.
- **Actual vs expected output.** Show both, each result once. For `EXPLAIN`
  output, leave out values that change from run to run unless they are the
  point, for example with `COSTS OFF, TIMING OFF, SUMMARY OFF`.
- **How often.** A long-running sample goes in the Builds table with its
  range: "0/194 failed on fastdebug, master, 2026-09-02 to 2026-10-28".
- **Related issues.** Link any you know of or found in the duplicate check,
  with one line on how each relates. Don't search beyond that.
- **Logs.** Paste short, relevant excerpts inline in a code block. Put long
  ones in a collapsed `<details>` block, or link to their source. Only logs
  from your own reproduction belong on GitHub; customer logs are sensitive.

## Per category

### Bugs

**Correctness.** Ground the expected result in a reference, never in
intuition. Name the reference you compared against:
- vanilla PostgreSQL, with its version
- colocated vs non-colocated
- the flag or GUC on vs off
- hash vs range sharding
- another YB version

**Crash.** Include the symbolized stack trace, and the log lines leading up to
it when they're relevant. Name the crashing process: the postmaster, a
postgres backend, a tserver or a master. Say whether it is an assertion in a
debug build or a crash in a release build.

**Concurrency.** If the SQL block in Repro runs all the sessions itself, for
example through `dblink`, add no step table. Otherwise, if the interleaving
is known, show it as a step table: one column per session, one numbered row
per step, with the isolation level in each column header. Mark blocking
with ⋯ and resumption with ↳ (plain Unicode, not emoji), and put the
expected result next to the actual one.

| # | S1 (READ COMMITTED) | S2 (READ COMMITTED) |
|---|---|---|
| 1 | `BEGIN;` | |
| 2 | `UPDATE t1 SET v = 1 WHERE id = 1;` | |
| 3 | | `BEGIN;` |
| 4 | | `UPDATE t1 SET v = v + 1 WHERE id = 1;` ⋯ blocks |
| 5 | `COMMIT;` | |
| 6 | | ↳ `UPDATE 0` (expected `UPDATE 1`) |

If the interleaving can be scripted, also attach an isolation-tester spec
(the format of `src/postgres/src/test/isolation/specs/*.spec`) in a collapsed
`<details>` block. It reproduces deterministically and can become the
regression test. If a step only reproduces with a forced delay (a gflag,
sleep or debugger breakpoint), say which step and how.

State any locking-related flags.

**Failing test.** Include:
- the command that runs the test (for example a `./yb_build.sh` invocation with
  the build type)
- a snippet of the error
- the full logs and the test's stability history, as public links or
  summarized (see "Links" in [filing-issues.md](filing-issues.md))

**Bug (other).** Explain briefly why the behavior is wrong: which docs,
upstream PostgreSQL behavior or invariant it contradicts.

### Issues other than bugs

"Other kinds" in filing-issues.md lists what each kind covers. Of "Always
cover", only related issues always apply; include the rest only when it
helps, such as the numbers behind a performance enhancement. For YSQL, add:

**New feature.** The proposed SQL syntax, GUCs or functions. Whether
PostgreSQL has it, and in which version.

**New tests.** Which kind of test would cover it: regress, isolation or
Java.

## Validating a SQL repro

Run it before filing, in whatever environment makes sense for the issue.
Paste the real output. If it doesn't reproduce, stop (agents: ask the user).
