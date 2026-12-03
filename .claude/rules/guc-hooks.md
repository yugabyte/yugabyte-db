---
paths:
  - "src/postgres/**"
  - "src/postgres/**/*"
---

# GUC check and assign hooks

You are changing code that may add a GUC, change a GUC's check or assign hook,
or set a GUC's value.  A hook runs for far more than `SET`: `RESET`, `RESET
ALL`, `DISCARD ALL`, `ROLLBACK`, config reloads, parallel workers and
Connection Manager's replay of a client's settings on another backend all go
through it, in orders the hook doesn't control.

Before you write or change a hook, or any code that sets a GUC, read the "GUC
hooks" section of `src/postgres/REVIEW.md` and follow it.  It covers the rules
reviewers check: a check hook judges only the new value and has no side
effects; an assign hook doesn't redo the check hook's validation, never fails,
is idempotent and sets only its own GUC; and only the GUC machinery changes a
GUC's value, never a direct write to its C variable.
