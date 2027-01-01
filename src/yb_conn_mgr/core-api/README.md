# What the pooler needs from PostgreSQL core

Changes to PostgreSQL itself that the pooler in `../odyssey` depends on, as reference patches
against stock PostgreSQL. `pg<major>/` holds those for one major version. They apply with
`patch -p1` in the root of a PostgreSQL source tree.

YugabyteDB does not apply them: its PostgreSQL in `src/postgres` has the same changes already.

| Patch | Purpose |
|---|---|
| `pg19/0001-Build-be_tls_init-for-the-connection-pooler.patch` | Lets the pooler compile `be-secure-openssl.c`, so that it sets up TLS for its clients the way PostgreSQL does. |

## Use

`../odyssey/scripts/build-standalone.sh --pg-source <PostgreSQL source tree>` copies the two files
that the pooler compiles, `be-secure-openssl.c` and `be-secure-common.c`, and applies all patches of
the major version to the copies. The source tree is not modified, and the installed PostgreSQL that
the pooler is built against does not have to be patched.

## Updating a patch

The code under `YB_CONN_MGR` has to stay the same as in YugabyteDB's
`src/postgres/src/backend/libpq/be-secure-openssl.c`. When that changes, or when the patch no longer
applies to a new minor release:

1. Apply the patch to the stock source of the latest minor release, resolving any conflict.
2. Port the change. Leave out YugabyteDB's other changes to the file: they use `Port` fields and
   headers that stock PostgreSQL does not have.
3. Compare the results. Only the include of `common/base64.h`, the declaration of
   `yb_be_tls_set_peer_cert_info()` and comments may differ:

   ```bash
   diff <(unifdef -DYB_CONN_MGR <patched file>) <(unifdef -DYB_CONN_MGR <YugabyteDB's file>)
   ```

4. Replace the diff in the patch file, and keep the description above it up to date.
