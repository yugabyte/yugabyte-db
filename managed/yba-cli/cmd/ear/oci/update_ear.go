/*
 * Copyright (c) YugabyteDB, Inc.
 */

package oci

import (
	"fmt"
	"maps"
	"strings"

	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/ear/earutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// updateOCIEARCmd represents the ear command
var updateOCIEARCmd = &cobra.Command{
	Use:     "update",
	Aliases: []string{"edit"},
	Short:   "Update a YugabyteDB Anywhere OCI encryption at rest (EAR) configuration",
	Long: "Update an OCI encryption at rest (EAR) configuration in YugabyteDB Anywhere. " +
		"API key credentials and compartment OCID can be updated. " +
		"API key credentials that are not given keep their stored values. " +
		"Auth type, vault, region, and key name cannot be changed.",
	Example: `yba ear oci update --name <config-name> \
    --fingerprint <fingerprint> --private-key-file-path <path-to-pem>

yba ear oci update --name <config-name> \
    --tenancy-id <tenancy-ocid> --user-id <user-ocid> --fingerprint <fingerprint> \
    --private-key-file-path <path-to-pem>

yba ear oci update --name <config-name> --compartment-id <compartment-ocid>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		configNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(configNameFlag) {
			cmd.Help()
			util.Fatal("No encryption at rest config name found to update")
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		runUpdateOCIEAR(cmd)
	},
}

func init() {
	updateOCIEARCmd.Flags().SortFlags = false
	addUpdateOCIEARFlags(updateOCIEARCmd)
}

func addUpdateOCIEARFlags(cmd *cobra.Command) {
	cmd.Flags().String("tenancy-id", "",
		"[Optional] Update OCI tenancy OCID.")
	cmd.Flags().String("user-id", "",
		"[Optional] Update OCI user OCID.")
	cmd.Flags().String("fingerprint", "",
		"[Optional] Update API signing key fingerprint. Must be set with "+
			"--private-key-file-path.")
	cmd.Flags().String("private-key-file-path", "",
		"[Optional] Path to the updated API private key PEM file. Must be set with "+
			"--fingerprint.")
	cmd.Flags().String("compartment-id", "",
		"[Optional] Update OCI compartment OCID.")
	cmd.MarkFlagsRequiredTogether("fingerprint", "private-key-file-path")
}

func runUpdateOCIEAR(cmd *cobra.Command) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
	configName, err := cmd.Flags().GetString("name")
	if err != nil {
		util.FatalErr(err)
	}
	config, err := earutil.GetEARConfig(authAPI, configName, util.OCIEARType)
	if err != nil {
		util.FatalErr(err)
	}
	if config.OCI == nil {
		util.Fatal(fmt.Sprintf("No OCI details found for %s", configName))
	}

	requestBody := map[string]interface{}{}
	hasUpdates := false
	apiKeyFlags := apiKeyFlagsSetCount(cmd)

	if strings.EqualFold(config.OCI.AuthType, util.OCIAuthTypeInstancePrincipal) &&
		apiKeyFlags > 0 {
		util.Fatal("API key flags cannot be set on a configuration that uses " +
			"INSTANCE_PRINCIPAL auth")
	}

	apiKeyFields, err := apiKeyUpdateFields(cmd)
	if err != nil {
		util.FatalErr(err)
	}
	if len(apiKeyFields) > 0 {
		hasUpdates = true
		maps.Copy(requestBody, apiKeyFields)
	}

	if cmd.Flags().Changed("compartment-id") {
		compartmentID, err := cmd.Flags().GetString("compartment-id")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(compartmentID) {
			util.Fatal("--compartment-id cannot be empty")
		}
		hasUpdates = true
		requestBody[util.OCICompartmentIDField] = compartmentID
	}

	if hasUpdates {
		earutil.UpdateEARConfig(
			authAPI,
			configName,
			config.ConfigUUID,
			util.OCIEARType,
			requestBody)
		return
	}
	util.Fatal("No fields found to update")
}

// apiKeyUpdateFields returns the auth config fields for the API key flags that
// are set. YBA keeps the stored value of every field left out of the edit.
func apiKeyUpdateFields(cmd *cobra.Command) (map[string]interface{}, error) {
	fields := map[string]interface{}{}
	for _, name := range apiKeyFlagNames {
		if !cmd.Flags().Changed(name) {
			continue
		}
		value, err := cmd.Flags().GetString(name)
		if err != nil {
			return nil, err
		}
		if util.IsEmptyString(value) {
			return nil, fmt.Errorf("--%s cannot be empty", name)
		}
		switch name {
		case "tenancy-id":
			fields[util.OCITenancyIDField] = value
		case "user-id":
			fields[util.OCIUserIDField] = value
		case "fingerprint":
			fields[util.OCIFingerprintField] = value
		case "private-key-file-path":
			privateKey, err := readPrivateKey(value)
			if err != nil {
				return nil, err
			}
			fields[util.OCIPrivateKeyContentField] = privateKey
		}
	}
	return fields, nil
}
