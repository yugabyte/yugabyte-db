---
description: Backport a commit, or a merged PR stack, to one or more YugabyteDB release branches as GitHub PRs
argument-hint: <commit-sha> [<commit-sha> ...] [<branch> ...] | --stack <pr> [<branch> ...]
allowed-tools: Bash(.agents/scripts/backport-commit.sh *)
model: sonnet
---

Backport a merged commit to one or more YugabyteDB release branches using the bundled `backport-commit.sh` at `.agents/scripts/backport-commit.sh`. The script handles cherry-picking, message rewriting, fork detection, push, and PR creation. Wrap it with conflict-resolution logic: trivial whitespace conflicts are fixed automatically; anything more complex is escalated to the user.

**This command produces GitHub PRs, and is the default for every backport** — including commits that landed via Phorge, since Phorge is being retired (no new diffs from 2026-11-23). The script records a Phorge original as `Original commit: <sha> / D<id>`. Given a `Dxxxxx` revision ID instead of a SHA, find the landed commit with `git log origin/master -n1 --format=%H --grep='^Differential Revision: .*/Dxxxxx$'` and pass that. Use `/backport-diff` only if the user explicitly asks for a Phorge backport.

**Always pass the full branch list in a single invocation.** After each successful branch, the script chains the next branch's cherry-pick from the previous branch's task branch — so a conflict you resolve on `b2` carries forward, and `b3+` typically apply cleanly without re-resolving the same conflict.

## Inputs

