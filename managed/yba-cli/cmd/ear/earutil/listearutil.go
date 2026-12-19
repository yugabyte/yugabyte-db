/*
 * Copyright (c) YugabyteDB, Inc.
 */

package earutil

import (
	"fmt"
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/ear"
)

// ListEARUtil executes the list ear command
func ListEARUtil(cmd *cobra.Command, commandCall, earCode string) {
	authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

	earCode = strings.ToUpper(earCode)
	callSite := "EAR"
	if !util.IsEmptyString(commandCall) {
		callSite = fmt.Sprintf("%s: %s", callSite, commandCall)
	}

	kmsConfigs := listKMSConfigs(cmd, authAPI, callSite, earCode)

	earCtx := formatter.Context{
		Command: "list",
		Output:  os.Stdout,
		Format:  ear.NewEARFormat(viper.GetString("output")),
	}
	if len(kmsConfigs) < 1 {
		if util.IsOutputType(formatter.TableFormatKey) {
			logrus.Info("No encryption at rest configurations found\n")
		} else {
			logrus.Info("[]\n")
		}
		return
	}
	ear.Write(earCtx, kmsConfigs)
}

// listKMSConfigs uses the paged API only when the PREVIEW feature flag is on
func listKMSConfigs(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	callSite, earCode string,
) []util.KMSConfig {
	if util.IsFeatureFlagEnabled(util.PREVIEW) {
		return listKMSConfigsPaged(cmd, authAPI, callSite, earCode)
	}
	kmsConfigsList, err := authAPI.GetListOfKMSConfigs(callSite, "List")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	// filter by name and/or by ear code
	earName, err := cmd.Flags().GetString("name")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}

	return KMSConfigNameAndCodeFilter(earName, earCode, kmsConfigsList)
}

// AddListPagingFlags adds the paging flags to an EAR list command when PREVIEW is on
func AddListPagingFlags(cmd *cobra.Command) {
	util.AddPreviewPagingFlags(cmd, "configurations", " Needs YugabyteDB Anywhere "+
		util.HelpVersion(util.YBAAllowPagedListMinStableVersion)+" or later.", true)
}

// listKMSConfigsPaged reads the KMS configurations with the v2 paged API, or with the v1 call
// on a YugabyteDB Anywhere that does not have it
func listKMSConfigsPaged(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	callSite, earCode string,
) []util.KMSConfig {
	earName, err := cmd.Flags().GetString("name")
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	paged, version, err := authAPI.CheckValidYBAVersion(ybaAuthClient.YBAMinimumVersion{
		Stable:  util.YBAAllowPagedListMinStableVersion,
		Preview: util.YBAAllowPagedListMinPreviewVersion,
	})
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if !paged {
		if err := util.CheckNoPagingFlags(cmd, version); err != nil {
			logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		kmsConfigsList, err := authAPI.GetListOfKMSConfigs(callSite, "List")
		if err != nil {
			logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		return KMSConfigNameAndCodeFilter(earName, earCode, kmsConfigsList)
	}

	pageFetch := func(
		spec ybav2client.KmsConfigPagedQuerySpec,
	) (*ybav2client.KmsConfigPagedResp, error) {
		r, response, err := authAPI.PageListKmsConfigs().KmsConfigPagedQuerySpec(spec).Execute()
		if err != nil {
			return nil, util.ErrorFromHTTPResponse(response, err, callSite, "List")
		}
		return r, nil
	}
	return util.ListPages(cmd, "configurations", true,
		kmsConfigPages(earName, earCode, pageFetch), kmsConfigID)
}

func kmsConfigID(c util.KMSConfig) string { return c.ConfigUUID }

// kmsConfigPages reads the pages of the v2 list. The API has no filters, so the name and
// code are matched on the client.
func kmsConfigPages(
	earName, earCode string,
	pageFetch func(ybav2client.KmsConfigPagedQuerySpec) (*ybav2client.KmsConfigPagedResp, error),
) util.FetchPage[util.KMSConfig] {
	spec := ybav2client.KmsConfigPagedQuerySpec{}
	spec.SetDirection("ASC")
	return func(offset, limit int32) ([]util.KMSConfig, bool, error) {
		spec.SetOffset(offset)
		spec.SetLimit(limit)
		r, err := pageFetch(spec)
		if err != nil {
			return nil, false, err
		}
		page := make([]util.KMSConfig, 0, len(r.GetEntities()))
		for _, k := range r.GetEntities() {
			c, ok, err := toV1KMSConfig(k)
			if err != nil {
				return nil, false, err
			}
			if ok {
				page = append(page, c)
			}
		}
		return KMSConfigNameAndCodeFilter(earName, earCode, page), r.GetHasNext(), nil
	}
}

// toV1KMSConfig builds the v1 list item of a v2 KMS configuration and converts it as the v1
// list does. It returns false for a configuration with no credentials, which v1 leaves out.
func toV1KMSConfig(k ybav2client.KmsConfiguration) (util.KMSConfig, bool, error) {
	spec := k.GetSpec()
	info := k.GetInfo()
	if len(spec.GetCredentials()) == 0 {
		return util.KMSConfig{}, false, nil
	}
	c, err := util.ConvertToKMSConfig(map[string]interface{}{
		"credentials": spec.GetCredentials(),
		"metadata": map[string]interface{}{
			"configUUID": info.GetUuid(),
			"provider":   spec.GetProvider(),
			"in_use":     info.GetInUse(),
			"name":       spec.GetName(),
		},
	})
	return c, err == nil, err
}
