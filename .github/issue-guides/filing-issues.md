# Filing core DB issues

These rules apply to every issue about the core database (`src/`, `java/`,
and the build and tooling around them). "Body" below sets the layout for
every component; [ysql.md](ysql.md) adds what a YSQL issue covers.

Agents: confirm with the user before filing an issue or posting a comment.

## Where to file

GitHub issues are public and permanent. An issue is **sensitive** if it can't
be described without customer data or schema, personal data, credentials or
internal-only information. If that part can be replaced with a synthetic
repro or a placeholder, it isn't sensitive. An unfixed security
vulnerability is always sensitive, however it is described.

- **Not sensitive:** a GitHub issue, using the component's issue template. It
  syncs automatically to a ticket in the JIRA `DB` (core database) project.
- **Sensitive, Yugabyte employee, security vulnerability:** a JIRA ticket of
  type `Vulnerability`, never a GitHub issue. See
  [`src/AGENTS.md`](../../src/AGENTS.md) § Security and customer-sensitive
  changes for what it holds.
- **Sensitive, Yugabyte employee, anything else:** a ticket in the JIRA `DB`
  project, marked as containing sensitive information. That keeps it off
  GitHub entirely.
- **Sensitive, external, security vulnerability:** a report to
  `security@yugabyte.com`, per the
  [vulnerability disclosure policy](https://docs.yugabyte.com/stable/secure/vulnerability-disclosure-policy/).
- **Sensitive, external, anything else:** that address doesn't take bug
  reports. Scrub it into a synthetic repro and file a GitHub issue; if it
  can't be scrubbed, open a support ticket.

## Check for duplicates

Before anything else, search existing issues (open and closed) for the same
symptom.

- **Same problem, same repro:** don't file; use the existing issue.
- **Same problem, materially different repro** (a different trigger,
  setting or environment): don't file a new issue. Instead, add a comment to
  the existing one with the same information a new issue would carry, laid
  out as "Body" describes from the Summary down. Comment only on an open
  issue; for a closed one, ask whether to reopen it first.
- **Not a duplicate:** file a new issue. Link any related issues the search
  turned up.

For a sensitive issue filed in JIRA, don't comment on the existing issue: file
the JIRA ticket anyway and mention the existing issue's number in it.

## Links

Internal URLs and hostnames never go in a GitHub issue; see the
confidentiality rules in [`src/AGENTS.md`](../../src/AGENTS.md). Internal
ticket keys such as `DB-1234` are fine.

Even then, write the issue so an external reader can follow it without
internal references: describe what a ticket or log showed instead of only
pointing to it.

## Title

Keep the title succinct: the component prefix the template gives (for
example `[YSQL]`; with the generic template, the component itself, such as
`[Build]`), then the symptom or what is asked for, in a few words.
Leave the mechanism, versions and repro details for the body.

## Body

Write the layout below under the template's `### Description` heading,
with `####` headings or bold labels inside it so the parts stay under
Description and the template's other sections (`### Issue Type`, the
sensitive-information confirmation) stay intact. A comment on an existing
issue uses the same headings.

Put what the widest audience needs first, and make each part readable on
its own, so a reader can stop once they have enough. Each fact appears
once, in the first part that needs it.

Keep the prose of a bug under 250 words, not counting headings, code,
tables, quoted logs and the template's own sections. Before filing, count
it and reread the draft: cut what repeats an earlier part, a result the
repro already shows, and anything a reader would not act on.

The issue holds only what a run, the logs or the source shows, and says
which: observed, measured, inferred from logs, or from reading the code
("inferred from the logs, not reproduced"). A claim backed by none of them,
or worded "likely" or "probably", stays out.

What you don't know is not in the issue. Leave out the part, line, table
column or row you have no fact for; don't put "unknown", "n/a" or a
placeholder in its place. Never fill a gap with a guess, a default assumed
from general knowledge, or a value carried over from another step or
another build.

### Bugs

1. `#### Summary` (2-3 sentences, for anyone): the symptom and its cost in
   plain words, with units where there is one; the smallest trigger and
   the statement, feature or component it happens in; and, when it was
   established, since when: a regression from the last good version or
   commit, or "not a regression". No history of how it was found.
2. What it takes to decide (for whoever sets the priority):
   - `#### Who hits this`: the conditions that narrow who is affected:
     settings, cluster shape, statement form. Name a setting as default or
     non-default when that is established. A condition is called required
     only if a run without it passed, and the bullet names that run; the
     others are listed as what the repro used, with no claim that they are
     needed. At most four conditions, without repeating the trigger from
     Summary. Setup that only hosts the repro goes at the top of Repro.
     For a product bug, also cover "Production impact" below.
   - **Workaround**, when one is known: one line, with its cost and, for a
     flag, whether it needs a restart. A configuration under which the
     repro passed is reported as that observation, not as a workaround,
     unless it was evaluated as one.
   - **Impact:** one line that starts with the damage, using the list
     below ("silent data corruption: deleted rows come back"), then how far
     it reaches: one query, tablet, node or the whole cluster.
   - **Where the fault is**, when known: the file, function and
     introducing commit, as far as each is known, and in plain words what
     the code does wrong, in at most two sentences: no step-by-step
     trace, no other effects the code might have. Say whether it was
     confirmed by a run or read from the source only.
   - **Suggested fix**, when there is one: one line, marked as tested or
     as a proposal.
   - `#### How to confirm a hit` and `#### Recovery`, for a product bug:
     see "Production impact" below.
