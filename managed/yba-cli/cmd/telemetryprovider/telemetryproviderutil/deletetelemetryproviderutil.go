/*
 * Copyright (c) YugabyteDB, Inc.
 */

package telemetryproviderutil

import (
	"fmt"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// DeleteTelemetryProviderUtil executes the delete telemetry provider command
func DeleteTelemetryProviderUtil(
	cmd *cobra.Command,
	commandCall string,
	telemetryProviderType string,
) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

	VersionCheck(authAPI)

	callSite := "Telemetry Provider"
	if !util.IsEmptyString(commandCall) {
		callSite = fmt.Sprintf("%s: %s", callSite, commandCall)
	}

	telemetryProviderName, err := cmd.Flags().GetString("name")
	if err != nil {
		util.FatalErr(err)
	}

	r := ListAndFilterTelemetryProviders(
		authAPI,
		callSite,
		"Delete - List Telemetry Providers",
		telemetryProviderName,
		telemetryProviderType,
	)

	if len(r) < 1 {
		util.Fatal(fmt.Sprintf("No telemetry provider with name %s found", telemetryProviderName))
	}

	telemetryProvider := r[0]
	telemetryProviderUUID := telemetryProvider.GetUuid()

	rDelete, response, err := authAPI.DeleteTelemetryProvider(telemetryProviderUUID).Execute()
	if err != nil {
		util.FatalHTTPError(response, err, callSite, "Delete")
	}

	if rDelete.GetSuccess() {
		msg := fmt.Sprintf("The telemetry provider %s (%s) has been deleted",
			formatter.Colorize(telemetryProviderName, formatter.GreenColor), telemetryProviderUUID)

		logrus.Infoln(msg + "\n")
	} else {
		util.Fatal(fmt.Sprintf(
			"An error occurred while removing telemetry provider %s (%s)",
			telemetryProviderName, telemetryProviderUUID))
	}
}

// DeleteTelemetryProviderValidation validates the delete telemetry provider command
func DeleteTelemetryProviderValidation(cmd *cobra.Command) {
	viper.BindPFlag("force", cmd.Flags().Lookup("force"))
	telemetryProviderNameFlag, err := cmd.Flags().GetString("name")
	if err != nil {
		util.FatalErr(err)
	}
	if util.IsEmptyString(telemetryProviderNameFlag) {
		cmd.Help()
		util.Fatal("No telemetry provider name found to delete")
	}
	err = util.ConfirmCommand(
		fmt.Sprintf(
			"Are you sure you want to delete %s: %s", "telemetry provider",
			telemetryProviderNameFlag),
		viper.GetBool("force"))
	if err != nil {
		util.FatalErr(err)
	}
}

// VersionCheck checks if the YBA version supports the telemetry provider operations
func VersionCheck(authAPI *ybaAuthClient.AuthAPIClient) {
	allowed, version, err := authAPI.TelemetryProviderYBAVersionCheck()
	if err != nil {
		util.FatalErr(err)
	}
	if !allowed {
		util.Fatal(fmt.Sprintf("Telemetry Provider operations below version %s (or on restricted"+
			" versions) is not supported, currently on %s\n", util.YBAAllowTelemetryProviderMinStableVersion,
			version))
	}
}
