/*
 * Copyright (c) YugabyteDB, Inc.
 */

package storageconfigurationutil

import (
	"fmt"
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/storageconfiguration"
)

// ListStorageConfigurationUtil executes the list storage configuration command
func ListStorageConfigurationUtil(cmd *cobra.Command, commandCall, storageCode string) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

	storageConfigs := listStorageConfigs(cmd, authAPI, commandCall, storageCode)

	storageCtx := formatter.Context{
		Command: "list",
		Output:  os.Stdout,
		Format:  storageconfiguration.NewStorageConfigFormat(viper.GetString("output")),
	}
	if len(storageConfigs) < 1 {
		util.LogEmptyList("No storage configurations found\n")
		return
	}
	storageconfiguration.Write(storageCtx, storageConfigs)

}

// listStorageConfigs reads the storage configurations in one v1 call. With PREVIEW on, the
// paging flags apply on the client: a server page would need one more call per item.
func listStorageConfigs(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	commandCall, storageCode string,
) []ybaclient.CustomerConfigUI {
	storageListRequest := authAPI.GetListOfCustomerConfig()

	r, response, err := storageListRequest.Execute()
	if err != nil {
		callSite := "Storage Configuration"
		if !util.IsEmptyString(commandCall) {
			callSite = fmt.Sprintf("%s: %s", callSite, commandCall)
		}
		util.FatalHTTPError(response, err, callSite, "List")
	}

	storageConfigs := make([]ybaclient.CustomerConfigUI, 0)
	for _, s := range r {
		if strings.Compare(s.GetType(), util.StorageCustomerConfigType) == 0 {
			storageConfigs = append(storageConfigs, s)
		}
	}

	// filter by name and/or by storage-configurations code
	storageName, err := cmd.Flags().GetString("name")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if storageName != "" {
		storageConfigsName := make([]ybaclient.CustomerConfigUI, 0)
		for _, s := range storageConfigs {
			if strings.Compare(s.GetConfigName(), storageName) == 0 {
				storageConfigsName = append(storageConfigsName, s)
			}
		}
		storageConfigs = storageConfigsName
	}
	if util.IsFeatureFlagEnabled(util.PREVIEW) {
		// YBA returns them in no fixed order. The code groups below keep this order.
		util.SortByName(storageConfigs, (*ybaclient.CustomerConfigUI).GetConfigName,
			(*ybaclient.CustomerConfigUI).GetConfigUUID)
	}
	var codes []string
	if !util.IsEmptyString(storageCode) {
		codes = []string{strings.ToUpper(storageCode)}
	} else if util.IsEmptyString(commandCall) {
		codes = []string{
			util.S3StorageConfigType,
			util.GCSStorageConfigType,
			util.AzureStorageConfigType,
			util.NFSStorageConfigType,
		}
		if util.IsFeatureFlagEnabled(util.PREVIEW) {
			codes = append(codes, util.OCIStorageConfigType)
		}
	}
	storageConfigsCode := make([]ybaclient.CustomerConfigUI, 0)
	for _, c := range codes {
		for _, s := range storageConfigs {
			if strings.Compare(s.GetName(), c) == 0 {
				storageConfigsCode = append(storageConfigsCode, s)
			}
		}
	}
	storageConfigs = storageConfigsCode
	if util.IsFeatureFlagEnabled(util.PREVIEW) {
		storageConfigs = util.ListSlice(cmd, "storage configurations", storageConfigs)
	}
	return storageConfigs
}

// AddListPagingFlags adds --offset and --limit to a storage configuration list command when
// PREVIEW is on
func AddListPagingFlags(cmd *cobra.Command) {
	util.AddPreviewPagingFlags(cmd, "storage configurations", "", false)
}
