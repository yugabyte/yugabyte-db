## yba task list page

List YugabyteDB Anywhere tasks one page at a time, with filters

### Synopsis

List YugabyteDB Anywhere tasks one page at a time, newest first, with filters for status, type, target and time. Uses the v2 paged task API, available from YugabyteDB Anywhere 2026.2.0.0-b0 (stable) and 2.31.0.7521-b0 (preview).

```
yba task list page [flags]
```

### Examples

```
yba task list page --status running

yba task list page --universe-name <universe-name> --created-after 2026-11-01 --force

yba task list page --status failure,aborted --completed-after 2026-11-22T00:00:00Z

yba task list page --uuid <task-uuid>
```

### Options

```
  -u, --uuid string               [Optional] UUID of the task. Gets this one task; other filters are not allowed.
      --status string             [Optional] Comma separated list of task statuses. Allowed values: created, initializing, running, success, failure, unknown, abort, aborted.
      --type string               [Optional] Comma separated list of task types, for example Create,SoftwareUpgrade. Case-sensitive.
      --target string             [Optional] Comma separated list of target types, for example Universe,Provider. Case-sensitive.
      --universe-name string      [Optional] Name of the universe whose tasks are to be listed. Not allowed with --target-uuid.
      --target-uuid string        [Optional] Comma separated list of target UUIDs.
      --created-after string      [Optional] List tasks created at or after this time. Format: RFC3339 (2026-11-23T10:00:00Z) or YYYY-MM-DD (UTC).
      --created-before string     [Optional] List tasks created at or before this time. Format: RFC3339 or YYYY-MM-DD (UTC, includes that day).
      --completed-after string    [Optional] List tasks completed at or after this time. Excludes tasks that are not complete. Format: RFC3339 or YYYY-MM-DD (UTC).
      --completed-before string   [Optional] List tasks completed at or before this time. Excludes tasks that are not complete. Format: RFC3339 or YYYY-MM-DD (UTC, includes that day).
      --page-size int32           [Optional] Number of tasks in one page, from 1 to 500. (default 10)
      --direction string          [Optional] Sort direction by creation time. Allowed values: asc, desc. (default "desc")
  -f, --force                     [Optional] List all pages without a prompt, for non-interactive usage.
  -h, --help                      help for page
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

* [yba task list](yba_task_list.md)	 - List YugabyteDB Anywhere tasks

