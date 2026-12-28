---
name: create-issue
description: >-
  Create a GitHub issue (or JIRA ticket) tracking a YugabyteDB change or bug.
  Use when the user needs a tracker reference and doesn't have one yet — e.g.
  before opening a PR/diff, or to file a standalone bug/feature request — and
  whenever the user asks to file a JIRA ticket for DB code, which must go to
  GitHub unless it is sensitive.
allowed-tools: Bash(gh issue create *), Bash(gh issue view *), Bash(gh issue comment *), Bash(gh issue edit *), Bash(gh search issues *), Bash(gh auth status), Bash(mktemp *), Read
model: sonnet
---

# Create Issue

Create a tracking issue for a YugabyteDB change: either a **GitHub issue** in
`yugabyte/yugabyte-db` (the default for core DB code) or a **JIRA ticket** (the
default for YBA/platform work). Return the resulting issue number / JIRA key so
it can feed into `/create-pr`.

## Confidentiality — read before you write anything public

**The upstream repo and every GitHub issue (title/body/labels) are PUBLIC on the
internet.** Anything you (the agent) write into an issue is permanent and indexed
by search engines. A leak cannot be unsent. JIRA is internal, but the same
hygiene applies — don't paste customer data you don't need.

**Never put any of the following into the issue title, body, or labels:**

- **Customer-identifying data** — company names, account IDs, universe/cluster
  names or UUIDs, support case numbers, environment names, region/zone names tied
  to a customer deployment. Substitute with `customer-1`, `acme-corp`, or a
  generic description.
- **PII** — real names, real email addresses, real phone numbers, real postal
  addresses, real IP addresses (public or private). Use the RFC 5737/3849
  documentation ranges and RFC 2606 hostnames (`example.com`) if you need
  examples.
- **Unanonymized customer schema or queries** — table names, column names, SQL
  text, query plans, or sample rows pulled from a real customer report.
  Reconstruct a synthetic minimal reproducer using generic identifiers (`t1`,
  `users`, `id`, `value`).
- **Secrets / credentials** — API keys, tokens, passwords, TLS certificates,
  private keys, license keys, kubeconfigs, production buckets, internal
  Slack/JIRA/Linear URLs, internal hostnames, vault paths.
- **YugabyteDB-internal information not yet public** — unreleased roadmap,
  internal SLAs, embargoed security findings, internal infra hostnames.

**When the source is a customer report:** read the original from the internal
source (JIRA / support ticket / Slack) — never paste or link it from a public
artifact. Reference the internal ticket ID (`PLAT-20518`) only; don't quote
customer-facing text into a public GitHub issue.

**If you're unsure whether a string is sensitive, don't write it down — ask the
user.** See `src/AGENTS.md` § Confidentiality for the canonical list. Every GitHub
issue template also carries a mandatory checkbox confirming the issue contains no
sensitive information — you are affirming that on the user's behalf, so scrub
first.

## Prerequisites

For GitHub issues, this skill requires the `gh` CLI installed and authenticated:

1. **Install `gh`**: see https://cli.github.com/.
2. **Authenticate**: `gh auth login` (or `gh auth status` to verify).

For JIRA tickets, the Atlassian MCP tool `createJiraIssue` must be available
(load it via ToolSearch: `select:mcp__claude_ai_Atlassian__createJiraIssue`).

## Workflow

### Step 1: Decide the tracker — GitHub vs JIRA

- Core DB code (`src/`, `java/`, `cmake_modules/`, `build-support/`, `.github/`,
  `.claude/`): follow
  [filing-issues.md](../../../.github/issue-guides/filing-issues.md). It
  defines "sensitive" and routes the issue: a GitHub issue (Step 3a), a JIRA
  ticket in the `DB` (core database) project with the sensitive-information
  field set to `Yes` (Step 3b), a `Vulnerability` ticket (below), or a
  security report. For a security report, draft it in the policy's format and
  hand it to the user to send; file no issue. Then check for duplicates as it
  describes, and act on the result in Step 1a.
- YBA / platform code (`managed/`) → **JIRA ticket**.
- A security vulnerability found by an internal filer, in any part of the
  repo → **JIRA ticket** of type `Vulnerability`, never `Task` or `Bug` and
  never a GitHub issue. Give it the CVE IDs if there are any, the affected
  package and its location, a severity, and the Target Version. Don't set Fix
  Version; automation fills it in when the fix lands. See `src/AGENTS.md`
  § Security and customer-sensitive changes. An external filer sends a
  security report instead, as above.

