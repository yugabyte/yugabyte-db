/*
 * Copyright (c) YugabyteDB, Inc.
 */

package telemetryproviderutil

import (
	"fmt"
	"os"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/telemetryprovider"
)

// DescribeTelemetryProviderUtil executes the describe telemetry provider command
func DescribeTelemetryProviderUtil(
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
		authAPI, callSite, "Describe", telemetryProviderName, telemetryProviderType)

	if len(r) < 1 {
		util.Fatal(fmt.Sprintf("No telemetry provider with name %s found", telemetryProviderName))
	}

	if len(r) > 0 && util.IsOutputType(formatter.TableFormatKey) {
		fullTelemetryProviderContext := *telemetryprovider.NewFullTelemetryProviderContext()
		fullTelemetryProviderContext.Output = os.Stdout
		fullTelemetryProviderContext.Format = telemetryprovider.NewFullTelemetryProviderFormat(
			viper.GetString("output"),
		)
		fullTelemetryProviderContext.SetFullTelemetryProvider(r[0])
		fullTelemetryProviderContext.Write()
		return
	}

	telemetryProviderCtx := formatter.Context{
		Command: "describe",
		Output:  os.Stdout,
		Format:  telemetryprovider.NewTelemetryProviderFormat(viper.GetString("output")),
	}
	telemetryprovider.Write(telemetryProviderCtx, r)
}

// DescribeTelemetryProviderValidation validates the describe telemetry provider command
func DescribeTelemetryProviderValidation(cmd *cobra.Command) {
	telemetryProviderNameFlag, err := cmd.Flags().GetString("name")
	if err != nil {
		util.FatalErr(err)
	}
	if util.IsEmptyString(telemetryProviderNameFlag) {
		cmd.Help()
		util.Fatal("No telemetry provider name found to describe")
	}
}
