/*
 * Copyright (c) YugabyteDB, Inc.
 */

package node

import (
	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// rebootNodeCmd represents the universe command
var rebootNodeCmd = &cobra.Command{
	Use:     "reboot",
	Short:   "Reboot a node in YugabyteDB Anywhere universe",
	Long:    "Reboot a node in YugabyteDB Anywhere universe.",
	Example: `yba universe node reboot --name <universe-name> --node-name <node-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(universeName) {
			cmd.Help()
			util.Fatal("No universe name found to reboot node")
		}
		nodeName, err := cmd.Flags().GetString("node-name")
		if err != nil {
			util.FatalErr(err)
		}

		if util.IsEmptyString(nodeName) {
			cmd.Help()
			util.Fatal("No node name found to reboot")
		}

	},
	Run: func(cmd *cobra.Command, args []string) {
		nodeOperationsUtil(cmd, "Reboot", util.RebootNode)

	},
}

func init() {
	rebootNodeCmd.Flags().SortFlags = false
}
