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
