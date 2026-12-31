# yba-mcp

A local MCP server (stdio) that will let AI clients run `yba` CLI commands on YugabyteDB
Anywhere. It ships with the `yba` CLI of the same version. Phase 1 is read-only.

This module holds the parts that do not talk to the model yet: the command manifest scanned
from the CLI, the reviewed class of each command, the target registry, and the CLI runner.

## Targets

Log in to each YBA with the bundled CLI once. This writes a CLI config file with the host and
an API token. Then register the config file as a target. The model will see the target name,
host and config file path, never the token:

```sh
mkdir -p ~/.yba-cli/prod
./yba auth --directory ~/.yba-cli/prod
./yba-mcp targets add prod ~/.yba-cli/prod/.yba-cli.yaml
chmod 600 ~/.yba-cli/prod/.yba-cli.yaml
```

## Safety

- The runner runs the CLI with argv only (no shell) and stdin from the null device. The CLI
  gets only an allowlist of variables (HOME, USER, PATH, TMPDIR, TZ, locale, proxy, CA and
  GODEBUG), so cloud credentials and `YBA_*` variables in the environment never reach it. With
  `--preview`, the server sets `YBA_FF_PREVIEW` itself.
- `internal/classes/classes.yaml` gives the reviewed class of every CLI command: read, write
  or denied. A command with no class is denied. Commands that run code on DB nodes, print
  secrets, or write files to the user's disk are denied.
- A flag of a read or write that names a file or directory (`--path`, `--*-file`, `--*-dir`,
  `--credentials` and similar), or whose help shows a file path in its value, fails
  `make test` unless it is in `reviewedFileFlags` in `internal/classes/classes.go`, with a
  reason. Many day-0 creates read a local file (an SSH key, a GCP credentials file) and send
  it to YBA. When `yba_run_write` is added, its confirmation must show these values. The
  root flags (`--config`, `--directory`, `--ca-cert`, ...) are in `ReservedFlags`: only the
  server sets them.

## Build

```sh
make test      # builds the CLI from this tree, scans it into the manifest, runs the tests
make package   # yba_mcp-<version>-<os>-<arch>.tar.gz with yba-mcp, yba, and this README
```

In `make test`, a new CLI command fails `TestEveryLeafHasAClass` until it has a class in
`classes.yaml`, and so does a new file flag on a read or write until it is reviewed. A plain
`go test` with no manifest skips this test. The scan fails when a CLI run fails, so that no command
is left out of the manifest.
