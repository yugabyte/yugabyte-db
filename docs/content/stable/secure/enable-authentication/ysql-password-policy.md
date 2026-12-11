---
title: Password expiry and reuse
headerTitle: Configure password expiry and reuse in YSQL
linkTitle: Password expiry and reuse
description: Make YSQL passwords expire after a set time, and prevent users from reusing recent passwords.
headcontent: Enforce password rotation for roles that log in with a password
menu:
  stable:
    identifier: ysql-password-policy
    parent: enable-authentication
    weight: 727
type: docs
---

For roles that log in with a password, such as administrators and developers, you can require passwords to be changed regularly and prevent old passwords from being used again. YugabyteDB provides two controls:

- [Password expiry.](#password-expiry) A password expires a set time after it was last changed. After that, the role can't log in with it.
- [Password reuse prevention.](#password-reuse-prevention) A role can't set its password to one it has used recently, measured by number of changes, by time, or both.

These controls complement other password protections:

- [passwordcheck](../../../additional-features/pg-extensions/extension-passwordcheck/) enforces password complexity.
- [Login profiles](../ysql-login-profiles/) lock an account after repeated failed login attempts.

Password expiry and reuse prevention are configured separately from login profiles.

Many organizations manage passwords and identities outside the database, using a central identity provider with [LDAP](../../authentication/ldap-authentication-ysql/) or another [external authentication method](../../authentication/). In that setup, the identity provider enforces password rules, and you don't need these settings. Use the settings on this page when roles authenticate with passwords stored in the database and your policies require the database to enforce expiry and reuse rules.

## Configuration parameters

| Parameter | Description | Default | Allowed values |
| :--- | :--- | :--- | :--- |
| [yb_password_validity](../../../reference/configuration/yb-tserver/#yb-password-validity) | Time after a password is set before it expires. `0` means passwords don't expire. | `0` | `0` or more minutes. Accepts a unit, such as `'90d'`. |
| [yb_password_reuse_history](../../../reference/configuration/yb-tserver/#yb-password-reuse-history) | Number of most recent passwords a role can't reuse. `0` turns off this check. | `0` | `0` to `1024` |
| [yb_password_reuse_interval](../../../reference/configuration/yb-tserver/#yb-password-reuse-interval) | Time during which a password, once set, can't be reused. `0` turns off this check. | `0` | `0` to `52560000` minutes (100 years). Accepts a unit, such as `'365d'`. |
| [yb_allow_prehashed_passwords](../../../reference/configuration/yb-tserver/#yb-allow-prehashed-passwords) | Whether `CREATE ROLE` and `ALTER ROLE` accept a password that has already been hashed by the client. Must be `off` to set a reuse policy. | `on` | `on`, `off` |

For the time-based parameters, a value without a unit is a number of minutes. You can also specify a time unit: `min`, `h`, or `d`.

The policy parameters apply to roles, not to databases or sessions:

- To set a cluster-wide default, use the YB-TServer flag [ysql_pg_conf_csv](../../../reference/configuration/yb-tserver/#ysql-pg-conf-csv), or `ALTER ROLE ALL SET`.
- To set a value for one role, use `ALTER ROLE <role> SET`. A per-role value overrides the cluster-wide default.
- `SET` in a session, `ALTER DATABASE ... SET`, and `ALTER ROLE ... IN DATABASE ... SET` are rejected.

Only a superuser can set the policy parameters.

`yb_allow_prehashed_passwords` applies to the whole cluster. Set it using `ysql_pg_conf_csv` or `ALTER ROLE ALL SET`. A superuser can also change it for their own session with `SET`. While a reuse policy is in force, setting it to `on` is rejected until both reuse parameters are `0`.

## Password expiry

When `yb_password_validity` is set for a role, each time the role's password is set, YugabyteDB sets the role's expiry time to the current time plus the validity period. This is the same expiry time that the PostgreSQL `VALID UNTIL` clause sets, and you can see it in the `rolvaliduntil` column of `pg_authid`, or the `Attributes` column of the `\du` command in ysqlsh.

To make passwords expire 90 days after they are set, for all roles, add the parameter to the `ysql_pg_conf_csv` flag on each YB-TServer:

```sh
--ysql_pg_conf_csv=yb_password_validity=90d
```

Alternatively, set the default from ysqlsh:

```sql
ALTER ROLE ALL SET yb_password_validity = '90d';
```

To use a different period for one role:

```sql
ALTER ROLE app_admin SET yb_password_validity = '30d';
```

A value set with `ALTER ROLE ... SET` takes effect the next time the role connects, and applies to the role's next password change.

Keep the following in mind:

- If a `CREATE ROLE` or `ALTER ROLE` statement includes a `VALID UNTIL` clause, that value is used instead of the policy.
- Setting the parameter doesn't change the expiry of existing passwords. The policy applies at each role's next password change.
- Setting `yb_password_validity` back to `0` doesn't remove expiry times that were already set. To remove one, use `ALTER ROLE <role> VALID UNTIL 'infinity'`.
- You can't set `yb_password_validity` for a role that can't log in (`NOLOGIN`).
- A role can't change its own expiry time with `VALID UNTIL`. Only a superuser or a role with the `CREATEROLE` attribute can.

### When a password expires

After the expiry time, the role can't log in with its password. The client receives the standard password authentication failure, the same one it receives for a wrong password, so that a client that isn't logged in can't learn anything about the account. The reason, that the password has expired, is written to the server log.

Expiry uses the standard PostgreSQL `VALID UNTIL` behavior: after the time passes, password logins fail immediately. There is no grace period during which the role can still log in and change its password, and the role receives no warning as the time approaches. Plan for this in the following ways:

- Notify users before their passwords expire. For example, the following query lists roles whose passwords expire in the next 14 days:

    ```sql
    SELECT rolname, rolvaliduntil
    FROM pg_roles
    WHERE rolcanlogin
      AND rolvaliduntil BETWEEN now() AND now() + interval '14 days'
    ORDER BY rolvaliduntil;
    ```

- Have an administrator set a new password, or extend the expiry time, when a role's password has expired.

To let a role with an expired password log in again, a superuser can extend the expiry time:

```sql
ALTER ROLE app_admin VALID UNTIL '2027-06-30';
```

Alternatively, set a new password and a new expiry time in the same statement:

```sql
ALTER ROLE app_admin PASSWORD 'new-password' VALID UNTIL '2027-06-30';
```

Include `VALID UNTIL` whenever you set another role's password.

If the role is also assigned a [login profile](../ysql-login-profiles/), repeated login attempts while its password was expired may have locked it. Setting a new password or expiry time doesn't unlock the role. To unlock it, see [Lock and unlock roles](../ysql-login-profiles/#lock-and-unlock-roles):

```sql
ALTER ROLE app_admin ACCOUNT UNLOCK;
```

## Password reuse prevention

With reuse prevention on, YugabyteDB keeps a history of each role's passwords and rejects a password change that reuses one of them. You can limit reuse by count, by time, or both:

- `yb_password_reuse_history`: the role can't reuse any of its last N passwords.
- `yb_password_reuse_interval`: the role can't reuse a password it set within the given time. You can give the time in minutes or with a unit, such as `'90d'`, up to 100 years.

When both are set, a password is rejected if it matches either rule.

The history is stored in the `pg_yb_password_history` system catalog as hashed passwords in the same format as `pg_authid`. Like `pg_authid`, it isn't readable by ordinary roles. By default, only superusers and members of `yb_db_admin` can read it. Privileges on the two catalogs are separate: granting access to `pg_authid` doesn't grant access to `pg_yb_password_history`.

### Turn on reuse prevention

Reuse prevention needs the password in plaintext to compare it with the stored history, so you must first turn off [pre-hashed passwords](#pre-hashed-passwords).

{{< note title="Upgraded universes" >}}
After upgrading a universe to v2026.2 or later, reuse prevention isn't enforced until the [YSQL system catalog upgrade](../../../manage/upgrade-deployment/#2-upgrade-the-ysql-system-catalog) has completed. Until then, password changes succeed with the warning `password reuse policy is not enforced`.
{{< /note >}}

1. Turn off pre-hashed passwords for the cluster:

    ```sql
    ALTER ROLE ALL SET yb_allow_prehashed_passwords = off;
    ```

2. Set the reuse policy, for all roles or for specific roles:

    ```sql
    ALTER ROLE ALL SET yb_password_reuse_history = 5;
    ```

    ```sql
    ALTER ROLE app_admin SET yb_password_reuse_interval = '365d';
    ```

If you try to set a reuse policy while pre-hashed passwords are allowed, the statement fails:

```output
ERROR:  invalid value for parameter "yb_password_reuse_history": 5
DETAIL:  A password reuse policy cannot be enforced while pre-hashed passwords are accepted.
HINT:  Set yb_allow_prehashed_passwords to off first.
```

To set the parameters together using `ysql_pg_conf_csv`, turn off pre-hashed passwords in the same flag value:

```sh
--ysql_pg_conf_csv=yb_allow_prehashed_passwords=off,yb_password_reuse_history=5
```

### When a password is reused

When a role changes its own password to one that the policy disallows, the change fails:

```sql
ALTER USER app_admin PASSWORD 'pw_one';
```

```output
ERROR:  password matches a recently used password
DETAIL:  The last 3 passwords may not be reused.
HINT:  Choose a password that has not been used recently.
```

The `DETAIL` line describes whichever rules are in force.

### Password reuse design considerations

- A superuser, or a role with the `CREATEROLE` attribute, can always set another role's password, including a password that role used before. Reuse prevention limits what a role can choose for itself; it doesn't limit an administrator resetting an account. The new password is still added to the role's history and counts toward future checks. This lets administrators and password management tools reset an account without knowing its history.
- The check depends on the role that logged in. A role can't get around its own policy using `SET ROLE` or a `SECURITY DEFINER` function.
- History starts when the policy is turned on. Passwords set before then are not recorded and cannot be included in reuse checks.
- Renaming or dropping a role deletes its password history.
- With `yb_password_reuse_interval` set, every password set within the interval is kept, however many there are. Each password change by the role is checked against every kept password, so a long interval combined with frequent changes makes password changes slower.

### Pre-hashed passwords

PostgreSQL clients can hash a password before sending it, so that the server never receives the plaintext. For example, the ysqlsh `\password` command does this. Pre-hashed passwords are a good practice, and they are allowed by default. Turn them off only if you need the database to enforce password reuse prevention.

YugabyteDB can't compare a hashed password with the reuse history, because each stored hash uses its own random salt. So when `yb_allow_prehashed_passwords` is `off`, a hashed password is rejected:

```output
ERROR:  pre-hashed passwords are not accepted
DETAIL:  yb_allow_prehashed_passwords is off.
HINT:  Supply the password in plaintext; it is encrypted before being stored.
```

With pre-hashed passwords turned off, users change their password using `ALTER ROLE ... PASSWORD` with the new password in plaintext. Because the password then travels in plaintext between the client and the server, use [encryption in transit](../../tls-encryption/) for these connections.

A role with a reuse policy can't set its own password to a hashed value, even if pre-hashed passwords are allowed.

Pre-hashed passwords are always accepted during a YSQL major version upgrade.

A `ysql_dumpall` script created with `--globals-only` or `--roles-only` contains hashed passwords, which are rejected while pre-hashed passwords are turned off. To restore the passwords, do one of the following:

- Create the dump with `--include-yb-metadata`. The restore then accepts the hashed passwords.
- For a dump created without `--include-yb-metadata`, turn off the cluster-wide reuse policy by setting `yb_password_reuse_history` and `yb_password_reuse_interval` to `0`, set `yb_allow_prehashed_passwords` to `on`, and run the restore. Then set `yb_allow_prehashed_passwords` back to `off` and set the reuse policy again, including any per-role settings in the dump, which are rejected during the restore. If the policy is set using `ysql_pg_conf_csv`, each of these changes requires updating the flag and restarting.

Password history isn't included in the dump, so restored roles start with an empty history.

## Learn more

- [Password authentication](../../authentication/password-authentication/)
- [Create login profiles](../ysql-login-profiles/)
- [passwordcheck extension](../../../additional-features/pg-extensions/extension-passwordcheck/)
- [CREATE ROLE](../../../api/ysql/the-sql-language/statements/dcl_create_role/)
