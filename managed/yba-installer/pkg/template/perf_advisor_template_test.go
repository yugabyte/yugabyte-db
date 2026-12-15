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

// renderPerfAdvisorServices renders the Perf Advisor template from the source tree and returns
// each service's contents by name.
func renderPerfAdvisorServices(t *testing.T) map[string]string {
	t.Helper()
	oldVersion := common.Version
	t.Cleanup(func() { common.Version = oldVersion; viper.Reset() })
	common.Version = "2.0.0.0-b1" // normally set by ldflags; installVersionDir needs it
	viper.Set("host", "localhost")

	type db struct{ Host, Name, Password, Port, Username string }
	dirs := struct {
		ConfFileLocation, DataDir, EntropySecurityLocation, MetricExportConfLocation string
		PABin, PALogDir, SystemdFileLocation, YsqlDumpLibPath, YsqlDumpPath          string
		DB                                                                           db
	}{
		DataDir:                 "/data/perf-advisor",
		EntropySecurityLocation: "/conf/entropy.security",
	}
	rendered, err := renderTemplate("../../config/templates/yb-installer-perf-advisor.yml", dirs)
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

func javaOpts(t *testing.T, unit string) string {
	t.Helper()
	for _, line := range strings.Split(unit, "\n") {
		if opts, ok := strings.CutPrefix(strings.TrimSpace(line), `Environment="JAVA_OPTS=`); ok {
			return strings.TrimSuffix(opts, `"`)
		}
	}
	t.Fatalf("no JAVA_OPTS in the unit:\n%s", unit)
	return ""
}

func TestPerfAdvisorEntropySource(t *testing.T) {
	services := renderPerfAdvisorServices(t)
	if got := strings.TrimSpace(services["perfAdvisorEntropySecurity"]); got+"\n" !=
		common.NonBlockingEntropySecurity {
		t.Fatalf("entropy.security = %q, want %q", got, common.NonBlockingEntropySecurity)
	}
	opts := javaOpts(t, services["perfAdvisorService"])
	for _, want := range []string{common.BCNativeJavaOnlyFlag,
		"-Djava.security.properties=/conf/entropy.security"} {
		if !strings.Contains(opts, want) {
			t.Errorf("JAVA_OPTS %q lacks %s", opts, want)
		}
	}
}
