## yba task list

List YugabyteDB Anywhere tasks

### Synopsis

List YugabyteDB Anywhere tasks, newest first. From YugabyteDB Anywhere 2026.2.0.0-b0 (stable) and 2.31.0.7521-b0 (preview), the tasks are read in pages, and filters for status, type, target and time are available. Use --direction asc to list the oldest first.

```
yba task list [flags]
```

### Examples

```
yba task list

yba task list --universe-name <universe-name>

yba task list --uuid <task-uuid>

yba task list --status running

yba task list --universe-name <universe-name> --created-after 2026-11-01

yba task list --status failure,aborted --completed-after 2026-11-22T00:00:00Z --limit 20

yba task list --offset 200 --limit 100
```

### Options

```
  -u, --uuid string               [Optional] UUID of the task. Gets this one task. Only --universe-name can be used with it.
      --universe-name string      [Optional] The name of the universe whose tasks are to be listed.
      --status string             This is a preview flag (may change in future). [Optional] Comma separated list of task statuses. Allowed values: created, initializing, running, success, failure, unknown, abort, aborted, paused. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --type string               This is a preview flag (may change in future). [Optional] Comma separated list of task types, for example Create,SoftwareUpgrade. Case-sensitive. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --target string             This is a preview flag (may change in future). [Optional] Comma separated list of target types, for example Universe,Provider. Case-sensitive. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --target-uuid string        This is a preview flag (may change in future). [Optional] Comma separated list of target UUIDs. Not allowed with --universe-name. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --created-after string      This is a preview flag (may change in future). [Optional] List tasks created at or after this time. Format: RFC3339 (2026-11-23T10:00:00Z) or YYYY-MM-DD (UTC). Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --created-before string     This is a preview flag (may change in future). [Optional] List tasks created at or before this time. Format: RFC3339 or YYYY-MM-DD (UTC, includes that day). Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --completed-after string    This is a preview flag (may change in future). [Optional] List tasks completed at or after this time. Excludes tasks that are not complete. Format: RFC3339 or YYYY-MM-DD (UTC). Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --completed-before string   This is a preview flag (may change in future). [Optional] List tasks completed at or before this time. Excludes tasks that are not complete. Format: RFC3339 or YYYY-MM-DD (UTC, includes that day). Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --page-size int32           This is a preview flag (may change in future). [Optional] Number of tasks in one request to YugabyteDB Anywhere, from 1 to 500. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview). (default 100)
      --offset int32              This is a preview flag (may change in future). [Optional] Number of tasks to skip from the start of the list. For example, --offset 200 --limit 100 lists tasks 201 to 300. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview).
      --limit int                 This is a preview flag (may change in future). [Optional] Maximum number of tasks to list. The default is the default cap of the older list API. 0 lists all tasks. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview). (default 2000)
      --direction string          This is a preview flag (may change in future). [Optional] Sort direction by creation time. Allowed values: asc, desc. Needs YugabyteDB Anywhere 2026.2.0.0-b0 (stable) or 2.31.0.7521-b0 (preview). (default "desc")
  -h, --help                      help for list
```

### Options inherited from parent commands

```
  -a, --apiToken string    YugabyteDB Anywhere api token.
      --ca-cert string     CA certificate file path for secure connection to YugabyteDB Anywhere. Required when the endpoint is https and --insecure is not set.
      --config string      Full path to a specific configuration file for YBA CLI. If provided, this takes precedence over the directory specified via --directory, and the generated files are added to the same path. If not provided, the CLI will look for '.yba-cli.yaml' in the directory specified by --directory. Defaults to '$HOME/.yba-cli/.yba-cli.yaml'.
      --debug              Use debug mode, same as --logLevel debug.
      --directory string   Directory containing YBA CLI configuration and generated files. If specified, the CLI will look for a configuration file named '.yba-cli.yaml' in this directory. Defaults to '$HOME/.yba-cli/'.
      --disable-color      Disable colors in output. (default false)
  -H, --host string        YugabyteDB Anywhere Host (default "http://localhost:9000")
      --insecure           Allow insecure connections to YugabyteDB Anywhere. Value ignored for http endpoints. Defaults to false for https.
  -l, --logLevel string    Select the desired log level format. Allowed values: debug, info, warn, error, fatal. (default "info")
  -o, --output string      Select the desired output format. Allowed values: table, json, pretty. (default "table")
      --timeout duration   Wait command timeout, example: 5m, 1h. (default 168h0m0s)
      --wait               Wait until the task is completed, otherwise it will exit immediately. (default true)
```

### SEE ALSO

* [yba task](yba_task.md)	 - Manage YugabyteDB Anywhere tasks

