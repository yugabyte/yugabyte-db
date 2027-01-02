/*
 * Copyright (c) YugabyteDB, Inc.
 */

package xcluster

import (
	"fmt"
	"strings"

	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// GetSourceAndTargetXClusterUniverse returns source and target universe
func GetSourceAndTargetXClusterUniverse(
	authAPI *ybaAuthClient.AuthAPIClient,
	sourceUniverseName, targetUniverseName, sourceUniverseUUID, targetUniverseUUID string,
	operation string,
) (ybaclient.UniverseResp, ybaclient.UniverseResp) {
	universeListRequest := authAPI.ListUniverses()

	var sourceUniverse, targetUniverse ybaclient.UniverseResp
	if !util.IsEmptyString(sourceUniverseName) {
		sourceUniverseList, response, err := universeListRequest.Name(sourceUniverseName).Execute()
		if err != nil {
			util.FatalHTTPError(
				response, err, "xCluster",
				fmt.Sprintf("%s - Get Source Universe", operation))
		}
		if len(sourceUniverseList) < 1 {
			util.Fatal(fmt.Sprintf("No universes with name: %s found", sourceUniverseName))
		}
		sourceUniverse = sourceUniverseList[0]
	} else if !util.IsEmptyString(sourceUniverseUUID) {

		rSourceUniverse, response, err := authAPI.GetUniverse(sourceUniverseUUID).Execute()
		if err != nil {
			util.FatalHTTPError(
				response, err, "xCluster",
				fmt.Sprintf("%s - Get Source Universe", operation))
		}

		sourceUniverse = util.CheckAndDereference(
			rSourceUniverse,
			fmt.Sprintf("No source universe found with uuid %s", sourceUniverseUUID),
		)
	}

	if strings.TrimSpace(sourceUniverse.GetName()) == "" {
		util.Fatal(fmt.Sprintf("No universes with name: %s found", sourceUniverseName))
	}

	if !util.IsEmptyString(targetUniverseName) {

		targetUniverseList, response, err := universeListRequest.Name(targetUniverseName).Execute()
		if err != nil {
			util.FatalHTTPError(
				response, err, "xCluster", fmt.Sprintf("%s - Get Target Universe", operation))
		}
		if len(targetUniverseList) < 1 {
			util.Fatal(fmt.Sprintf("No universes with name: %s found", targetUniverseName))
		}
		targetUniverse = targetUniverseList[0]
	} else if !util.IsEmptyString(targetUniverseUUID) {
		rTargetUniverse, response, err := authAPI.GetUniverse(targetUniverseUUID).Execute()
		if err != nil {
			util.FatalHTTPError(
				response, err, "xCluster", fmt.Sprintf("%s - Get Target Universe", operation))
		}

		targetUniverse = util.CheckAndDereference(
			rTargetUniverse,
			fmt.Sprintf("No target universe found with uuid %s", targetUniverseUUID),
		)
	}

	if strings.TrimSpace(targetUniverse.GetName()) == "" && operation != "Full Copy Tables" {
		util.Fatal(fmt.Sprintf("No universes with name: %s found", targetUniverseName))
	}

	return sourceUniverse, targetUniverse
}
