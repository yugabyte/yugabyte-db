## yba alert maintenance-window list

List YugabyteDB Anywhere maintenance windows

### Synopsis

List YugabyteDB Anywhere maintenance windows

```
yba alert maintenance-window list [flags]
```

### Examples

```
yba alert maintenance-window list
```

### Options

```
  -n, --name string       [Optional] Name of the maintenance window.
      --states string     [Optional] Comma separaed list of state of the maintenance window. Allowed values: active, pending, finished.
      --uuids string      [Optional] Comma separated list of UUIDs of the maintenance window.
      --offset int32      This is a preview flag (may change in future). [Optional] Number of maintenance windows to skip from the start of the list. For example, --offset 200 --limit 100 lists maintenance windows 201 to 300.
      --limit int         This is a preview flag (may change in future). [Optional] Maximum number of maintenance windows to list. The default, 0, lists all maintenance windows.
      --page-size int32   This is a preview flag (may change in future). [Optional] Number of maintenance windows in one request to YugabyteDB Anywhere, from 1 to 500. (default 100)
  -h, --help              help for list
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

* [yba alert maintenance-window](yba_alert_maintenance-window.md)	 - Manage YugabyteDB Anywhere maintenance window

