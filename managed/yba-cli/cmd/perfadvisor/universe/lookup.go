/*
 * Copyright (c) YugabyteDB, Inc.
 */

package universe

import (
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// The API works in UUIDs; the CLI works in names. These resolve one to the
// other and fail loudly, so a typo is an error rather than a request against
// something that does not exist.

func universeUUIDFromName(authAPI *ybaAuthClient.AuthAPIClient, name string) string {
	universes, response, err := authAPI.ListUniverses().Name(name).Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Perf Advisor Universe", "List")
	}
	if len(universes) < 1 {
		util.Fatal("No universe named \"" + name + "\" found")
	}
	return universes[0].GetUniverseUUID()
}

func endpointUUIDFromName(authAPI *ybaAuthClient.AuthAPIClient, name string) string {
	endpoints, response, err := authAPI.ListPerfAdvisorEndpoints().Execute()
	if err != nil {
		util.FatalHTTPError(
			response, err, "Perf Advisor Endpoint", "List")
	}
	for _, endpoint := range endpoints {
		if endpoint.GetSpec().Name == name {
			return endpoint.GetInfo().Uuid
		}
	}
	util.Fatal("No Perf Advisor endpoint named \"" + name + "\" found")
	return ""
}

// soleCollectorUUID returns the collector to register with. Only the embedded
// collector is supported today, so there is nothing to choose between; more
// than one is an ambiguity the CLI refuses to guess at.
func soleCollectorUUID(authAPI *ybaAuthClient.AuthAPIClient) string {
	collectors, response, err := authAPI.ListAllPACollectors().Execute()
	if err != nil {
		util.FatalHTTPError(
			response, err, "Perf Advisor Collector", "List")
	}
	if len(collectors) < 1 {
		util.Fatal("No Perf Advisor collector is configured for this customer")
	}
	if len(collectors) > 1 {
		util.Fatal("More than one Perf Advisor collector is configured; this command " +
			"supports a single collector")
	}
	return collectors[0].GetUuid()
}
