## yba universe support-bundlev2 list

List support bundles created via the v2 API

### Synopsis

List support bundles for a universe or YBA-only bundles on the platform host.

```
yba universe support-bundlev2 list [flags]
```

### Examples

```
yba universe support-bundlev2 list --name <universe-name>

yba universe support-bundlev2 list
```

### Options

```
      --offset int32      This is a preview flag (may change in future). [Optional] Number of support bundles to skip from the start of the list. For example, --offset 200 --limit 100 lists support bundles 201 to 300.
      --limit int         This is a preview flag (may change in future). [Optional] Maximum number of support bundles to list. The default, 0, lists all support bundles.
      --page-size int32   This is a preview flag (may change in future). [Optional] Number of support bundles in one request to YugabyteDB Anywhere, from 1 to 500. (default 100)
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
  -f, --force              [Optional] Bypass the prompt for non-interactive usage.
  -H, --host string        YugabyteDB Anywhere Host (default "http://localhost:9000")
      --insecure           Allow insecure connections to YugabyteDB Anywhere. Value ignored for http endpoints. Defaults to false for https.
  -l, --logLevel string    Select the desired log level format. Allowed values: debug, info, warn, error, fatal. (default "info")
  -n, --name string        [Optional] The name of the universe. Omit when operating on YBA-only support bundles (e.g. ApplicationLogs) on the YBA platform host.
  -o, --output string      Select the desired output format. Allowed values: table, json, pretty. (default "table")
  -s, --skip-validations   [Optional] Skip the universe lookup performed before the command runs. The universe is still resolved when the command needs it, so this only forgoes failing early.
      --timeout duration   Wait command timeout, example: 5m, 1h. (default 168h0m0s)
      --wait               Wait until the task is completed, otherwise it will exit immediately. (default true)
```

### SEE ALSO

* [yba universe support-bundlev2](yba_universe_support-bundlev2.md)	 - Support bundle v2 operations

