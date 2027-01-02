/*
* Copyright (c) YugabyteDB, Inc.
 */

package configuration

import (
	"fmt"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// deleteConfigurationAlertCmd represents the delete alert command
var deleteConfigurationAlertCmd = &cobra.Command{
	Use:     "delete",
	Aliases: []string{"remove", "rm"},
	Short:   "Delete YugabyteDB Anywhere alert policy",
	Long:    "Delete an alert policy in YugabyteDB Anywhere",
	Example: `yba alert policy delete --name <alert-configuration-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		name, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(name) == 0 {
			util.Fatal("No name specified to delete alert policy")
		}
		err = util.ConfirmCommand(
			fmt.Sprintf("Are you sure you want to delete %s: %s", "alert policy", name),
			viper.GetBool("force"))
		if err != nil {
			util.FatalErr(err)
		}
	},
	Run: func(cmd *cobra.Command, args []string) {

		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		alertName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}

		alert := findAlertConfigurationByName(authAPI, alertName, "Delete")
		alertUUID := alert.GetUuid()

		alertRequest := authAPI.DeleteAlertConfiguration(alertUUID)

		rDelete, response, err := alertRequest.Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Alert Policy", "Delete")
		}

		if rDelete.GetSuccess() {
			logrus.Info(fmt.Sprintf("The alert policy %s (%s) has been deleted\n",
				formatter.Colorize(alertName, formatter.GreenColor), alertUUID))

		} else {
			util.Fatal(fmt.Sprintf(
				"An error occurred while deleting alert policy %s (%s)",
				formatter.Colorize(alertName, formatter.GreenColor), alertUUID))
		}
	},
}

func init() {
	deleteConfigurationAlertCmd.Flags().SortFlags = false
	deleteConfigurationAlertCmd.Flags().StringP("name", "n", "",
		"[Required] Name of alert policy to delete. "+
			"Use single quotes ('') to provide values with special characters.")
	deleteConfigurationAlertCmd.MarkFlagRequired("name")
	deleteConfigurationAlertCmd.Flags().BoolP("force", "f", false,
		"[Optional] Bypass the prompt for non-interactive usage.")
}
