// Copyright (c) YugabyteDB, Inc.

package config

import (
	"os"
	"strings"
	"testing"
	"time"

	"github.com/spf13/pflag"
)

// load parses args, using getenv for DG_* fallbacks.
func load(args []string, getenv func(string) string) (*Config, error) {
	fs := pflag.NewFlagSet("drain-guard", pflag.ContinueOnError)
	f := BindFlags(fs, getenv)
	if err := fs.Parse(args); err != nil {
		return nil, err
	}
	return f.Config()
}

// testRegex is a guarded pod name regex scoped to universe u1's release prefix.
const testRegex = "--guarded-pod-name-regex=^(u1-)?yb-(master|tserver)(-[0-9]+)?-[0-9]+$"

func validArgs() []string {
	return []string{
		"--universe-id=u1", "--cluster=aws-london", testRegex,
		"--master-rpc-addresses=m0:7100", "--master-http-addresses=m0:7000", "--db-hosts=h1:5433,h2",
	}
}

func noEnv(string) string { return "" }

func TestLoadDefaults(t *testing.T) {
	cfg, err := load(validArgs(), noEnv)
	if err != nil {
		t.Fatal(err)
	}
	if hostname, _ := os.Hostname(); cfg.Server != "aws-london/"+hostname {
		t.Errorf("Server = %s", cfg.Server)
	}
	if cfg.LockTTL != 45*time.Second || cfg.ValidationWait != 20*time.Second ||
		cfg.RequestDeadline != 25*time.Second || cfg.CheckTimeout != 40*time.Second ||
		cfg.EvictionSettleTimeout != 7*time.Minute || cfg.UptimeReportLag != 6*time.Second ||
		cfg.HeartbeatTimeout != 15*time.Second {
		t.Errorf(
			"timings = %v %v %v %v",
			cfg.LockTTL,
			cfg.ValidationWait,
			cfg.RequestDeadline,
			cfg.CheckTimeout,
		)
	}
	if len(cfg.DB.Hosts) != 2 || cfg.DB.Name != "yb_drain_guard" || cfg.DB.User != "drain_guard" {
		t.Errorf("DB = %+v", cfg.DB)
	}
	for name, want := range map[string]bool{
		"yb-tserver-0": true, "u1-yb-master-2": true, "yb-tserver-1-0": true,
		"u2-yb-tserver-0": false, "yb-tserver-x": false, "web-0": false,
	} {
		if got := cfg.GuardedPodNameRegex.MatchString(name); got != want {
			t.Errorf("GuardedPodNameRegex(%s) = %v", name, got)
		}
	}
	if cfg.TServerMinAvailable != 1 || cfg.MasterMinAvailable != 1 {
		t.Errorf("min available = %d %d", cfg.TServerMinAvailable, cfg.MasterMinAvailable)
	}
	if cfg.YBAdminCertsDir != "" {
		t.Errorf("YBAdminCertsDir = %q", cfg.YBAdminCertsDir)
	}
}

// The documented --yb-admin-certs-dir and DG_YB_ADMIN_CERTS_DIR both reach the config.
func TestLoadYBAdminCertsDir(t *testing.T) {
	cfg, err := load(append(validArgs(), "--yb-admin-certs-dir=/opt/certs/yb"), noEnv)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.YBAdminCertsDir != "/opt/certs/yb" {
		t.Errorf("flag: YBAdminCertsDir = %q", cfg.YBAdminCertsDir)
	}
	env := map[string]string{"DG_YB_ADMIN_CERTS_DIR": "/from/env"}
	cfg, err = load(validArgs(), func(k string) string { return env[k] })
	if err != nil {
		t.Fatal(err)
	}
	if cfg.YBAdminCertsDir != "/from/env" {
		t.Errorf("env: YBAdminCertsDir = %q", cfg.YBAdminCertsDir)
	}
}

func TestLoadFromEnv(t *testing.T) {
	env := map[string]string{
		"DG_UNIVERSE_ID":           "from-env",
		"DG_LOCK_TTL":              "60s",
		"DG_CHECK_TIMEOUT":         "50s",
		"DG_TSERVER_MIN_AVAILABLE": "4",
		"DG_MASTER_MIN_AVAILABLE":  "2",
	}
	args := validArgs()[1:] // drop --universe-id
	cfg, err := load(args, func(k string) string { return env[k] })
	if err != nil {
		t.Fatal(err)
	}
	if cfg.UniverseID != "from-env" || cfg.LockTTL != time.Minute ||
		cfg.TServerMinAvailable != 4 || cfg.MasterMinAvailable != 2 {
		t.Errorf("UniverseID=%s LockTTL=%v min available=%d %d",
			cfg.UniverseID, cfg.LockTTL, cfg.TServerMinAvailable, cfg.MasterMinAvailable)
	}
}

