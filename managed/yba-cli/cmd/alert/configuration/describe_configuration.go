/*
* Copyright (c) YugabyteDB, Inc.
 */

package configuration

import (
	"os"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/alert/configuration"
)

// describeConfigurationAlertCmd represents the describe alert command
var describeConfigurationAlertCmd = &cobra.Command{
	Use:     "describe",
	Aliases: []string{"get"},
	Short:   "Describe YugabyteDB Anywhere alert policy",
	Long:    "Describe an alert policy in YugabyteDB Anywhere",
	Example: `yba alert policy describe --name <alert-configuration-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		name, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(name) == 0 {
			util.Fatal("No name specified to describe alert policy")
		}
	},
	Run: func(cmd *cobra.Command, args []string) {

		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		populateAlertDestinationAndTemplates(authAPI, "Describe")

		alertName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}

		alerts := findAlertConfigurationsByName(authAPI, alertName, "Describe")

		if len(alerts) < 1 {
			util.FatalErr(noAlertPolicyError(alertName))
		}

		if util.IsOutputType(formatter.TableFormatKey) {
			fullAlertContext := *configuration.NewFullAlertConfigurationContext()
			fullAlertContext.Output = os.Stdout
			fullAlertContext.Format = configuration.NewFullAlertConfigurationFormat(
				viper.GetString("output"),
			)
			for _, a := range alerts {
				fullAlertContext.SetFullAlertConfiguration(a)
				fullAlertContext.Write()
			}
			return
		}

		alertCtx := formatter.Context{
			Command: "describe",
			Output:  os.Stdout,
			Format: configuration.NewAlertConfigurationFormat(
				viper.GetString("output"),
			),
		}
		configuration.Write(alertCtx, alerts)

	},
}

func init() {
	describeConfigurationAlertCmd.Flags().SortFlags = false
	describeConfigurationAlertCmd.Flags().StringP("name", "n", "",
		"[Required] Name of alert policy to describe. "+
			"Use single quotes ('') to provide values with special characters.")
	describeConfigurationAlertCmd.MarkFlagRequired("name")
}
