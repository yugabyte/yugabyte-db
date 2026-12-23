/*
 * Copyright (c) YugabyteDB, Inc.
 */

package configuration

import (
	"fmt"
	"net/http"
	"sort"
	"strings"

	"github.com/sirupsen/logrus"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	alertconfiguration "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/alert/configuration"
)

func populateAlertDestinationAndTemplates(authAPI *ybaAuthClient.AuthAPIClient, operation string) {
	var err error
	var response *http.Response
	messageOperation := fmt.Sprintf("%s - Get Alert Destinations", operation)
	alertconfiguration.AlertDestinations, response, err = authAPI.ListAlertDestinations().Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Alert Policy", messageOperation)
	}

	alertconfiguration.Templates, response, err = authAPI.ListAlertTemplates().
		ListTemplatesRequest(ybaclient.AlertTemplateApiFilter{}).
		Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Alert Policy", messageOperation)
	}
}

// findAlertConfigurationsByName returns the alert policies named name, newest first.
func findAlertConfigurationsByName(
	authAPI *ybaAuthClient.AuthAPIClient,
	name string,
	operation string,
) []ybaclient.AlertConfiguration {
	r, response, err := authAPI.ListAlertConfigurations().
		ListAlertConfigurationsRequest(ybaclient.AlertConfigurationApiFilter{
			Name: util.GetStringPointer(name),
		}).
		Execute()
	if err != nil {
		util.FatalHTTPError(
			response,
			err,
			"Alert Policy",
			fmt.Sprintf("%s - List Alert Configurations", operation),
		)
	}
	// The server filter is a substring match; keep whole names, in the server's case rule.
	alerts := make([]ybaclient.AlertConfiguration, 0)
	for _, e := range r {
		if strings.EqualFold(e.GetName(), name) {
			alerts = append(alerts, e)
		}
	}
	sort.SliceStable(alerts, func(i, j int) bool {
		return alerts[i].GetCreateTime().After(alerts[j].GetCreateTime())
	})
	return alerts
}

// uniqueAlertConfiguration returns the only policy in alerts. It returns an error when there
// is none, or when there are more, with their UUIDs.
func uniqueAlertConfiguration(
	alerts []ybaclient.AlertConfiguration,
	name string,
) (ybaclient.AlertConfiguration, error) {
	switch len(alerts) {
	case 0:
		return ybaclient.AlertConfiguration{}, noAlertPolicyError(name)
	case 1:
		return alerts[0], nil
	}
	uuids := make([]string, 0, len(alerts))
	for _, a := range alerts {
		uuids = append(uuids, a.GetUuid())
	}
	return ybaclient.AlertConfiguration{}, fmt.Errorf(
		"%d alert policies have the name %s, UUIDs: %s",
		len(alerts), name, strings.Join(uuids, ", "))
}

// noAlertPolicyError is the "not found" error of every alert policy command.
func noAlertPolicyError(name string) error {
	return fmt.Errorf("no alert policy with name: %s found", name)
}

// findAlertConfigurationByName returns the one alert policy named name, and exits when the
// name matches none or more than one.
func findAlertConfigurationByName(
	authAPI *ybaAuthClient.AuthAPIClient,
	name string,
	operation string,
) ybaclient.AlertConfiguration {
	alert, err := uniqueAlertConfiguration(
		findAlertConfigurationsByName(authAPI, name, operation), name)
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	return alert
}
