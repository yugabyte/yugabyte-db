## yba backup restore list

List YugabyteDB Anywhere restores

### Synopsis

List restores in YugabyteDB Anywhere

```
yba backup restore list [flags]
```

### Examples

```
yba backup restore list --universe-uuids <universe-uuid-1>,<universe-uuid-2> \
	--universe-names <universe-name-1>,<universe-name-2>
```

### Options

```
      --universe-uuids string   [Optional] Comma separated list of universe uuids
      --universe-names string   [Optional] Comma separated list of universe names
  -f, --force                   [Optional] Bypass the prompt for non-interactive usage. With paging, all pages are listed without a prompt, and this flag is ignored.
      --offset int32            This is a preview flag (may change in future). [Optional] Number of restores to skip from the start of the list. For example, --offset 200 --limit 100 lists restores 201 to 300.
      --limit int               This is a preview flag (may change in future). [Optional] Maximum number of restores to list. The default, 0, lists all restores.
      --page-size int32         This is a preview flag (may change in future). [Optional] Number of restores in one request to YugabyteDB Anywhere, from 1 to 500. (default 100)
  -h, --help                    help for list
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

* [yba backup restore](yba_backup_restore.md)	 - Manage YugabyteDB Anywhere universe backup restores