Ask the user whether they are an internal (Yugabyte) filer when the issue is
sensitive. Don't infer it.

If the user has already named a tracker or project, honor it, except for core
DB code, where the routing above applies whichever tracker the user named:
non-sensitive → GitHub, sensitive → as above.

Why `DB` works this way: the GitHub ↔ JIRA sync never copies a JIRA
description to GitHub. When a ticket is created in `DB` first, its summary and
status show up on a new GitHub issue but the body is just a JIRA link. A
non-sensitive `DB` ticket created in JIRA therefore becomes a blank public
GitHub issue. Setting the sensitive-information field to `Yes` stops the GitHub
issue from being created at all.

### Step 1a: If the duplicate check found an existing issue

Read the existing issue (`gh issue view <number> --repo yugabyte/yugabyte-db
--json title,state,body,comments`) and pick the case filing-issues.md
describes:

- **Same problem, same repro:** file nothing. Skip to Step 4.
- **Same problem, materially different repro:** file no new issue; comment
  on the existing one. Skip Steps 2 and 3a except as named here: draft the
  comment as Step 2.3 describes, from the Summary down, scrub it as you
  would an issue, and confirm it with the user. Write it to a temp file as
  in Step 3a.5 and post it with `gh issue comment <number> --repo
  yugabyte/yugabyte-db --body-file <temp file>`. Then go to Step 4. For a
  sensitive issue filed in JIRA, post no comment; name the existing issue
  in the JIRA ticket instead.
- **A closed issue:** it can't be used as is. If it was fixed in a later
  version than the one the problem was found on, report that fix and file
  nothing. Otherwise ask the user whether to reopen it, or, if the problem
  is different, file a new issue. Comment on it only after the user chose to
  reopen it.
- **Not a duplicate:** continue with Step 2.

### Step 2: Gather title metadata

