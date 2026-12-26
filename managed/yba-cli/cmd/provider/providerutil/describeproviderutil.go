/*
 * Copyright (c) YugabyteDB, Inc.
 */

package providerutil

import (
	"fmt"
	"os"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/provider"
)

// DescribeProviderUtil executes the describe provider command
func DescribeProviderUtil(cmd *cobra.Command, commandCall, providerCode string) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

	providerListRequest := authAPI.GetListOfProviders()
	providerNameFlag, err := cmd.Flags().GetString("name")
	if err != nil {
		util.FatalErr(err)
	}
	var providerName string
	if len(providerNameFlag) > 0 {
		providerName = providerNameFlag
	} else {
		util.Fatal("No provider name found to describe")
	}
	providerListRequest = providerListRequest.Name(providerName)

	if !util.IsEmptyString(providerCode) {
		providerListRequest = providerListRequest.ProviderCode(providerCode)
	}

	r, response, err := providerListRequest.Execute()
	if err != nil {
		callSite := "Provider"
		if !util.IsEmptyString(commandCall) {
			callSite = fmt.Sprintf("%s: %s", callSite, commandCall)
		}
		util.FatalHTTPError(response, err, callSite, "Describe")
	}

	if len(r) > 0 && util.IsOutputType(formatter.TableFormatKey) {
		fullProviderContext := *provider.NewFullProviderContext()
		fullProviderContext.Output = os.Stdout
		fullProviderContext.Format = provider.NewFullProviderFormat(viper.GetString("output"))
		fullProviderContext.SetFullProvider(r[0])
		fullProviderContext.Write()
		return
	}

	if len(r) < 1 {
		util.Fatal(fmt.Sprintf("No providers with name: %s found", providerName))
	}

	providerCtx := formatter.Context{
		Command: "describe",
		Output:  os.Stdout,
		Format:  provider.NewProviderFormat(viper.GetString("output")),
	}
	provider.Write(providerCtx, r)
}

// DescribeProviderValidation validates the describe provider command
func DescribeProviderValidation(cmd *cobra.Command) {
	providerNameFlag, err := cmd.Flags().GetString("name")
	if err != nil {
		util.FatalErr(err)
	}
	if util.IsEmptyString(providerNameFlag) {
		cmd.Help()
		util.Fatal("No provider name found to describe")
	}
}