func TestLoadRejectsBadTimings(t *testing.T) {
	cases := map[string][]string{
		"deadline over cap":          {"--request-deadline=30s"},
		"wait over deadline":         {"--validation-wait=25s"},
		"check outlives the lock":    {"--check-timeout=45s"},
		"settle below lock ttl":      {"--eviction-settle-timeout=30s"},
		"lag past settle timeout":    {"--uptime-report-lag=7m"},
		"lag below metrics interval": {"--uptime-report-lag=5s"},
		"negative tserver min":       {"--tserver-min-available=-1"},
		"bad master min":             {"--master-min-available=two"},
		"bad pod name regex":         {"--guarded-pod-name-regex=yb-("},
		"template without pod":       {"--pod-address-template={service_name}.{namespace}.svc"},
	}
	for name, extra := range cases {
		if _, err := load(append(validArgs(), extra...), noEnv); err == nil {
			t.Errorf("%s: expected an error", name)
		}
	}
}

// A larger lag only hides faster restarts, so anything from the floor up is accepted.
func TestLoadUptimeReportLag(t *testing.T) {
	for _, lag := range []string{"6s", "30s"} {
		cfg, err := load(append(validArgs(), "--uptime-report-lag="+lag), noEnv)
		if err != nil {
			t.Fatalf("%s: %v", lag, err)
		}
		if want, _ := time.ParseDuration(lag); cfg.UptimeReportLag != want {
			t.Errorf("%s: UptimeReportLag = %v", lag, cfg.UptimeReportLag)
		}
	}
}

func TestLoadLocalSocket(t *testing.T) {
	args := []string{
		"--universe-id=u1",
		"--cluster=aws-london",
		testRegex,
		"--master-rpc-addresses=m0:7100",
		"--master-http-addresses=m0:7000",
		"--db-auth=local",
		"--db-local-socket=/tmp/.yb.*:5433/.s.PGSQL.5433",
		"--db-exec-namespace=yb",
	}
	cfg, err := load(args, noEnv)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.DB.LocalSocket != "/tmp/.yb.*:5433/.s.PGSQL.5433" || cfg.DB.ExecNamespace != "yb" {
		t.Errorf("DB = %+v", cfg.DB)
	}
	for name, extra := range map[string][]string{
		"socket directory": {"--db-local-socket=/tmp/.yb.*:5433", "--db-exec-namespace=yb"},
		"shell characters": {"--db-local-socket=/tmp/$(id)/.s.PGSQL.5433", "--db-exec-namespace=yb"},
		"no namespace":     {"--db-local-socket=/tmp/.yb.*:5433/.s.PGSQL.5433"},
	} {
		extra = append(extra, "--db-auth=local")
		if _, err := load(append(validArgs(), extra...), noEnv); err == nil {
			t.Errorf("%s: expected an error", name)
		}
	}
}

func TestLoadRequiresSettings(t *testing.T) {
	_, err := load(nil, noEnv)
	if err == nil {
		t.Fatal("expected an error")
	}
	for _, flag := range []string{"universe-id", "cluster", "master-rpc-addresses", "master-http-addresses", "db-hosts", "guarded-pod-name-regex"} {
		if !strings.Contains(err.Error(), "--"+flag) {
			t.Errorf("error does not mention --%s: %v", flag, err)
		}
	}
}

func TestMasterHTTP(t *testing.T) {
	cfg, err := load(
		[]string{
			"--universe-id=u1",
			"--cluster=c",
			testRegex,
			"--db-hosts=h1",
			"--master-rpc-addresses=m0:7100",
			"--master-http-addresses=m0:7000, [fd00::1]:7000",
		},
		noEnv,
	)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Join(cfg.MasterHTTPAddresses, ",") != "m0:7000,[fd00::1]:7000" {
		t.Errorf("http = %v", cfg.MasterHTTPAddresses)
	}
}

func TestLoadDBAuth(t *testing.T) {
	cfg, err := load(validArgs(), noEnv)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.DB.AuthMethod != DBAuthPassword {
		t.Errorf("default Auth = %s", cfg.DB.AuthMethod)
	}

	cfg, err = load(
		append(validArgs(), "--db-auth=cert", "--db-sslcert=/c.crt", "--db-sslkey=/c.key"),
		noEnv,
	)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.DB.AuthMethod != DBAuthCert || cfg.DB.SSLCert != "/c.crt" || cfg.DB.SSLKey != "/c.key" {
		t.Errorf("DB = %+v", cfg.DB)
	}

	for name, extra := range map[string][]string{
		"cert without verification": {"--db-auth=cert", "--db-sslmode=require"},
		"cert without TLS":          {"--db-auth=cert", "--db-sslmode=disable"},
		"cert with a socket": {
			"--db-auth=cert", "--db-local-socket=/tmp/.yb.*:5433/.s.PGSQL.5433", "--db-exec-namespace=yb",
		},
		"password with a socket": {
			"--db-local-socket=/tmp/.yb.*:5433/.s.PGSQL.5433", "--db-exec-namespace=yb",
		},
		"local without a socket": {"--db-auth=local", "--db-exec-namespace=yb"},
		"unknown method":         {"--db-auth=trust"},
	} {
		if _, err := load(append(validArgs(), extra...), noEnv); err == nil {
			t.Errorf("%s: expected an error", name)
		}
	}
}