1. **Component** — infer from the files changed or the conversation
   (`git diff --name-only` if there's a branch/diff in flight):
   - `src/yb/` → `DocDB`
   - `src/postgres/` → `YSQL`
   - `src/yb/yql/cql/` → `YCQL`
   - `managed/` → `YBA`
   - `yugabyted-ui/` → `yugabyted`
   - `docs/` → `Docs`
   - `.claude/`, `AGENTS.md` → `Agents`
   - `build-support/`, `cmake_modules/`, `.github/` → `Build`
   - mixed/cross-cutting → ask the user

2. **Title** — a short, specific description of the bug or change. Propose one
   from the conversation / commit messages if available. Confirm with the user.

3. **Description** — the "what / why": what the issue is, repro steps for a bug,
   or the motivation for a feature. Draft it and confirm with the user.
   **Core DB code:** lay it out as "Body" in
   [filing-issues.md](../../../.github/issue-guides/filing-issues.md)
   says, whatever the component. **YSQL:** also read
   [ysql.md](../../../.github/issue-guides/ysql.md) for what to cover.

4. **Facts only.** Every statement in the title and description comes from
   what the user told you or from a run, log or source file you read in
   this session. Don't fill a gap from general knowledge, from the wording
   of a title, or by extending a value from one step, build or setting to
   another. What you don't know stays out of the issue: no guess, and no
   "unknown" or "n/a" in its place.

   When you confirm the draft with the user, list next to it, not in it,
   the parts of the layout you left out for lack of facts, so they can
   supply them before the issue is public.

### Step 3a: Create a GitHub issue

1. **Pick a matching issue template** from `.github/ISSUE_TEMPLATE/` based on the
   component:
   - `docDB.yml` — DocDB / core storage
   - `ysql.yml` — YSQL
   - `ycql.yml` — YCQL
   - `cdc.yml` — CDC
   - `ui.yml` — YBA / UI
   - `yugabyted.yml` — yugabyted
   - `docs.yml` — docs
   - `feature_request.yml` — generic fallback for tooling / other, or any feature
     request

   **Never file a GitHub issue without a template.** Every issue must be built
   from one of the `.github/ISSUE_TEMPLATE/` templates — do not hand-craft a bare
   `gh issue create` body. If no component-specific template fits, fall back to
   `feature_request.yml`.

2. **Read the chosen template YAML.** Then:
   - (a) Collect its `labels:` list and pass them via `--label`, plus
     exactly one `kind/*` label. With an `Issue Type` dropdown, it is the
     value picked in (b). Without one, pick it per "Label" in
     filing-issues.md; if the template's `labels:` already hold a different
     `kind/*`, drop that one, and replace a `[New Feature]` title prefix
     with the component from Step 2.
   - (b) Construct a markdown body **mirroring the template's `body` sections**
     the way the web form renders them: each field's `label` as a `###`
     heading, then its value. For each field:
     - A `textarea` → `### <label>` (for example `### Description`) followed by
       the content. Headings inside Description use `####` or bold labels,
       so they stay under it.
     - An `Issue Type` `dropdown` → `### Issue Type`, then one of the listed
       `options` (e.g. `kind/bug`, `kind/enhancement`, `kind/failing-test`,
       `kind/new-feature`) that matches the change.
     - The sensitivity `checkboxes` → `### <label>` with the full label
       text, then the option as a checked box, `- [x] <option label>`
       (you've scrubbed per the Confidentiality section).
     - Any other field (for example the version and connector fields in
       `cdc.yml`) → `### <label>` and its value, or `_No response_` when
       there is nothing to say. A version given there still gets its row
       in the Builds table.

     Keep the `### Issue Type` section even though the label is also passed
     in (a): automation labels the issue from it, and adds
     `kind/enhancement` when it is missing. A body for `docDB.yml`:

     ```
     ### Description

     #### Summary
     ...

     ### Issue Type

     kind/bug

     ### Warning: Please confirm that this issue does not contain any sensitive information

     - [x] I confirm this issue does not contain any sensitive information.
     ```

3. **Confirm the title and body with the user before creating.**

4. **Decide the assignee.** Don't ask. By default **leave the issue
   unassigned** — omit the `--assignee` flag entirely. Only when the user has
   explicitly named an assignee should you pass `--assignee <username>` (use
   `@me` if they asked to assign it to themselves).

5. Create a temp directory of your own with `mktemp -d`, so concurrent runs
   don't overwrite each other's body, write the body to a new file in it,
   and run (shown here unassigned; add `--assignee <username>` only if the
   user named an assignee in step 4):

   ```
   gh issue create \
     --repo yugabyte/yugabyte-db \
     --title "<title>" \
     --body-file <temp file> \
     --label "<template labels>,<kind/* label>"
   ```

6. Capture the issue number from the URL `gh issue create` prints.

### Step 3b: Create a JIRA ticket

1. Ask the user which project (e.g., `PLAT`) if not already known.
2. Don't ask about the assignee. By default leave the ticket unassigned; only
   when the user has explicitly named an assignee, set it accordingly.
3. **`DB` project only:** the field *"WARNING: Contains sensitive
   information? (Selecting "Yes" will not create a GH issue)"*
   (`customfield_11006`) is required. Pass it in `additional_fields`:
   - Sensitive (the only reason to file a `DB` ticket in JIRA) →
     `"customfield_11006": {"value": "Yes"}`.
   - Never set it to `No`: that publishes a GitHub issue with an empty body.
     If the issue isn't sensitive, go back and file it with Step 3a.
4. Load the Atlassian tool via ToolSearch, then call
   `mcp__claude_ai_Atlassian__createJiraIssue` with the confirmed summary and
   description. **Confirm the summary/description with the user before creating.**
5. Capture the resulting JIRA key.

### Step 4: Report back

Output:

- The issue URL (from `gh issue create`) or the JIRA key + link.
- The reference in the form you'd hand to `/create-pr`
  (a GitHub number like `#31151`, or a JIRA key like `PLAT-20518`).

For a security report (Step 1), report that no issue was filed and that the
user has the draft to send; there is no tracker reference.

If Step 1a found an existing issue instead, report its number, say that no
new issue was filed, and give the comment URL if you posted one. An open
issue serves as the tracker.

Then clean up any temp files created during this run.

## Notes

- Don't reuse an issue across unrelated in-flight work — file a fresh one when
  the change is unrelated, even if a related closed/merged PR used a similar
  issue.
- The GitHub title the template proposes (e.g. `[DocDB] Title`) is the raw issue
  title. The `[<issue>,...] <Component>: <Title>` PR/commit format is applied
  later by `/create-pr` — don't pre-format the issue title that way.
- This skill only *creates* the tracker. Opening the PR/diff is a separate step.
