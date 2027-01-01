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

// renderUpgradePrecheck renders the platform template from the source tree and returns the
// upgrade precheck script.
func renderUpgradePrecheck(t *testing.T, fipsEnabled bool) string {
	t.Helper()
	oldVersion := common.Version
	t.Cleanup(func() { common.Version = oldVersion; viper.Reset() })
	common.Version = "2.0.0.0-b1" // normally set by ldflags; installVersionDir needs it
	viper.Set("fips.enabled", fipsEnabled)
	viper.Set("host", "localhost")

	dirs := struct {
		ConfFileLocation, DataDir, PgBin, SystemdFileLocation string
		UpgradePrecheckDir, UpgradePrecheckScriptPath         string
		FixPaths, PlatformPackages                            bool
	}{UpgradePrecheckDir: "/data/upgrade_precheck"}
	rendered, err := renderTemplate("../../config/templates/yba-installer-platform.yml", dirs)
	if err != nil {
		t.Fatal(err)
	}
	jsonData, err := readYAMLtoJSON(rendered)
	if err != nil {
		t.Fatal(err)
	}
	for _, s := range jsonData["services"].([]any) {
		service := s.(map[string]any)
		if service["name"] == "upgradePrecheck" {
			return fmt.Sprint(service["contents"])
		}
	}
	t.Fatal("no upgradePrecheck in the platform template")
	return ""
}

// The precheck reads FIPS mode from the same flag as the platform, to check its entropy source.
func TestUpgradePrecheckFipsMode(t *testing.T) {
	const flag = "-Dorg.bouncycastle.fips.approved_only=true \\\n"
	if script := renderUpgradePrecheck(t, true); !strings.Contains(script, flag) {
		t.Errorf("FIPS precheck lacks %q:\n%s", flag, script)
	}
	script := renderUpgradePrecheck(t, false)
	if strings.Contains(script, "approved_only") {
		t.Errorf("non-FIPS precheck sets approved_only:\n%s", script)
	}
	if !strings.Contains(script, "-Dyba_upgrade_precheck=true \\\n") {
		t.Errorf("precheck command is broken:\n%s", script)
	}
}

// renderPlatformConfig renders the platform template from the source tree and returns
// yb-platform.conf.
func renderPlatformConfig(t *testing.T, otelCollectorEnabled bool) string {
	t.Helper()
	oldVersion := common.Version
	t.Cleanup(func() { common.Version = oldVersion; viper.Reset() })
	common.Version = "2.0.0.0-b1" // normally set by ldflags; installVersionDir needs it
	viper.Set("host", "localhost")
	viper.Set("installRoot", "/opt/yugabyte")
	viper.Set("otelCollector.enabled", otelCollectorEnabled)
	viper.Set("otelCollector.metricsPort", 8891)

	dirs := struct {
		ConfFileLocation, DataDir, PgBin, SystemdFileLocation string
		UpgradePrecheckDir, UpgradePrecheckScriptPath         string
		FixPaths, PlatformPackages                            bool
	}{}
	conf, ok := renderTemplateServices(t, "yba-installer-platform.yml", dirs)["platformConfig"]
	if !ok {
		t.Fatal("no platformConfig in the platform template")
	}
	return conf
}

func TestPlatformConfigLogFiles(t *testing.T) {
	viper.Set("byocApiProxy.enabled", true)
	viper.Set("perfAdvisor.enabled", true)
	conf := renderPlatformConfig(t, true)
	for _, want := range []string{
		`YBA = "/opt/yugabyte/data/logs/*application.log"`,
		`YBA_CTL = "` + common.YbactlLogFile() + `"`,
		`BYOC_API_PROXY = "/opt/yugabyte/data/logs/byoc-api-proxy.log"`,
		`PERF_ADVISOR = "/opt/yugabyte/data/logs/perf-advisor.log"`,
	} {
		if !strings.Contains(conf, want) {
			t.Errorf("platform config lacks %s:\n%s", want, conf)
		}
	}

	viper.Set("byocApiProxy.enabled", false)
	viper.Set("perfAdvisor.enabled", false)
	conf = renderPlatformConfig(t, true)
	for _, disabled := range []string{"BYOC_API_PROXY", "PERF_ADVISOR"} {
		if strings.Contains(conf, disabled) {
			t.Errorf("platform config names the log of the disabled %s:\n%s", disabled, conf)
		}
	}
}

// YBA writes the otel-collector configuration to the directory the otel-collector unit reads.
func TestPlatformConfigOtelCollectorConfigDir(t *testing.T) {
	conf := renderPlatformConfig(t, true)
	for _, want := range []string{
		`yba_otel_collector.config_dir = "/opt/yugabyte/data/otel-collector"`,
		`yba_otel_collector.metrics_port = 8891`,
	} {
		if !strings.Contains(conf, want) {
			t.Errorf("platform config lacks %s:\n%s", want, conf)
		}
	}
	if conf := renderPlatformConfig(t, false); strings.Contains(conf, "yba_otel_collector") {
		t.Errorf("platform config sets yba_otel_collector with the collector disabled:\n%s", conf)
	}
}
