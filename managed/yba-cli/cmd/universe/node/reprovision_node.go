/*
 * Copyright (c) YugabyteDB, Inc.
 */

package node

import (
	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// reprovisionNodeCmd represents the universe command
var reprovisionNodeCmd = &cobra.Command{
	Use:   "reprovision",
	Short: "Reprovision a node in YugabyteDB Anywhere universe",
	Long: "Reprovision a node in YugabyteDB Anywhere universe.\n" +
		"Re-provision node with already stopped processes.",
	Example: `yba universe node reprovision --name <universe-name> --node-name <node-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(universeName) {
			cmd.Help()
			util.Fatal("No universe name found to reprovision node")
		}
		nodeName, err := cmd.Flags().GetString("node-name")
		if err != nil {
			util.FatalErr(err)
		}

		if util.IsEmptyString(nodeName) {
			cmd.Help()
			util.Fatal("No node name found to reprovision")
		}

	},
	Run: func(cmd *cobra.Command, args []string) {
		nodeOperationsUtil(cmd, "Reprovision", util.ReprovisionNode)

	},
}

func init() {
	reprovisionNodeCmd.Flags().SortFlags = false
}
