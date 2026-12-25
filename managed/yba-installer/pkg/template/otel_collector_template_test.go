/*
* Copyright (c) YugabyteDB, Inc.
 */

package template

import (
	"fmt"
	"strings"
	"testing"

	"github.com/spf13/viper"

	"github.com/yugabyte/yugabyte-db/managed/yba-installer/pkg/common"
)

// renderTemplateServices renders a template from the source tree with the given stand-in for the
// service struct, and returns each entry's contents by name.
func renderTemplateServices(t *testing.T, templateFile string, data any) map[string]string {
	t.Helper()
	rendered, err := renderTemplate("../../config/templates/"+templateFile, data)
	if err != nil {
		t.Fatal(err)
	}
	jsonData, err := readYAMLtoJSON(rendered)
	if err != nil {
		t.Fatal(err)
	}
	services := map[string]string{}
	for _, s := range jsonData["services"].([]any) {
		service := s.(map[string]any)
		services[fmt.Sprint(service["name"])] = fmt.Sprint(service["contents"])
	}
	return services
}

func renderOtelCollectorUnit(t *testing.T, asRoot, fipsEnabled bool) string {
	t.Helper()
	oldVersion := common.Version
	t.Cleanup(func() { common.Version = oldVersion; viper.Reset() })
	common.Version = "2.0.0.0-b1" // normally set by ldflags; logrotateD needs it
	viper.Set("as_root", asRoot)
	viper.Set("service_username", "yugabyte")
	viper.Set("fips.enabled", fipsEnabled)

	dirs := struct {
		SystemdFileLocation, WrapperPath, PackageDir, ConfigDir, WorkDir, LogDir string
	}{
		SystemdFileLocation: "/etc/systemd/system/otel-collector.service",
		WrapperPath:         "/opt/yugabyte/software/2.0.0.0-b1/yb-platform/devops/bin/run_otel_collector.sh",
		PackageDir:          "/opt/yugabyte/software/2.0.0.0-b1/yba_installer/third-party",
		ConfigDir:           "/opt/yugabyte/data/otel-collector",
		WorkDir:             "/opt/yugabyte/software/2.0.0.0-b1/otel-collector",
		LogDir:              "/opt/yugabyte/data/logs",
	}
	services := renderTemplateServices(t, "yba-installer-otel-collector.yml", dirs)
	if _, ok := services["otelCollectorLogrotate"]; !ok {
		t.Error("no otelCollectorLogrotate in the otel-collector template")
	}
	unit, ok := services["otelCollectorService"]
	if !ok {
		t.Fatal("no otelCollectorService in the otel-collector template")
	}
	return unit
}

func TestOtelCollectorUnitExecStart(t *testing.T) {
	unit := renderOtelCollectorUnit(t, true, false)
	want := "ExecStart=/bin/sh -c 'exec " +
		"/opt/yugabyte/software/2.0.0.0-b1/yb-platform/devops/bin/run_otel_collector.sh \\\n" +
		"  --config-dir /opt/yugabyte/data/otel-collector \\\n" +
		"  --package-dir /opt/yugabyte/software/2.0.0.0-b1/yba_installer/third-party \\\n" +
		"  --work-dir /opt/yugabyte/software/2.0.0.0-b1/otel-collector \\\n" +
		"  >> /opt/yugabyte/data/logs/otel-collector.log 2>&1'\n"
	if !strings.Contains(unit, want) {
		t.Errorf("unit lacks ExecStart\n%s\ngot:\n%s", want, unit)
	}
}

// The collector reads files YBA writes with mode 600, so it must run as the YBA service user.
func TestOtelCollectorUnitUser(t *testing.T) {
	unit := renderOtelCollectorUnit(t, true, false)
	if !strings.Contains(unit, "User=yugabyte\n") || !strings.Contains(unit, "Group=yugabyte\n") {
		t.Errorf("root install unit does not run as the service user:\n%s", unit)
	}
	// A non-root install runs it as a user unit of the service user, which takes no User=.
	unit = renderOtelCollectorUnit(t, false, false)
	if strings.Contains(unit, "User=") {
		t.Errorf("non-root install unit sets User=:\n%s", unit)
	}
}

func TestOtelCollectorUnitFipsMode(t *testing.T) {
	const off = `Environment="GODEBUG=fips140=off"`
	if unit := renderOtelCollectorUnit(t, true, false); !strings.Contains(unit, off) {
		t.Errorf("non-FIPS unit lacks %s:\n%s", off, unit)
	}
	if unit := renderOtelCollectorUnit(t, true, true); strings.Contains(unit, "GODEBUG") {
		t.Errorf("FIPS unit turns FIPS mode off:\n%s", unit)
	}
}
