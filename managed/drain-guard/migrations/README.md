# drain-guard database migrations

```
migrations/bootstrap.sql                     once per universe, by YBA, as a superuser
migrations/000001_create_drain_lock.up.sql   lock table
migrations/000002_grant_drain_guard.up.sql   access for the drain_guard role
```

## Order

Passwords never go on a command line. Process arguments show in `ps` and
`/proc/<pid>/cmdline` on the host that runs them and in command logs, and a command run
through `pods/exec` is also recorded in the Kubernetes API server's audit log. Every
password below goes over stdin, and the command reads the admin password into
`PGPASSWORD` itself, the way drain-guard runs ysqlsh (`internal/lock/db/exec.go`):

```
sh -c 'IFS= read -r PGPASSWORD; export PGPASSWORD; exec "$@"' sh <command> <args>
```

with the admin password as the first line of stdin. Setting `PGPASSWORD` in the
environment of a local process is also fine; through `pods/exec` it is not, since the
environment would be part of the exec request. ysqlsh, and the pgx and lib/pq drivers
that golang-migrate uses, read `PGPASSWORD` when the connection string has no password.

1. YBA runs the bootstrap as a superuser. It creates the `yb_drain_guard` database and the
   `drain_guard` login role, with a password YBA generates and stores in the drain-guard
   Secret. Generate it from letters and digits only, so it needs no quoting:

   ```
   <wrapper above> ysqlsh -h <tserver> -U yugabyte -v ON_ERROR_STOP=1 -f -
   ```

   with stdin:

   ```
   <admin password>
   \set dg_password '<generated-password>'
   <contents of migrations/bootstrap.sql>
   ```

2. YBA runs the migrations against the new database, as the same admin user (the
   `drain_guard` role cannot create tables or grant access), with the admin password in
   `PGPASSWORD` as above and no password in the URL:

   ```
   <wrapper above> migrate -path migrations \
     -database "yugabytedb://yugabyte@<tserver>:5433/yb_drain_guard?sslmode=verify-full&sslrootcert=/opt/certs/ca.crt" \
     up
   ```

   Use the `yugabytedb://` scheme (golang-migrate's YugabyteDB driver) rather than
   `postgres://`. Leave out the `sslmode` and `sslrootcert` parameters if client-to-node
   encryption is off.

3. drain-guard connects as `drain_guard` at runtime.

### How drain-guard logs in

drain-guard logs in as `drain_guard` in one of three ways, set by `--db-auth`:

| `--db-auth` | Connection | Credential | hba rule it needs |
|---|---|---|---|
| `password` | TCP to `--db-hosts` | password | a `hostssl` (or `host`) rule with `scram-sha-256` or `md5` |
| `cert` | TLS to `--db-hosts` | client certificate | `hostssl yb_drain_guard drain_guard all cert` |
| `local` | `--db-local-socket` in a tserver pod | password | `local yb_drain_guard drain_guard scram-sha-256` |

The role always keeps its password, so a universe can switch between the modes by changing
drain-guard's flags. YSQL's generated rules include no `local` rule for `drain_guard`, so YBA
adds that one for `local`. For `cert`:

- YBA issues a certificate with CN `drain_guard` from the universe's client root CA, mounts it
  at `--db-sslcert` and `--db-sslkey`, and rewrites the files when it rotates the universe's
  certificates. drain-guard uses the new pair for its next connection.
- YBA puts this rule first in the universe's `ysql_hba_conf_csv`, since the first matching
  rule decides:

  ```
  hostssl yb_drain_guard drain_guard all cert
  ```

  It covers only TLS connections to this database as this role, so `--db-auth=local` still
  logs in with the password. If the CN cannot be `drain_guard`, add `map=<name>` and a
  matching `ysql_ident_conf_csv` entry.

With the rule in place, `--db-auth=password` over `--db-hosts` is refused, because the
certificate rule matches first; remove the rule before switching back to it.

On a universe upgrade, YBA runs `migrate ... up` again; already-applied versions are skipped.

## YBA task lease

YBA tasks that take pods down (upgrades, restarts, edit, resize, node replacement) hold the
same row as evictions, so the two exclude each other across all of the universe's
Kubernetes clusters. Other tasks, such as backups, do not take it. YBA connects as the admin
user, and every time comes from the database clock, as it does for drain-guard.

Acquire, before the first step that takes a pod down. This also re-takes a lease the same
task already holds, e.g. after a YBA restart resumes the task:

```sql
INSERT INTO drain_lock AS l (universe_id, owner_type, phase, owner_uid, created_at, updated_at, expires_at)
VALUES ($1, 'yba', 'yba_task', $2, now(), now(), now() + make_interval(secs => $3))
ON CONFLICT (universe_id) DO UPDATE SET
  cluster = NULL, pod = NULL, owner_type = 'yba', reason = NULL,
  server_uuid = NULL, server_host = NULL, server_seqno = NULL, allowed_at = NULL,
  phase = 'yba_task', owner_uid = EXCLUDED.owner_uid,
  created_at = now(), updated_at = now(), expires_at = EXCLUDED.expires_at
WHERE l.expires_at <= now() OR (l.phase = 'yba_task' AND l.owner_uid = EXCLUDED.owner_uid)
RETURNING created_at
```

`$3` is the TTL, e.g. 60s. No row returned means
an eviction or another task holds the lock: retry until it expires. A passed eviction holds
it until its server is seen down by the next eviction, or for at most
`--eviction-settle-timeout` (7m), so YBA must be prepared to wait that long.

Renew every TTL/3 or so, retrying transaction conflicts and leader changes:

```sql
UPDATE drain_lock SET expires_at = now() + make_interval(secs => $3), updated_at = now()
WHERE universe_id = $1 AND phase = 'yba_task' AND owner_uid = $2 AND expires_at > now()
```

If a renewal updates no row, the lease is lost and an eviction may have been approved. The
task must stop before its next step that takes a pod down; nothing in the database enforces
this. To continue, the task acquires the lease again and re-runs its safety checks.

Release when the task ends, whether it succeeds or fails:

```sql
DELETE FROM drain_lock WHERE universe_id = $1 AND phase = 'yba_task' AND owner_uid = $2
```

The lease covers approvals, not outages: a server YBA restarted can still be down when the
lease is released, and the next eviction's check sees it as down. YBA keeps its own per-node
safety checks.

If the lock database is unavailable, drain-guard denies every eviction, so a YBA task,
such as one recovering the universe, can go ahead without the lease. It should keep trying
to acquire it, so it holds the lease once the database is back.

## Notes

- Each migration file holds a single statement, so a failure never leaves a file half applied.
- `SPLIT INTO 1 TABLETS` is YugabyteDB syntax. The table only ever holds one row per universe.
- Migrations are forward-only, so each one must keep working with the previous drain-guard
  release, which runs against it after a YBA rollback. To remove drain-guard from a universe,
  drop the `yb_drain_guard` database and the `drain_guard` role.
