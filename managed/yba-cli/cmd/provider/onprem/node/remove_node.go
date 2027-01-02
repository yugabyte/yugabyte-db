/*
 * Copyright (c) YugabyteDB, Inc.
 */

package node

import (
	"fmt"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// removeNodesCmd represents the provider command
var removeNodesCmd = &cobra.Command{
	Use:     "remove",
	Aliases: []string{"delete", "rm"},
	Short:   "Delete node of a YugabyteDB Anywhere on-premises provider",
	Long:    "Delete nodes of a YugabyteDB Anywhere on-premises provider",
	Example: `yba provider onprem node remove \
	--name <provider-name> --ip <node-ip>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		providerNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(providerNameFlag) == 0 {
			cmd.Help()
			util.Fatal("No provider name found to remove node")
		}
		ip, err := cmd.Flags().GetString("ip")
		if err != nil {
			util.FatalErr(err)
		}
		if len(ip) == 0 {
			cmd.Help()
			util.Fatal("No node name found to remove")
		}
		err = util.ConfirmCommand(
			fmt.Sprintf("Are you sure you want to remove %s: %s", "node", ip),
			viper.GetBool("force"))
		if err != nil {
			util.FatalErr(err)
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		providerName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		providerListRequest := authAPI.GetListOfProviders()
		providerListRequest = providerListRequest.Name(providerName).
			ProviderCode(util.OnpremProviderType)
		r, response, err := providerListRequest.Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Node Instance", "Remove - Fetch Provider")
		}
		if len(r) < 1 {
			util.Fatal(fmt.Sprintf("No on premises providers with name: %s found", providerName))
		}

		providerUUID := r[0].GetUuid()

		ip, err := cmd.Flags().GetString("ip")
		if err != nil {
			util.FatalErr(err)
		}

		rDelete, response, err := authAPI.DeleteInstance(providerUUID, ip).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Node Instance", "Remove")
		}

		if rDelete.GetSuccess() {
			logrus.Infof("The node %s has been removed from provider %s (%s)\n",
				formatter.Colorize(ip, formatter.GreenColor), providerName, providerUUID)

		} else {
			util.Fatal(fmt.Sprintf(
				"An error occurred while removing node %s from provider %s (%s)",
				ip, providerName, providerUUID))
		}
	},
}

func init() {
	removeNodesCmd.Flags().SortFlags = false

	removeNodesCmd.Flags().String("ip", "",
		"[Required] IP address of the node instance.")
	removeNodesCmd.Flags().BoolP("force", "f", false,
		"[Optional] Bypass the prompt for non-interactive usage.")

	removeNodesCmd.MarkFlagRequired("ip")
}