Parse `$ARGUMENTS` (whitespace-separated):
- `<commits>` = the leading tokens of >=7 hex chars, each merged to `master` and reachable from `origin`. Several commits make a stack backport; see [Stacks](#stacks).
- `--stack <pr>` = instead of commits: a PR (or stack number) of a merged GitHub PR stack. The user may also just name a stacked PR and ask to backport "the stack".
- `<branches>` = remaining tokens. **Optional.**

If neither a commit nor a stack is given, stop and ask the user.

If no `<branches>` are provided, ask the user which release branches to target before invoking the script. Do **not** rely on the script's interactive prompt mode — Claude Code's Bash tool cannot answer interactive `read -p` prompts and the run will hang. For the candidate list, see the supported release series at <https://docs.yugabyte.com/stable/releases/ybdb-releases/> — the release branch name is the series without the leading `v` (`v2025.2` → `2025.2`). Backport to the branches that actually carry the affected code.

For a security fix, including a dependency bump made for a CVE, `src/AGENTS.md` § Security and customer-sensitive changes sets the targets. Propose that list, also when the user passed a shorter one, and let the user confirm it. To find the point-release branches of a series, with `<upstream>` being the remote whose URL is `yugabyte/yugabyte-db`:

```
git ls-remote --heads <upstream> '<series>.*'          # e.g. 2025.2.10
git ls-remote --tags <upstream> 'v<series>.<n>.0'      # empty: not shipped yet
git fetch <upstream> <series> <series>.<n>
git log -1 --format=%cs "$(git merge-base <upstream>/<series> <upstream>/<series>.<n>)"   # when it was cut
```

List a point-release branch right after its series branch so its cherry-pick chains from there.

```
$ARGUMENTS
```

## Prerequisites

- `gh` CLI installed and authenticated (`gh auth status`).
- A fork of `yugabyte/yugabyte-db` to push to: the authenticated `gh` user's personal fork by default, or `YB_GH_FORK=<owner>/<repo>`, any fork of it, including one owned by the `yugabyte` org (e.g. `yugabyte/yugabyte-db-dev`).

## Workflow

### Step 1: Run the backport script with all branches at once

```
.agents/scripts/backport-commit.sh <commit> <branch1> <branch2> ...
```

Tee the output for inspection:

```
.agents/scripts/backport-commit.sh <commit> <branch1> <branch2> ... 2>&1 | tee /tmp/claude/backport.log
```

Exit codes:
- `0` — all branches succeeded. PR URLs are the `https://github.com/...` lines in the output, one per branch.
- `2` — cherry-pick hit conflicts on one branch; the script prints the workspace path, the conflicted task branch (`backport-<id>-<branch>`), and a suggested rerun line, then exits.
- other — pre-flight failure (dirty workspace, unknown commit, missing `gh`, etc.). Report to the user.

### Step 2: Resolve conflicts (only if exit code 2)

The script's failure message names the workspace and the conflicted task branch. `cd` to that workspace and run `git status` to list conflicted files.

For **each** conflicted file, run `git diff` (and, if useful, `git diff --check` for whitespace-only markers) and classify the conflict:

- **Trivial — resolve automatically without asking:**
  - Pure whitespace differences (tabs vs. spaces, trailing whitespace, indentation only).
  - Line-ending differences.
  - Conflicts where both sides are byte-identical after whitespace normalization.
  - Adjacent-but-non-overlapping hunks that git could have merged with a wider context window.

- **Non-trivial — stop and ask the user:**
  - Any logic, identifier, or signature change on either side.
  - Code that has been refactored, renamed, moved, or restructured between `master` and the release branch.
  - Anything where choosing a side requires understanding intent.

  Show the user the conflicted file(s) and a summary of the conflict, then ask whether you should attempt the merge or whether they want to take over. Do not guess.

After resolving each file:
1. `git add <file>` — stage the resolution.

Once **all** conflicts are resolved (and only then):

2. `git cherry-pick --continue --no-edit` to land the resolved commit. Use `--no-edit` so the original commit message is preserved verbatim — the script re-derives the subject/body from `$commitid` on rerun, so anything you type here gets discarded anyway. If the resolved diff is empty, run `git cherry-pick --skip` instead.

3. **Track every resolution, trivial or not.** Any conflict you touched by hand needs a paper trail in Step 4 so a reviewer can see what was changed vs. the original commit. Record each one as an entry for Step 4: `<path>:<line>`, a short reason code such as `adjacent-lines` (only the surrounding lines differ on the branch) or `missing-prerequisite` (something the change depends on is not on the branch), and a short summary of the resolution. For trivial cases a one-liner is fine ("accepted cherry-pick's added block; branch had no code at that location"); for non-trivial cases, expand to one line per hunk you reasoned about. May be multiple lines per file. Group the entries by step: the branch the cherry-pick came from (check the script output for the source) and the branch it went to. Example:
   ```
   ### master --> 2025.2
   - `src/yb/master/catalog_manager.cc:1843` — [missing-prerequisite] dropped the `epoch` argument, which 2025.2's `AddTask` signature lacks
   - `src/yb/master/catalog_manager.h:412` — [adjacent-lines] placed the new method after 2025.2's extra private method
   ```

4. **Run the linter** from the repo root and confirm it is clean before re-running:
   ```
   ./build-support/lint.sh --rev origin/<release-branch>
   ```
   Pass `--rev` explicitly: a backport task branch has no `@{upstream}`, and `lint.py`'s fallback base is a guess at best. If the linter reports errors, fix them, `git add` the fixes, and `git commit --amend --no-edit`. Do not proceed until lint output is clean.

5. Re-run the script with `-x <conflicted-branch>` and the **same full branch list** as the original invocation:
   ```
   .agents/scripts/backport-commit.sh -x <conflicted-branch> <commit> <branch1> <branch2> ...
   ```
   The script will skip branches that already have backport PRs, apply `-x` to skip the cherry-pick on the conflicted branch (using your resolved commit), then continue with the remaining branches — chaining their cherry-picks from the resolved task branch so they typically apply cleanly without re-resolving.

If a *later* branch in the same run also hits conflicts, repeat this step for that branch (with a fresh `-x <new-conflicted-branch>`). Continue until the script exits `0`.

### Step 3: Capture PR URLs

Extract every `https://github.com/...` URL printed by `gh pr create` from the (possibly multi-run) script output. Each successfully backported branch produces one PR.

### Step 4: Comment the merge conflicts on the PR

Comment on **every** backport PR, including one that applied cleanly, and list every resolution, trivial or not. Without a comment, a reviewer cannot tell a clean cherry-pick from a skipped step, and has to diff the backport against the original commit to find out. "Trivial" describes how easy the resolution was, not whether it warrants disclosure.

Post the notes as a PR comment, not in the PR body: the body becomes the commit message on merge, and conflict notes are of no use to a reader of the release branch's history.

Each comment lists every cherry-pick step from `master` onto its branch, starting with the one onto this branch; a step that applied cleanly gets `No conflicts.` Take the steps from wherever they are recorded: your Step 2 notes, or the comment on an earlier branch's PR when that branch was backported in another session.

Write the comment to `/tmp/claude/pr-conflicts-<pr-number>.md`, starting with a `## Merge conflicts` heading and ending with the agent signature from `src/AGENTS.md`. For example, a 2024.2 PR chained cleanly from the 2025.2 backport, which needed resolution:

```
## Merge conflicts

### 2025.2 --> 2024.2
No conflicts.

### master --> 2025.2
- `src/yb/master/catalog_manager.cc:1843` — [missing-prerequisite] dropped the `epoch` argument, which 2025.2's `AddTask` signature lacks
- `src/yb/master/catalog_manager.h:412` — [adjacent-lines] placed the new method after 2025.2's extra private method

---
_automated · Claude Code (<model>)_
```

Then post it through the REST API:

```
gh api /repos/yugabyte/yugabyte-db/issues/<pr-number>/comments -F body=@/tmp/claude/pr-conflicts-<pr-number>.md
```

If the resolution changes later, find the `## Merge conflicts` comment you posted on the PR and edit it (`gh api -X PATCH /repos/yugabyte/yugabyte-db/issues/comments/<comment-id> -F body=@/tmp/claude/pr-conflicts-<pr-number>.md`). If there is none, post one. If there is more than one, stop and tell the user.

A PR opened before this convention may have the notes in a `## Merge conflicts` section of its body instead: remove that section from the body (commands in `.agents/docs/pr-metadata-sync.md`) and post the comment.

### Step 5: Check each PR body against its branch

The script copies the original's summary and test plan into every PR body verbatim, and the body becomes the commit message on the release branch. Check the body of every backport PR, conflicted or clean, and correct whatever is wrong for its branch:

- **Summary:** a behavior, flag, tool or test that differs or is absent on the branch. A resolution is the most common cause, but not the only one: the summary may describe `master` state that the branch never had.
- **Test plan:** it records what was run on `master`. Say what was run on this branch: the script lints every branch it publishes, and Jenkins runs the tests. Adjust any build command you keep to the flags the branch takes, and drop results nobody checked here, such as "fails without the fix".

Each PR body is built from the original commit, so a correction made on one branch does not reach the branches chained from it: check each one. Update a body with the commands in `.agents/docs/pr-metadata-sync.md`.

A security fix (`src/AGENTS.md` § Security and customer-sensitive changes) is the exception: keep the original's plain wording, and put branch differences in its JIRA ticket instead.

### Step 6: Report back to the user

Output a single summary listing, per branch:
- The PR URL.
- Whether merge conflicts were resolved on that branch (and trivial vs. non-trivial), or whether it chained cleanly from a resolved predecessor.
- What you corrected in its body.
- Any branch that was skipped or aborted, and why.

## Stacks

To backport several dependent commits, pass them all, bottom first, or pass `--stack <pr>` for a merged GitHub PR stack:

```
.agents/scripts/backport-commit.sh --stack <pr> <branch1> <branch2> ...
.agents/scripts/backport-commit.sh <commit1> <commit2> <commit3> <branch1> <branch2> ...
```

`--stack` takes the stack's merged layers in order and leaves out unmerged ones with a warning. On each release branch the script opens a **stacked PR**: one layer per commit, on `feature-stack/backport-<branch>-<feature>/<change>` branches pushed to `yugabyte/yugabyte-db` (stacks cannot use fork branches), linked with `gh stack link`. It reuses the original stack's `<feature>/<change>` names when they exist, else the short SHAs. It needs the `gh stack` extension (see the stack-prs skill), and it drops any layer whose commit the branch already contains.

Only the top layer runs Jenkins. Every PR below it gets `Jenkins: skip` in its body, because the top layer's build contains the whole stack. So land the stack only as a whole, after Jenkins passes on the top PR.

The steps above apply per layer, with these differences:

- **Resuming.** On a conflict or lint failure, the script stops on that layer's task branch. Resolve and `git cherry-pick --continue --no-edit` as in Step 2 (or amend the lint fix), then re-run **the same command, without `-x`**. The script reuses every layer branch that already holds its one commit, even if the release branch has moved on since, and every layer that already has an open PR, and continues from there. A layer whose backport PR already merged is dropped, and the next branch chains from its merge commit. Never rewrite a layer below the one being resolved: the layers above are built on its SHA.
- **Chaining.** Each layer on the next branch is cherry-picked from the same layer on the previous branch, so a resolution carries forward.
- **Annotating.** Step 4 applies per layer PR: annotate each PR whose layer you resolved, or that chained from a resolved layer.
- **Reporting.** In Step 5, list every layer PR per branch, bottom first, and name the top one as the PR whose Jenkins run covers the stack.

After the PRs are open, the stack is an ordinary stack: update, sync, and land it with the stack-prs skill (`gh stack merge`, not `gh pr merge`). The script deletes its local layer branches when it finishes, so before updating a layer, run `gh stack checkout <top-pr>` to get the stack locally. Landing needs no local branches.

## Notes

- The script auto-detects reviewers from the originating PR (union of pending review requests and actual reviewers, minus bots and self) — do not pass `-r` unless the user asks for a different list.
- For a Phorge-landed original, the script maps the `Reviewers:` / `Reviewed By:` names in the commit body to GitHub logins through the internal roster (`yugabyte/eng-team`, `scripts/lib/yb-eng.json`). If it warns that it could not read the roster, or that it skipped people who are missing from it, tell the user which names were not requested and ask whether to pass `-r`.
- The script auto-links the originating PR in the backport body via the `/repos/<repo>/commits/<sha>/pulls` API; do not duplicate that link manually.
- `master` is silently skipped by the script if passed as a branch — that's expected.
- If a backport PR from the fork's `backport-<id>-<branch>` branch already exists, the script logs and skips it. Treat that as a no-op success for that branch.
- Do **not** bypass the script's dirty-workspace check by stashing or `git checkout -- .` without confirming with the user — those changes may be the user's in-progress work.
- Do **not** pass `-n` (preview mode) unless the user explicitly asks for a dry run; the command is meant to actually publish PRs.
- For a security fix (`src/AGENTS.md` § Security and customer-sensitive changes), run the backports as soon as the master PR is approved so every branch can merge the same day, and keep the original's plain wording: never add which releases still lack the fix.
