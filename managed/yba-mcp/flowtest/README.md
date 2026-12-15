# yba-mcp flow tests

`flowtest` runs the day-0 flow tests (PLAT-24333 to PLAT-24338) through yba-mcp with no AI
client. It starts `yba-mcp serve --allow-writes` over stdio as an MCP client, runs the tool
calls of a flow file in order, and answers each write confirmation as the flow says. After the
flow, it fails if the value of a `YBA_MCP_*` variable is in the call log, the transcript, or
the server's stderr. For a variable that names a GCP or OCI key file, it also looks for each
line of the key in the file. It skips `YBA_MCP_VAULT_ADDR`, `YBA_MCP_AWS_REGION` and
`YBA_MCP_OCI_REGION`, which flows pass in flags on purpose.

The flows make real configs, universes, and backups on the target YBA. Nothing deletes them.

## Run one flow

1. Build yba-mcp with its manifest: `make yba-mcp` in `managed/yba-mcp`. The binary is in
   `bin/<os>-<arch>/`; pass the CLI that the build made with `--cli-path`.
2. Register the YBA as a target (see `../README.md`), for example `local`.
3. List the values that the flow needs, by tag:

   ```sh
   go run ./flowtest --flow flowtest/flows/24334-storage-configs.yaml --check
   ```

4. Put the values in a YAML file (`NAME: value`), or set `FLOW_<NAME>` in the environment,
   which wins. Set cloud secrets only as `YBA_MCP_*` variables, never as values.
5. Run the flow. `--tags` runs the untagged steps and the steps with one of the tags:

   ```sh
   go run ./flowtest --yba-mcp bin/darwin-arm64/yba-mcp \
     --cli-path ../yba-cli/bin/darwin-arm64/yba --target local \
     --flow flowtest/flows/24334-storage-configs.yaml --tags nfs --values my-values.yaml
   ```

