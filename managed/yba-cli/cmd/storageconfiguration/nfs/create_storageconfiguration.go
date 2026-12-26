/*
 * Copyright (c) YugabyteDB, Inc.
 */

package nfs

import (
	"github.com/spf13/cobra"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/storageconfiguration/storageconfigurationutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// createNFSStorageConfigurationCmd represents the storage config command
var createNFSStorageConfigurationCmd = &cobra.Command{
	Use:     "create",
	Aliases: []string{"add"},
	Short:   "Create an NFS YugabyteDB Anywhere storage configuration",
	Long:    "Create an NFS storage configuration in YugabyteDB Anywhere",
	Example: `yba storage-config nfs create --name <storage-configuration-name> \
	--backup-location <backup-location>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		storageNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(storageNameFlag) {
			cmd.Help()
			util.Fatal("No storage configuration name found to create")
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		storageName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}

		backupLocation, err := cmd.Flags().GetString("backup-location")
		if err != nil {
			util.FatalErr(err)
		}

		storageCode := util.NFSStorageConfigType

		data := map[string]interface{}{
			"BACKUP_LOCATION": backupLocation,
		}

		requestBody := ybaclient.CustomerConfig{
			Name:         storageCode,
			CustomerUUID: authAPI.CustomerUUID,
			ConfigName:   storageName,
			Type:         util.StorageCustomerConfigType,
			Data:         data,
		}

		rCreate, response, err := authAPI.CreateCustomerConfig().
			Config(requestBody).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Storage Configuration: NFS", "Create")
		}

		storageUUID := rCreate.GetConfigUUID()
		storageconfigurationutil.CreateStorageConfigurationUtil(authAPI, storageName, storageUUID)

	},
}

func init() {
	createNFSStorageConfigurationCmd.Flags().SortFlags = false
	createNFSStorageConfigurationCmd.Flags().String("backup-location", "",
		"[Required] The complete backup location including.")
	createNFSStorageConfigurationCmd.MarkFlagRequired("backup-location")

}
