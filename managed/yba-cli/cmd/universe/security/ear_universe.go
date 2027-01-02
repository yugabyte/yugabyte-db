/*
 * Copyright (c) YugabyteDB, Inc.
 */

package security

import (
	"fmt"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/ear/earutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/universe/universeutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// encryptionAtRestCmd represents the universe security encryption-at-rest command
var encryptionAtRestCmd = &cobra.Command{
	Use:     "ear",
	Aliases: []string{"encryption-at-rest", "kms"},
	Short:   "Encryption-at-rest settings for a universe",
	Long:    "Encryption-at-rest settings for a universe",
	Example: `yba universe security ear --name <universe-name> --operation <operation>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(universeName) == 0 {
			cmd.Help()
			util.Fatal("No universe name found to change settings")
		}

		// Validations before EAR upgrade operation
		skipValidations, err := cmd.Flags().GetBool("skip-validations")
		if err != nil {
			util.FatalErr(err)
		}
		if !skipValidations {
			_, _, err := universeutil.Validations(cmd, util.SecurityOperation)
			if err != nil {
				util.FatalErr(err)
			}

		}
		err = util.ConfirmCommand(
			fmt.Sprintf(
				"Are you sure you want to change encryption at rest configuration for %s: %s",
				util.UniverseType,
				universeName,
			),
			viper.GetBool("force"),
		)
		if err != nil {
			util.FatalErr(err)
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI, universe, err := universeutil.Validations(cmd, util.UpgradeOperation)
		if err != nil {
			util.FatalErr(err)
		}

		universeName := universe.GetName()
		universeUUID := universe.GetUniverseUUID()
		universeDetails := universe.GetUniverseDetails()
		earConfig := universeDetails.GetEncryptionAtRestConfig()

		operation, err := cmd.Flags().GetString("operation")
		if err != nil {
			util.FatalErr(err)
		}
		configName, err := cmd.Flags().GetString("config-name")
		if err != nil {
			util.FatalErr(err)
		}

		operation = strings.ToUpper(operation)
		if strings.Compare(operation, util.EnableOpType) != 0 &&
			strings.Compare(operation, util.DisableOpType) != 0 &&
			strings.Compare(operation, util.RotateKMSConfigKMSOpType) != 0 &&
			strings.Compare(operation, util.RotateUniverseKeyKMSOpType) != 0 {
			util.Fatal("Invalid operation. " +
				"Allowed values: enable, disable," +
				" rotate-universe-key, rotate-kms-config")
		}
		var requestBody ybaclient.EncryptionAtRestConfig
		switch operation {
		case util.EnableOpType, util.RotateKMSConfigKMSOpType:
			requestBody, err = earEnableRequest(authAPI, earConfig, configName, operation)
			if err != nil {
				util.FatalErr(err)
			}
		case util.DisableOpType:
			requestBody, err = earDisableRequest(earConfig)
			if err != nil {
				util.FatalErr(err)
			}
		case util.RotateUniverseKeyKMSOpType:
			if earConfig.GetEncryptionAtRestEnabled() ||
				strings.Compare(earConfig.GetOpType(), util.EnableOpType) == 0 {
				requestBody = ybaclient.EncryptionAtRestConfig{
					KmsConfigUUID: util.GetStringPointer(earConfig.GetKmsConfigUUID()),
					OpType:        util.GetStringPointer(util.EnableOpType),
				}
			} else {
				util.Fatal("Cannot rotate universe key if encryption at rest is not enabled")
			}

		}

		earAPICall(authAPI, universeName, universeUUID, requestBody)

	},
}

func init() {
	encryptionAtRestCmd.Flags().SortFlags = false

	encryptionAtRestCmd.Flags().String("operation", "",
		"[Required] Enable or disable encryption-at-rest in a universe. "+
			"Allowed values: enable, disable, rotate-universe-key, rotate-kms-config.")
	encryptionAtRestCmd.MarkFlagRequired("operation")
	encryptionAtRestCmd.Flags().String("config-name", "",
		fmt.Sprintf("[Optional] Key management service configuration name for master key. %s.",
			formatter.Colorize("Required for enable and rotate-kms-config operations, "+
				"ignored otherwise", formatter.GreenColor)))

}

func earEnableRequest(
	authAPI *client.AuthAPIClient,
	earConfig ybaclient.EncryptionAtRestConfig,
	configName, operation string) (
	ybaclient.EncryptionAtRestConfig,
	error,
) {
	if earConfig.GetEncryptionAtRestEnabled() ||
		strings.Compare(earConfig.GetOpType(), util.EnableOpType) == 0 {
		if strings.Compare(operation, util.EnableOpType) == 0 {
			util.Fatal("Encryption at rest is already enabled")
		}
	} else {
		if strings.Compare(operation, util.RotateKMSConfigKMSOpType) == 0 {
			util.Fatal("Encryption at rest is not enabled, cannot rotate KMS configuration")
		}
	}

	if util.IsEmptyString(configName) {
		util.Fatal("Configuration name is required to enable encryption at rest " +
			"or to rotate KMS configuration.")
	}

	configUUID, err := getKMSConfigUUID(authAPI, configName)
	if err != nil {
		util.FatalErr(err)
	}

	if strings.Compare(operation, util.RotateKMSConfigKMSOpType) == 0 &&
		strings.Compare(configUUID, earConfig.GetKmsConfigUUID()) == 0 {
		util.Fatal(fmt.Sprintf("Universe encryption at rest is already using configuration: %s (%s)",
			configName, configUUID))
	}
	{
	}

	return ybaclient.EncryptionAtRestConfig{
		KmsConfigUUID: util.GetStringPointer(configUUID),
		OpType:        util.GetStringPointer(util.EnableOpType),
	}, nil

}

func earDisableRequest(
	earConfig ybaclient.EncryptionAtRestConfig) (
	ybaclient.EncryptionAtRestConfig,
	error,
) {
	if !earConfig.GetEncryptionAtRestEnabled() ||
		strings.Compare(earConfig.GetOpType(), util.DisableOpType) == 0 {
		util.Fatal("Encryption at rest is already disabled")
	}

	return ybaclient.EncryptionAtRestConfig{
		OpType: util.GetStringPointer(util.DisableOpType),
	}, nil
}

func getKMSConfigUUID(authAPI *client.AuthAPIClient, configName string) (string, error) {
	kmsConfigsList, err := authAPI.GetListOfKMSConfigs(
		"Universe",
		"Master Key Rotation - Get KMS Configurations",
	)
	if err != nil {
		return "", err
	}
	kmsConfigs := earutil.KMSConfigNameAndCodeFilter(configName, "", kmsConfigsList)
	if len(kmsConfigs) > 0 {
		return kmsConfigs[0].ConfigUUID, nil
	}
	return "", fmt.Errorf("No configurations with name: %s found", configName)
}

func earAPICall(
	authAPI *client.AuthAPIClient,
	universeName string,
	universeUUID string,
	requestBody ybaclient.EncryptionAtRestConfig,
) {
	r, response, err := authAPI.SetUniverseKey(
		universeUUID).SetUniverseKeyRequest(requestBody).Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Universe", "Master Key Rotation")
	}

	logrus.Info(
		fmt.Sprintf("Setting encryption at rest configuration in universe %s (%s)\n",
			formatter.Colorize(universeName, formatter.GreenColor),
			universeUUID,
		))

	universeutil.WaitForUpgradeUniverseTask(authAPI, universeName, &ybaclient.YBPTask{
		TaskUUID:     util.GetStringPointer(r.GetTaskUUID()),
		ResourceUUID: util.GetStringPointer(universeUUID),
	})

}