3. Detail (for the developer who fixes it):
   - `#### Repro`: steps or statements that run as written against a fresh
     cluster with generic names. All SQL goes in one code block, setup
     included, so one copy runs the whole repro; only steps that sessions
     interleave by hand go in a step table. Comments in it stay short:
     one plain-words `--` line per part, and the result next to each
     statement that shows the bug (`-- 11, expected 1`), or on the line
     below when the statement is long.
   - `#### Expected / Actual`: leave this section out when the repro's
     comments show both results. If they don't: a table when both fit on a
     line each (the reference result next to YugabyteDB's: rows, counts or
     errors), or else two labeled code blocks. With no reference to compare
     against, such as for a crash or a hang, one line on what should have
     happened. Give an expected value only for a step that has one.
   - `#### Builds`: a table with one row per version, commit or build
     number tried (commits already on a remote, written bare so GitHub
     links them), its build (compiler; flavor: release, debug, fastdebug,
     ASAN or TSAN; architecture; OS) and the result as failures out of
     runs ("2/20 failed"). Only the columns that have values; with nothing
     but versions, a one-line list instead of a table. If only one was
     tried, say other versions are untested.
   - Logs, stack traces and related issues go last.

Impact, from most to least severe:
- a security hole: never filed as a GitHub issue; see "Where to file"
- data corruption
- wrong results
- a crash: which process (the postmaster, a postgres backend, a tserver or
  a master), and whether it is a crash loop
- a hang, a deadlock, or the cluster becoming unavailable
- memory or other resource growth
- an error
- a performance regression or a bad plan
- a test failure

#### Production impact

For every product bug, whatever its impact, the issue also answers what
users and Support ask: can this hit me, did it hit me, and how do I
recover. A bug that exists only on master counts too. Skip this for
test-only and flaky-test problems.

Under `#### Who hits this`, add:
- **In production:** the operation or workload that leads to the bug (for
  example a tserver restart during a tablet split), beyond the test's
  steps, and what keeps it rare, such as a short window or a default-off
  flag, in at most two sentences. If it was found only by a test, say so,
  and say from the source why production can or can't reach it. For a
  customer case, write only "seen on a production cluster".
- **Affected versions:** the first release with the bug and, once they are
  out, the releases with the fix.

`#### How to confirm a hit`:
- the exact error or log line, and which log it is in (tserver, master or
  postgres). If the message claims worse damage than there is, say so.
- other evidence: metrics, thread dump frames, `yb-admin` or catalog output
- what rules this bug out ("X without Y is a different problem")

`#### Recovery`: the steps once it was hit, or what is lost for good, and
whether the fix repairs existing damage or only prevents more.

The filer writes what they have established; the rule on unknowns above
applies here too. The developer who fixes the bug adds the rest to the
issue before the fix merges, and the releases with the fix once they are
out.

For a customer case, the disclosure rules in
[`src/AGENTS.md`](../../src/AGENTS.md) win over this section: affected
versions stay in JIRA, and the error or log line comes from the synthetic
repro, never from the customer's logs.

### Other kinds

1. `#### Summary` (2-3 lines): what is asked for, and why.
2. What it takes to decide: who benefits or what it unblocks; the cost of
   leaving it as is (for performance, the numbers); and the risk of the
   change, such as a behavior or upgrade change. Write "none" where there
   is none.
3. Detail, by kind:
   - **Enhancement** (existing behavior made better, such as faster,
     clearer or easier to use): the current behavior, the desired behavior,
     and who benefits. For performance, the numbers that show the gap.
   - **New feature:** the use case, and the proposed behavior: syntax,
     flags or API. What users do today instead.
   - **Internal refactor:** the code involved, what is wrong with its
     current shape (for example the same decision made in two places), and
     what the refactor makes easier. Say whether behavior is meant to stay
     the same.
   - **New tests:** what is untested, and the kind of test that would cover
     it. If a bug got through because of the gap, link it.
   - **Documentation:** the page, what is wrong or missing, and the correct
     information.

## Label

An issue gets exactly one `kind/*` label matching its kind (correctness
bugs and crashes are `kind/bug`), defaulting to `kind/bug` if nothing else
applies. Where the template has an Issue Type field, it is the value picked
there; otherwise set the label directly. Use only existing labels.
