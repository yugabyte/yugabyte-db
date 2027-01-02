/*
 * Copyright (c) YugabyteDB, Inc.
 */

package download

import (
	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/eit/eitutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

var downloadRootEITCmd = &cobra.Command{
	Use: "root",
	Short: "Download YugabyteDB Anywhere Encryption In Transit (EIT)" +
		" configuration's root certifciate",
	Long: "Download YugabyteDB Anywhere Encryption In Transit (EIT) " +
		"configuration's root certificate",
	Example: `yba eit download root --name <config-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		eitutil.DownloadEITValidation(cmd, "root")
	},
	Run: func(cmd *cobra.Command, args []string) {
		certType, err := cmd.Flags().GetString("cert-type")
		if err != nil {
			util.FatalErr(err)
		}
		eitutil.DownloadRootEITUtil(cmd, "", certType)

	},
}

func init() {
	downloadRootEITCmd.Flags().SortFlags = false
}
