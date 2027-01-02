/*
 * Copyright (c) YugabyteDB, Inc.
 */

package aws

import (
	"fmt"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/ear/earutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// updateAWSEARCmd represents the ear command
var updateAWSEARCmd = &cobra.Command{
	Use:     "update",
	Aliases: []string{"edit"},
	Short:   "Update a YugabyteDB Anywhere AWS encryption at rest (EAR) configuration",
	Long:    "Update an AWS encryption at rest (EAR) configuration in YugabyteDB Anywhere",
	Example: `yba ear aws update --name <config-name> \
	--access-key-id <access-key-id> --secret-access-key <secret-access-key>\
	--endpoint <endpoint>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		configNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(configNameFlag) {
			cmd.Help()
			util.Fatal("No encryption at rest config name found to update")
		}
		isIAM, err := cmd.Flags().GetBool("use-iam-instance-profile")
		if err != nil {
			util.FatalErr(err)
		}

		accessKeyID, err := cmd.Flags().GetString("access-key-id")
		if err != nil {
			util.FatalErr(err)
		}
		if isIAM && len(accessKeyID) > 0 {
			cmd.Help()
			util.Fatal("Cannot set both credentials and use-iam-instance-profile")
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		configName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		config, err := earutil.GetEARConfig(authAPI, configName, util.AWSEARType)
		if err != nil {
			util.FatalErr(err)
		}

		aws := config.AWS
		if aws == nil {
			util.Fatal(fmt.Sprintf("No AWS details found for %s", configName))
		}

		requestBody := make(map[string]interface{})

		hasUpdates := false

		accessKeyID, err := cmd.Flags().GetString("access-key-id")
		if err != nil {
			util.FatalErr(err)
		}
		secretAccessKey, err := cmd.Flags().GetString("secret-access-key")
		if err != nil {
			util.FatalErr(err)
		}
		if !util.IsEmptyString(accessKeyID) &&
			!util.IsEmptyString(secretAccessKey) {
			logrus.Debug("Updating AWS credentials\n")
			hasUpdates = true
			requestBody[util.AWSAccessKeyEnv] = accessKeyID
			requestBody[util.AWSSecretAccessKeyEnv] = secretAccessKey
		}

		isIAMFlagSet := cmd.Flags().Changed("use-iam-instance-profile")
		if isIAMFlagSet {
			isIAM, err := cmd.Flags().GetBool("use-iam-instance-profile")
			if err != nil {
				util.FatalErr(err)
			}
			if isIAM {
				logrus.Debug("Updating configuration to use IAM instance profile\n")
				hasUpdates = true
				requestBody[util.AWSAccessKeyEnv] = ""
				requestBody[util.AWSSecretAccessKeyEnv] = ""
			}
		}

		endpoint, err := cmd.Flags().GetString("endpoint")
		if err != nil {
			util.FatalErr(err)
		}
		if !util.IsEmptyString(endpoint) && strings.Compare(aws.EndPoint, endpoint) != 0 {
			logrus.Debug("Updating AWS endpoint\n")
			hasUpdates = true
			requestBody[util.AWSEndpointEnv] = endpoint
		}

		if hasUpdates {
			earutil.UpdateEARConfig(
				authAPI,
				configName,
				config.ConfigUUID,
				util.AWSEARType,
				requestBody)
			return
		}
		util.Fatal("No fields found to update")

	},
}

func init() {
	updateAWSEARCmd.Flags().SortFlags = false

	updateAWSEARCmd.Flags().String("access-key-id", "",
		fmt.Sprintf("[Optional] Update AWS Access Key ID. %s",
			formatter.Colorize("Required for non IAM role based configurations.",
				formatter.GreenColor)))
	updateAWSEARCmd.Flags().String("secret-access-key", "",
		fmt.Sprintf("[Optional] Update AWS Secret Access Key. %s",
			formatter.Colorize("Required for non IAM role based configurations.",
				formatter.GreenColor)))
	updateAWSEARCmd.MarkFlagsRequiredTogether("access-key-id", "secret-access-key")
	updateAWSEARCmd.Flags().Bool("use-iam-instance-profile", false,
		"[Optional] Use IAM Role from the YugabyteDB Anywhere Host. EAR "+
			"creation will fail on insufficient permissions on the host. (default false)")
	updateAWSEARCmd.Flags().String("endpoint", "",
		"[Optional] Updating AWS KMS Endpoint.")

}