The output folder (`--out`, default a new temp folder) has `transcript.jsonl` (each tool call
and its result, and the confirmation text of each write), `server.stderr`, and `calls.log`
(the server's call log, unless `--call-log` names another file). The exit code is 0 only if
every step passed and the secret scan found nothing.

Other flags: `--target-file`, `--cli-path`, `--call-timeout` (one tool call, default 2m),
`--server-call-timeout` (the server's `--call-timeout`), and `--secret-env` (more variables
to scan for, such as the one that holds the password in `AUTH_TEMPLATE`).

## Flow files

A flow is a list of steps. Each step calls one tool with `args`, and checks the result:

| Key | Meaning |
|---|---|
| `tags` | The step runs only with a matching `--tags`, or with no `--tags`. |
| `confirm` | `accept`, `decline`, or `cancel`: the answer to the write confirmation. |
| `expect.error` | The result must be an error with this text. Without it, no error. |
| `expect.contains`, `expect.not_contains` | Text that the result must have, or not have. |
| `expect.confirm_contains` | Text that the confirmation must have. |
| `task` | Poll `yba_get_task` until the task ends: `timeout`, `interval`, `status`. |
| `save` | Save a value from the JSON result (dot path, numbers index arrays). |

`${NAME}` takes a value from, highest first: a value saved by an earlier step, `FLOW_<NAME>`,
the values file, then the flow's `defaults`. `${TARGET}` is `--target`, and `${RUN_ID}` is a
new short ID per run, so names do not clash between runs. Give local files as absolute paths:
the confirmation shows the absolute path, and the flow checks it.

## Values and accounts per flow

Each flow but 24338 also checks that a secret flag is refused before the confirmation. That
step and the list steps need no account. 24338 has no tags: all its steps need a universe.

Secrets are the `YBA_MCP_<NAME>` variables; the list gives `<NAME>`.

- 24333 providers
  - `aws`: `AWS_REGION`, `AWS_ZONE`, `AWS_VPC_ID`, `AWS_SG_ID`, `AWS_SUBNET_ID`. Secrets:
    `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`. Needs AWS.
  - `gcp`: `GCP_PROJECT`, `GCP_NETWORK`, `GCP_REGION`, `GCP_SUBNET`. Secret:
    `GOOGLE_APPLICATION_CREDENTIALS` (a file path). Needs GCP.
  - `azure`: `AZURE_REGION`, `AZURE_ZONE`, `AZURE_VNET`, `AZURE_SUBNET`. Secrets:
    `AZURE_CLIENT_ID`, `AZURE_CLIENT_SECRET`, `AZURE_SUBSCRIPTION_ID`, `AZURE_TENANT_ID`,
    `AZURE_RG`. Needs Azure.
  - `k8s`: `K8S_KUBECONFIG_FILE`, `K8S_PULL_SECRET_FILE`, `K8S_REGION`, `K8S_ZONE`,
    `K8S_TYPE`. Needs a k8s cluster.
- 24334 storage configs
  - `aws`: `S3_BUCKET`. Secrets: `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY`. Needs AWS.
  - `gcp`: `GCS_BUCKET`. Secret: `GOOGLE_APPLICATION_CREDENTIALS`. Needs GCP.
  - `azure`: `AZURE_STORAGE_ACCOUNT`, `AZURE_CONTAINER`. Secret: `AZURE_STORAGE_SAS_TOKEN`.
    Needs Azure.
  - `nfs`, `local`: `NFS_BACKUP_LOCATION`. Local YBA.
- 24335 certs
  - `self-signed`, `local`: `SELF_SIGNED_ROOT_CERT`, `SELF_SIGNED_KEY`. Local YBA.
  - `custom-ca`, `local`: `CUSTOM_CA_ROOT_CERT`, and the `CUSTOM_CA_*_ON_NODE` paths. Local
    YBA.
  - `vault`: `VAULT_ADDR`, `VAULT_PKI_ROLE`, `VAULT_PKI_MOUNT`. Secret: `VAULT_TOKEN`. Needs
    Vault with a PKI engine.
  - `cert-manager`, `local`: `CERT_MANAGER_ROOT_CERT`. Local YBA.
- 24336 KMS configs
  - `aws`: `AWS_KMS_REGION`, `AWS_CMK_ID`. Secrets: `AWS_ACCESS_KEY_ID`,
    `AWS_SECRET_ACCESS_KEY`. Needs AWS.
  - `gcp`: `GCP_KEY_RING`, `GCP_CRYPTO_KEY`, `GCP_KMS_LOCATION`. Secret:
    `GOOGLE_APPLICATION_CREDENTIALS`. Needs GCP.
  - `azure`: `AZURE_KEY_VAULT_URL`, `AZURE_KEY_NAME`. Secrets: `AZURE_CLIENT_ID`,
    `AZURE_CLIENT_SECRET`, `AZURE_TENANT_ID`. Needs Azure.
  - `vault`: `VAULT_ADDR`, `VAULT_TRANSIT_MOUNT`, `VAULT_TRANSIT_KEY`. Secret: `VAULT_TOKEN`.
    Needs Vault with a transit engine.
  - `oci`: `OCI_REGION`, `OCI_COMPARTMENT_ID`, `OCI_VAULT_ID`, `OCI_KEY_NAME`. Secrets:
    `OCI_FINGERPRINT`, `OCI_PRIVATE_KEY_FILE`, `OCI_TENANCY`, `OCI_USER`. Needs OCI.
- 24337 universes
  - `vm`: `VM_PROVIDER_CODE` (aws, gcp, or azu), `VM_PROVIDER_NAME`, `VM_REGION`,
    `ROOT_CA_NAME`, `KMS_CONFIG_NAME`, `AUTH_TEMPLATE`. Needs the provider's cloud and the KMS.
  - `k8s`: `K8S_PROVIDER_NAME`, `K8S_ROOT_CA_NAME`, `KMS_CONFIG_NAME`, `AUTH_TEMPLATE`. Needs
    a k8s cluster and the KMS.
- 24338 backup, schedule, restore: `UNIVERSE_NAME`, `STORAGE_CONFIG_NAME`, `KMS_CONFIG_NAME`.
  Needs a universe from 24337 with one YSQL table, and storage that its nodes can reach.

Values with a default (`--check` shows it) can be left out. The 24336 flow runs the server
with `--preview`, because `ear oci create` is a preview command. The 24337 flow uses
`NUM_NODES` and `REPLICATION_FACTOR` (default 1) and needs the configs that the 24333, 24335,
and 24336 flows made: pass their names, which have the form `ft-<RUN_ID>-<kind>`.

`AUTH_TEMPLATE` is a YAML file that holds the passwords, which never go in a flag:

```yaml
ysql-password: <password>
ycql-password: <password>
```

Put the same password in a variable and name it in `--secret-env`, so the scan checks it.

## On a local YBA with no cloud account

These run on a local YBA alone (`--tags local`): the list steps and secret-flag checks of
the flows 24333 to 24337, the 24334 NFS storage config, and the 24335 self-signed, custom CA, and
cert-manager certs. Make the cert files with openssl, for example:

```sh
openssl req -x509 -newkey rsa:2048 -nodes -days 30 -subj "/CN=flowtest" \
  -keyout /tmp/ft/ca.key -out /tmp/ft/ca.crt
```

and use `/tmp/ft/ca.crt` for each root cert and `/tmp/ft/ca.key` for `SELF_SIGNED_KEY`.
The Vault steps also run with a local dev Vault (`vault server -dev`) with the PKI and transit
engines on. Providers, cloud storage configs, cloud KMS configs, universes, and backups need
the cloud account or k8s cluster in the table.
