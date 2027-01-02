## yba ear hashicorp-vault list

List Hashicorp Vault YugabyteDB Anywhere Encryption In Transit (EAR) configurations

### Synopsis

List Hashicorp Vault YugabyteDB Anywhere Encryption In Transit (EAR) configurations

```
yba ear hashicorp-vault list [flags]
```

### Examples

```
yba ear hashicorp-vault list
```

### Options

```
      --offset int32      This is a preview flag (may change in future). [Optional] Number of configurations to skip from the start of the list. For example, --offset 200 --limit 100 lists configurations 201 to 300. Needs YugabyteDB Anywhere 2026.2.0.0 or later.
      --limit int         This is a preview flag (may change in future). [Optional] Maximum number of configurations to list. The default, 0, lists all configurations. Needs YugabyteDB Anywhere 2026.2.0.0 or later.
      --page-size int32   This is a preview flag (may change in future). [Optional] Number of configurations in one request to YugabyteDB Anywhere, from 1 to 500. Needs YugabyteDB Anywhere 2026.2.0.0 or later. (default 100)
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
  -n, --name string        [Optional] The name of the configuration for the action. Required for create, delete, describe, update and refresh.
  -o, --output string      Select the desired output format. Allowed values: table, json, pretty. (default "table")
      --timeout duration   Wait command timeout, example: 5m, 1h. (default 168h0m0s)
      --wait               Wait until the task is completed, otherwise it will exit immediately. (default true)
```

### SEE ALSO

* [yba ear hashicorp-vault](yba_ear_hashicorp-vault.md)	 - Manage a YugabyteDB Anywhere Hashicorp Vault encryption at rest (EAR) configuration

