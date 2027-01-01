/*
 * Copyright (c) YugabyteDB, Inc.
 */

package checks

import (
	"fmt"
	"net"
	"strconv"

	"github.com/spf13/viper"
	log "github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/logging"
)

// Port check initialized
var Port = &portCheck{"port", false}

type portCheck struct {
	name        string
	skipAllowed bool
}

// Name gets the name of the check
func (p portCheck) Name() string {
	return p.name
}

// SkipAllowed gets if the check can be skipped.
func (p portCheck) SkipAllowed() bool {
	return p.skipAllowed
}

// Execute validates all necessary ports are available.
func (p portCheck) Execute() Result {
	res := Result{
		Check:  p.name,
		Status: StatusPassed,
	}
	var ports []int = []int{
		viper.GetInt("prometheus.port"),
		viper.GetInt("platform.port"),
	}

	if viper.GetBool("postgres.install.enabled") {
		ports = append(ports, viper.GetInt("postgres.install.port"))
	}
	if viper.GetBool("perfAdvisor.enabled") {
		ports = append(ports, viper.GetInt("perfAdvisor.port"))
	}
	if viper.GetBool("nodeExporter.enabled") {
		ports = append(ports, viper.GetInt("nodeExporter.port"))
	}
	if viper.GetBool("otelCollector.enabled") {
		ports = append(ports, viper.GetInt("otelCollector.metricsPort"))
	}

	if usedPorts := busyPorts(ports); len(usedPorts) > 0 {
		err := fmt.Errorf("could not listen on port(s) %v - check they are free", usedPorts)
		res.Error = err
		res.Status = StatusCritical
	}
	return res
}

// busyPorts returns the ports this host cannot listen on.
func busyPorts(ports []int) []int {
	usedPorts := make([]int, 0, len(ports))
	for _, port := range ports {
		listener, err := net.Listen("tcp", ":"+strconv.Itoa(port))
		if err != nil {
			usedPorts = append(usedPorts, port)
		} else {
			log.Info(fmt.Sprintf("Connection to port: %d successful.", port))
		}
		if listener != nil {
			listener.Close()
		}
	}
	return usedPorts
}

// NewServicePorts checks, on upgrade, the ports of the services the upgrade installs for the first
// time. The ports of services that already run are in use by them, so the install-time check
// cannot be rerun. Like that check it cannot be skipped: the service would fail on the busy port
// later, once it has something to do, and the fix is a line in yba-ctl.yml.
var NewServicePorts = &newServicePortsCheck{name: "new_service_ports", skipAllowed: false}

// SetNewServicePorts sets the ports NewServicePorts checks.
func SetNewServicePorts(ports []int) {
	NewServicePorts.ports = ports
}

type newServicePortsCheck struct {
	name        string
	skipAllowed bool
	ports       []int
}

// Name gets the name of the check
func (p *newServicePortsCheck) Name() string {
	return p.name
}

// SkipAllowed gets if the check can be skipped.
func (p *newServicePortsCheck) SkipAllowed() bool {
	return p.skipAllowed
}

// Execute validates that the new services' ports are free.
func (p *newServicePortsCheck) Execute() Result {
	res := Result{
		Check:  p.name,
		Status: StatusPassed,
	}
	if usedPorts := busyPorts(p.ports); len(usedPorts) > 0 {
		res.Error = fmt.Errorf(
			"could not listen on port(s) %v, which services this upgrade adds need - free them,"+
				" or set another port in yba-ctl.yml", usedPorts)
		res.Status = StatusCritical
	}
	return res
}
