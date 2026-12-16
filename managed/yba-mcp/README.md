# yba-mcp

A local MCP server (stdio) that lets AI clients run `yba` CLI commands on YugabyteDB Anywhere.
It ships with the `yba` CLI of the same version. Phase 1 reads by default; with
`--allow-writes` it also runs the day-0 creates, each after the user confirms it.

## Set up

1. Log in to each YBA with the bundled CLI once. This writes a CLI config file with the host
   and an API token:

   ```sh
   mkdir -p ~/.yba-cli/prod
   ./yba auth --directory ~/.yba-cli/prod
   ```

2. Register the config file as a target. The model sees the target name, host and config file
   path, never the token:

   ```sh
   ./yba-mcp targets add prod ~/.yba-cli/prod/.yba-cli.yaml
   chmod 600 ~/.yba-cli/prod/.yba-cli.yaml
   ```

3. Add the server to the AI client. Claude Code:

   ```sh
   claude mcp add yba -- /path/to/yba-mcp serve
   ```

   Cursor and Claude Desktop:

   ```json
   {"mcpServers": {"yba": {"command": "/path/to/yba-mcp", "args": ["serve"]}}}
   ```

   VS Code (`.vscode/mcp.json`):

   ```json
   {"servers": {"yba": {"type": "stdio", "command": "/path/to/yba-mcp", "args": ["serve"]}}}
   ```

## Tools

| Tool | What it does |
|---|---|
| `yba_list_targets` | Registered targets: name, host, config path. Never a token. |
| `yba_search_commands` | Searches CLI commands. Each hit has a class: read, write, or denied. |
| `yba_get_command_help` | Help text and allowed flags of one command. |
| `yba_run_read` | Runs one read command with `-o json`. Takes `fields`, `offset` and `limit`. |
| `yba_get_task` | Status of one task by UUID, with the errors of its failed subtasks. |
| `yba_run_write` | Only with `--allow-writes`. Runs one write after the user confirms it. |

## Flags of `yba-mcp serve`

- `--preview`: enable the CLI's preview commands (`YBA_FF_PREVIEW=true`).
- `--target-file <path>`: target registry, default `~/.yba-mcp/targets.yaml`.
- `--call-timeout <duration>`: per-call timeout, default 45s. It also counts the wait for a
  free CLI slot, and stays below the 60s request timeout of common MCP clients.
- `--max-result <bytes>`: max size of one tool result, default 40000, at least 8000. Keep it
  under the AI client's limit: Claude Code cuts a result at about 25k tokens.
- `--cli-path <path>`: a `yba` binary other than the bundled one. It must be the same version.
- `--rate-limit <n>`: max CLI calls per target per minute in this server process, default 60,
  0 turns it off. Each AI client session starts its own process, so two sessions can each make
  `n` calls. A call over the limit is an error with the time to wait. A reused page and help
  do not count.
- `--call-log <path>`: local call log, default `~/.yba-mcp/calls.log`. An empty value turns it
  off.
- `--allow-writes`: add `yba_run_write`. Without it, the tool is not listed.

## Call log

Every tool call adds one JSON line to the call log: time, client name, tool, target, command
path, flags, CLI status and exit code, duration in ms, and whether it failed. The status is
`ran` (with the exit code), `killed` (the CLI started and a timeout or cancel stopped it, so the
call may have reached YBA), or `not_run` (no CLI ran: a check refused the call, the page came
from the cache, a write waits for the user's answer, or the tool runs no CLI, such as
`yba_list_targets`). The flags are the ones the model passed, with the local paths of a write
made absolute. The flags that the server adds, such as `--config`, `-o`, `--force`, `--wait` and
`--help`, are not logged. The values of secret flags are removed, whatever the case of the name
or '_' for '-'. A call that the server refused before it built the CLI command logs no flag
values: it logs the target, the command words and flag names that are plain names, and `<not
logged>` for the rest. The log stays on this machine; it rotates at 10 MiB and keeps 5 files
(mode 0600). Give each server its own `--call-log` if several run at once: two servers that
rotate the same file at the same time can lose one rotated file. A failed log write does not
fail the call; the server prints it to stderr once.

## Safety

- The server runs the CLI with argv only (no shell) and stdin from the null device. The CLI
  gets only the environment variables it needs to run (`PATH`, `HOME`, `TMPDIR`, `TZ`,
  `LANG`, `LC_ALL`, proxy, CA and `GODEBUG`). No `YBA_*` variable and no cloud credential in
  the environment passes; with `--preview`, the server sets `YBA_FF_PREVIEW` itself. It also
  adds `--config <target file> -o json`.
- The model cannot set `--host`, `--apiToken`, `--config`, `--directory`, `--ca-cert`,
  `--insecure`, `--output`, or `--force`.
- The model cannot set a flag that takes a secret, for example `--secret-access-key`,
  `--client-secret`, `--token`, or `--ysql-password`. The error tells the model which variable
  or file to ask the user for. The user sets `YBA_MCP_<NAME>` in the `env` block of the client
  config, for example `YBA_MCP_AWS_SECRET_ACCESS_KEY` or `YBA_MCP_VAULT_TOKEN`. The server
  passes it to the CLI as `<NAME>`, and only on a write: never on a read, a help call, or the
  manifest scan. A plain `AWS_SECRET_ACCESS_KEY` in the environment never passes, because the
  server cannot tell it from one the shell set. A write gets only the variables that its
  create reads in the CLI code (`SecretEnvByCommand` in `internal/manifest/scan.go`); a create
  that reads none, such as `universe create`, gets none. Temporary AWS credentials are not
  supported: the CLI does not send `AWS_SESSION_TOKEN`.
  This server has only read tools, and no read takes a secret flag, so this applies once a
  write tool is added. `Runner.RunWrite` is kept for it.
