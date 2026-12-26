/*
 * Copyright (c) YugabyteDB, Inc.
 */

package provider

import (
	"strings"

	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/provider/providerutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

var describeProviderCmd = &cobra.Command{
	Use:     "describe",
	Aliases: []string{"get"},
	GroupID: "action",
	Short:   "Describe a YugabyteDB Anywhere provider",
	Long:    "Describe a provider in YugabyteDB Anywhere",
	Example: `yba provider describe --name <provider-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		providerutil.DescribeProviderValidation(cmd)
	},
	Run: func(cmd *cobra.Command, args []string) {
		providerCode, err := cmd.Flags().GetString("code")
		if err != nil {
			util.FatalErr(err)
		}
		providerutil.DescribeProviderUtil(cmd, "", strings.ToLower(providerCode))

	},
}

func init() {
	describeProviderCmd.Flags().SortFlags = false
	describeProviderCmd.Flags().StringP("name", "n", "",
		"[Required] The name of the provider to get details.")
	describeProviderCmd.MarkFlagRequired("name")
	describeProviderCmd.Flags().StringP("code", "c", "",
		"[Optional] Code of the provider. "+
			"Allowed values: "+util.ProviderCodesString()+".")
}
