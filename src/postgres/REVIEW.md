# Review conventions for src/postgres

These apply to changes under `src/postgres/` in addition to the repo-root [REVIEW.md](../../REVIEW.md). Report each at **MEDIUM** when a PR adds or edits the construct. Do not flag pre-existing code the PR merely touches. Skip this file for backport PRs.

## YB scan layering

The YB scan layer's conventions are in [src/backend/access/yb_scan/README](src/backend/access/yb_scan/README) and the header comments it points to. They apply anywhere under `src/postgres/`, not only under `src/backend/access/`. Flag a PR that does any of the following:

- Goes against an `access/yb_*.h` header's comment. The comment may limit which files include the header, which code calls the functions it declares, or what belongs in it. An include through another header counts as an include. Flag an include, call, or declaration that the comment does not allow. This includes a change to a header's comment that widens what it allows, such as adding a file to its includers, unless the PR says why. Cite the comment.
- Adds a new way for code above the access-method layer to read or lock relation rows without going through tableam, the index AM interface, or genam's systable functions, such as a direct pggate call or a new YB-only entry point. Ask why no AM interface, or a YB extension of one, fits. When the bypass is unavoidable, check that it is declared and documented as the README asks.
- Duplicates logic from a lower layer: planner code that reimplements what the executor or the AM decides at execution, or executor code that reimplements what the AM decides. Examples are which conditions bind to key columns and whether an index scan may recheck its conditions. Cite the duplicated code, and ask how the two can share it.

## GUC hooks

A GUC's hooks run on far more paths than `SET`. The check hook runs whenever a new value is supplied, even if only to validate it: `SET` and `set_config()`, function `SET` clauses, `ALTER ROLE` / `ALTER DATABASE ... SET` (validated when stored, applied at login), config reloads, parallel workers receiving the leader's values, and Connection Manager replaying a client's settings on another backend in an order of its own. The restore paths (`RESET`, `RESET ALL`, `DISCARD ALL`, `ROLLBACK`, the end of `SET LOCAL` or of a function's `SET` clause, and Connection Manager resetting a backend before another client uses it) call only the assign hook, so a check hook guards none of them. Flag a check hook, assign hook, or other code that breaks one of these rules, and name the rule.

Check hook:

- **Judge only the new value.** Not other GUCs, not session state, not the order GUCs are set in. Connection Manager replay, parallel-worker startup, config reloads and login-time `ALTER ROLE` / `ALTER DATABASE` settings set many GUCs in turn, in an order the hook doesn't control, so a check against another GUC's current value rejects valid final pairs. Example: `check_transaction_priority_lower_bound` / `_upper_bound` comparing against the other bound. The exception is a hook that refuses a change only inside a live transaction, based on that transaction's own state, as upstream `check_transaction_isolation` and `check_transaction_read_only` do. Those refuse only a change away from the current value.
- **No side effects.** An assign may never follow: storing an `ALTER ROLE ... SET` or a function's `SET` clause can validate the value without assigning it. Example: `pg_hint_plan.enable_hint_table`'s check hook enabling query IDs for the rest of the session.

Assign hook:

- **Don't do the check hook's job.** The value was already validated. An assign hook that checks a combination with another GUC (such as a `DCHECK` on a pair of bounds) fails partway through a multi-GUC restore.
- **Never fail.** It runs while aborting. No `ERROR`, and no call that can raise one, such as an RPC through `HandleYBStatus`.
- **Be idempotent.** The same value comes back again and again, on every restore and `RESET`. A one-shot action or a `NOTICE` must not fire on each call; arm it from the check hook through `extra` and disarm it in the assign hook, as `seed` does.
- **Set only your own GUC.** Not even through `SetConfigOption`. The hook runs inside the loops that initialize, reset and restore the GUC lists, so setting another GUC from it changes those lists mid-walk. Example: `yb_enable_cbo`.

Any code:

- **Only the GUC machinery changes a GUC's value.** Never write its C variable. `RESET`, `RESET ALL`, `DISCARD ALL`, `ROLLBACK`, parallel workers, `pg_settings` and the client all miss the change. Example: `yb_enable_base_scans_cost_model`'s assign hook writing `yb_enable_cbo`'s variable, which `RESET ALL` then leaves at `legacy_mode`.

## Metric names

For metrics added or renamed in `yb-extensions/yb_pg_metrics`, use the checks and severity in [src/yb/REVIEW.md](../yb/REVIEW.md#metric-names).