- `internal/classes/classes.yaml` gives the reviewed class of every CLI command. A command with
  no class is denied. Only the commands in `phase1_scope` run: list and describe of the day-0
  resources (providers, storage configs, certs, KMS configs, universes, backups, backup
  schedules, restores), task list and task describe, and the day-0 creates, which only
  `yba_run_write` runs. Commands that run code on DB nodes, print secrets, or write files to
  the user's disk are denied.
- A flag of a read or write that names a file or directory (`--path`, `--*-file`, `--*-dir`,
  `--credentials` and similar), or whose help shows a file path in its value, fails
  `make test` unless it is in `reviewedFileFlags` in `internal/classes/classes.go`, with a
  reason. A read or write refuses such a flag unless it is reviewed. Many day-0 creates read a
  local file (an SSH key, a GCP credentials file) and send it to YBA.
- YBA returns some secrets unmasked (PLAT-23899): webhook token values, webhook and Slack URLs,
  OTLP headers, a Kubernetes provider kubeconfig made with the CLI, and on YBA before 2.29 the
  OTLP and Splunk tokens. The server masks these fields in each JSON value of the CLI output
  before the model gets it. Output that may hold one of them but is not JSON is an error. CLI
  error text is not masked.
- `yba_run_write` runs only writes in `phase1_scope`, with the same flag checks as reads. The
  server asks the user through MCP elicitation before each write. A write must name its
  target; it never picks the only one. The confirmation shows the target name and host, the
  full command, each path flag with its reason, the reviewed flags that skip a safety check
  (`safetySkipFlags` in `internal/classes/classes.go`), and the names of the `YBA_MCP_`
  secret variables the write gets, never their values. A write gets only the secrets that its
  create reads; for a create that reads none, the confirmation names none. A relative path of
  a local file becomes absolute, against the server's working directory, before the user sees
  it, and the CLI gets that path. On decline or cancel, nothing runs. A client without
  elicitation gets an error and nothing runs. The answer applies only to the exact command the
  user saw, once, for 10 minutes. The server adds `--wait=false`. A create that starts a task
  returns it for `yba_get_task`; storage-config and eit creates finish in the call.
- For `universe create`, the server reads the `--config-template` file before it asks the user,
  and again after the user accepts. It refuses a template that sets
  `kubernetes-universe-overrides-file-path` or `kubernetes-az-overrides-file-path`: pass them as
  flags, so the confirmation shows the files. The template must be a `.yaml`, `.yml` or `.json`
  file.
- The result of a write is never paged. Over `--max-result`, it is cut as text with a note not to
  run the write again. A CLI warning on stderr comes in the note.
- Where a write sends a secret as is to a host in a flag, the confirmation shows that host on
  its own line, for example `VAULT_TOKEN goes to --vault-address https://...`. This covers
  `--vault-address` of `ear` and `eit hashicorp-vault create`, and `--backup-location` of
  `storage-config azure create` (the SAS token). If the user sets `YBA_MCP_VAULT_ADDR`, a
  write with another `--vault-address` fails and nothing runs.
- A write takes its rate-limit slot before the user is asked. Over the limit, the user is not
  asked and the error says when to try again. The limit never refuses a write the user
  confirmed.
- On clients older than protocol 2026-07-28, the confirmation happens inside one
  `tools/call`, so the time the user takes to answer counts toward the client's request
  timeout. Once the user accepts, a client cancel or timeout does not stop the write: the CLI
  runs to its end, up to `--call-timeout`, and the call log has its real status. The client
  then has no result, so check with a list or describe before running the write again. If
  `--call-timeout` stops the CLI, the write may have reached YBA; the error result and the
  call log (`killed`) say so.
- The CLI output is read up to 32 MiB; more is an error that asks for filter flags.

## Large output

A result never goes over `--max-result`, and JSON output stays valid JSON:

- `fields` keeps only the given dot paths in each item, for example
  `["name", "universeDetails.clusters.userIntent.ybSoftwareVersion"]`. A path goes through
  arrays. A note names each path that matched nothing. A path under another requested path
  is not checked, because the shorter path keeps the whole value.
- An array that does not fit, or a read with `limit`, comes back as a page: `items`,
  `returned`, `total`, `truncated`, `next_offset` and `output_id`. The model calls again with
  `offset` and `output_id` for the next page. A call with an `output_id` reuses that output
  for 60 seconds, and the result gives its age; a call with no `output_id` always runs the
  CLI. With no such output, the CLI runs again and the page says so.
- One object that does not fit comes back as an outline: its keys, with the type and size of
  each, so the model can pick `fields`.
- Text that is not JSON is cut at a line end when it has one, with a marker. A note, such as a
  CLI warning, comes before the text.
- A search returns fewer hits when 50 do not fit.
- Help text leaves out the root flags (`--host`, `--apiToken` and others), which the model
  cannot set.
- Data that the CLI returns (for example node IP addresses in `universe list`) goes to the AI
  provider.

## Build

```sh
make test      # builds the CLI from this tree, scans it into the manifest, runs the tests
make package   # yba_mcp-<version>-<os>-<arch>.tar.gz with yba-mcp, yba, and this README
```

In `make test`, a new CLI command fails `TestEveryLeafHasAClass` until it has a class in
`classes.yaml`, and so does a new file flag on a read or write until it is reviewed. A plain
`go test` with no manifest skips this test. The scan fails when a CLI run fails, so that no command
is left out of the manifest.
