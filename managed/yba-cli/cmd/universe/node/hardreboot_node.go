/*
 * Copyright (c) YugabyteDB, Inc.
 */

package node

import (
	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// hardRebootNodeCmd represents the universe command
var hardRebootNodeCmd = &cobra.Command{
	Use:     "hard-reboot",
	Short:   "Hard reboot a node in YugabyteDB Anywhere universe",
	Long:    "Hard reboot a node in YugabyteDB Anywhere universe.",
	Example: `yba universe node hard-reboot --name <universe-name> --node-name <node-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(universeName) {
			cmd.Help()
			util.Fatal("No universe name found to hard reboot node")
		}
		nodeName, err := cmd.Flags().GetString("node-name")
		if err != nil {
			util.FatalErr(err)
		}

		if util.IsEmptyString(nodeName) {
			cmd.Help()
			util.Fatal("No node name found to hard reboot")
		}

	},
	Run: func(cmd *cobra.Command, args []string) {
		nodeOperationsUtil(cmd, "HardReboot", util.HardRebootNode)

	},
}

func init() {
	hardRebootNodeCmd.Flags().SortFlags = false
}
