/*
 * Copyright (c) YugabyteDB, Inc.
 */

package cmd

import (
	"github.com/spf13/viper"

	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/ybactlstate"
)

// optionalService is a service that yba-ctl.yml can enable or disable after install. configKey is
// the yba-ctl.yml flag; stateFlag is the state field that records whether the last install,
// upgrade or reconfigure left the service installed. portKey is the yba-ctl.yml key of the port it
// listens on, if it listens on one.
type optionalService struct {
	name      string
	configKey string
	stateFlag func(*ybactlstate.State) *bool
	portKey   string
}

var optionalServices = []optionalService{
	{PerfAdvisorServiceName, "perfAdvisor.enabled",
		func(s *ybactlstate.State) *bool { return &s.Services.PerfAdvisor }, "perfAdvisor.port"},
	{NodeExporterServiceName, "nodeExporter.enabled",
		func(s *ybactlstate.State) *bool { return &s.Services.NodeExporter }, "nodeExporter.port"},
	{ByocApiProxyServiceName, "byocApiProxy.enabled",
		func(s *ybactlstate.State) *bool { return &s.Services.ByocApiProxy }, ""},
	{OtelCollectorServiceName, "otelCollector.enabled",
		func(s *ybactlstate.State) *bool { return &s.Services.OtelCollector },
		"otelCollector.metricsPort"},
}

// newServicePorts returns the ports of the optional services that are enabled now but that the
// previous install, upgrade or reconfigure did not install: nothing has checked them on this host.
func newServicePorts(state *ybactlstate.State) []int {
	var ports []int
	for _, o := range optionalServices {
		if o.portKey != "" && o.enabled() && !o.installed(state) {
			ports = append(ports, viper.GetInt(o.portKey))
		}
	}
	return ports
}

// optionalServiceByName returns the optional service called name, or nil for a core service.
func optionalServiceByName(name string) *optionalService {
	for i := range optionalServices {
		if optionalServices[i].name == name {
			return &optionalServices[i]
		}
	}
	return nil
}

func (o optionalService) enabled() bool {
	return viper.GetBool(o.configKey)
}

func (o optionalService) installed(state *ybactlstate.State) bool {
	return *o.stateFlag(state)
}

func (o optionalService) setInstalled(state *ybactlstate.State, installed bool) {
	*o.stateFlag(state) = installed
}
