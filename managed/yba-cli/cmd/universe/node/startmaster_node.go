/*
 * Copyright (c) YugabyteDB, Inc.
 */

package node

import (
	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// startMasterNodeCmd represents the universe command
var startMasterNodeCmd = &cobra.Command{
	Use:     "start-master",
	Short:   "Start master of a node in YugabyteDB Anywhere universe",
	Long:    "Start master of a node in YugabyteDB Anywhere universe.",
	Example: `yba universe node start-master --name <universe-name> --node-name <node-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(universeName) {
			cmd.Help()
			util.Fatal("No universe name found to start master node")
		}
		nodeName, err := cmd.Flags().GetString("node-name")
		if err != nil {
			util.FatalErr(err)
		}

		if util.IsEmptyString(nodeName) {
			cmd.Help()
			util.Fatal("No node name found to start master")
		}

	},
	Run: func(cmd *cobra.Command, args []string) {
		nodeOperationsUtil(cmd, "StartMaster", util.StartMasterNode)

	},
}

func init() {
	startMasterNodeCmd.Flags().SortFlags = false
}
