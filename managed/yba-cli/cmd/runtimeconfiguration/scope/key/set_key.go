/*
 * Copyright (c) YugabyteDB, Inc.
 */

package key

import (
	"github.com/spf13/cobra"

	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

var setKeyCmd = &cobra.Command{
	Use:     "set",
	Aliases: []string{"put"},
	Short:   "Set a YugabyteDB Anywhere runtime configuration scope key value",
	Long: "Set a runtime configuration scope key value in YugabyteDB Anywhere " +
		"Run \"yba runtime-config key-info list\" to get the list of keys in a scope type.",
	Example: `yba runtime-config scope key set --uuid <scope> --name <key-name> --value <value>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		scopeNameFlag, err := cmd.Flags().GetString("uuid")
		if err != nil {
			util.FatalErr(err)
		}
		if len(scopeNameFlag) == 0 {
			cmd.Help()
			util.Fatal("No scope uuid found to set")
		}

		keyNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(keyNameFlag) == 0 {
			cmd.Help()
			util.Fatal("No key name found to set")

		}

		valueFlag, err := cmd.Flags().GetString("value")
		if err != nil {
			util.FatalErr(err)
		}
		if len(valueFlag) == 0 {
			cmd.Help()
			util.Fatal("No value found to set")

		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		scopeName := util.MustGetFlagString(cmd, "uuid")
		keyName := util.MustGetFlagString(cmd, "name")
		value := util.MustGetFlagString(cmd, "value")
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
		SetKey(authAPI, scopeName, keyName, value, true /*logSucess*/)
	},
}

func init() {
	setKeyCmd.Flags().SortFlags = false
	setKeyCmd.Flags().StringP("uuid", "u", "",
		"[Required] The scope UUID of the key to be set.")
	setKeyCmd.MarkFlagRequired("uuid")

	setKeyCmd.Flags().StringP("name", "n", "",
		"[Required] The key name to be set.")
	setKeyCmd.MarkFlagRequired("name")

	setKeyCmd.Flags().StringP("value", "v", "",
		"[Required] The value to be set.")
	setKeyCmd.MarkFlagRequired("value")
}
