// Copyright (c) YugabyteDB, Inc.

// Package config loads drain-guard settings from flags, falling back to DG_* environment
// variables so the same binary can be configured by a Deployment's env or args.
package config

import (
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"

	"github.com/spf13/pflag"
)

// Kubernetes caps admission webhooks at 30 seconds.
const maxWebhookTimeout = 30 * time.Second

// minUptimeReportLag is the default tserver_heartbeat_metrics_interval_ms (5s) plus 1s of
// rounding. A smaller --uptime-report-lag could take an old tserver process for a restarted
// one and release its lock row while it is still up.
const minUptimeReportLag = 6 * time.Second

// socketFileRE matches a PostgreSQL socket file name, whose suffix is the server's port.
var socketFileRE = regexp.MustCompile(`^\.s\.PGSQL\.[0-9]+$`)

// socketPathRE limits --db-local-socket to an absolute path or glob that is safe to expand
// unquoted in the tserver pod's shell.
var socketPathRE = regexp.MustCompile(`^/[A-Za-z0-9._:*?/-]+$`)

// Config holds the settings for one drain-guard instance, which guards one universe.
type Config struct {
	ListenAddr  string
	TLSCertFile string
	TLSKeyFile  string

	UniverseID string
	// Cluster is this Kubernetes cluster's name, e.g. aws-london. Recorded in the lock row.
	Cluster string
	// Server is <cluster>/<hostname>, tagged on every log line. A pod's hostname is its
	// name.
	Server string

	// GuardedPodNameRegex matches the names of the master and tserver pods to gate.
	GuardedPodNameRegex *regexp.Regexp
	// PodAddressTemplate maps a pod to the host its server is listed by in the master's
	// /api/v1/tablet-servers (a tserver's broadcast host, else its HTTP host) or
	// /api/v1/masters (any of a master's private RPC, broadcast or HTTP hosts), with YBA's
	// placeholders {pod_name}, {service_name}, {namespace} and {cluster_domain}. YBA sets
	// it and ClusterDomain from the zone's KUBE_POD_ADDRESS_TEMPLATE and KUBE_DOMAIN.
	PodAddressTemplate string
	ClusterDomain      string

	// LockTTL is how long a validating or validation_failed row blocks other evictions, and
	// how long a pass answers retries of the same eviction. A validation_passed row blocks
	// other evictions for up to EvictionSettleTimeout instead.
	LockTTL time.Duration
	// ValidationWait is how long a request waits for the safety check before answering
	// "in progress". It must leave room under RequestDeadline.
	ValidationWait time.Duration
	// RequestDeadline bounds one admission request, below the API server's 30s cap.
	RequestDeadline time.Duration
	// CheckTimeout bounds the safety check, which may outlive the request. It is below
	// LockTTL so a result is recorded while the lock is still held.
	CheckTimeout time.Duration
	// EvictionSettleTimeout is how long, at most, an allowed eviction keeps the lock while
	// its server goes down. It should cover the pods' termination grace period plus the
	// master's tserver_unresponsive_timeout_ms.
	EvictionSettleTimeout time.Duration
	// HeartbeatTimeout is the oldest a tserver's last heartbeat can be for it to count as
	// available.
	HeartbeatTimeout time.Duration
	// UptimeReportLag is how much more than its heartbeat age a tserver's reported uptime
	// can be behind the real one: the uptime is sent only with the metrics heartbeat
	// (tserver_heartbeat_metrics_interval_ms, 5s by default) and truncated to whole
	// seconds. Used to detect a restart only before 2026.2, which reports no start time.
	UptimeReportLag  time.Duration
	FollowerLagBound time.Duration
	// TServerMinAvailable and MasterMinAvailable are how many other servers of that type
	// must stay ALIVE when one is taken down; 0 skips the check.
	TServerMinAvailable int
	MasterMinAvailable  int

	YBAdminPath string
	// MasterRPCAddresses are the masters' comma-separated RPC host:port entries.
	MasterRPCAddresses string
	YBAdminCertsDir    string
	// MasterHTTPAddresses are the masters' web server host:port entries.
	MasterHTTPAddresses []string

	DB DBConfig

	// TestPodsFile, when set, reads pods from this JSON file instead of the Kubernetes API.
	// Only a binary built with -tags testpods (make test-build) has the flag that sets it.
	TestPodsFile string
}

// DBConfig holds the YSQL connection settings for the lock table.
type DBConfig struct {
	// Hosts are host:port entries; the driver tries them in order.
	Hosts []string
	// LocalSocket is the YSQL Unix socket file in a tserver pod, a glob such as
	// /tmp/.yb.*:5433/.s.PGSQL.5433. With DBAuthLocal, the lock queries run with ysqlsh in a
	// ready tserver pod of ExecNamespace, through pods/exec, instead of connecting to Hosts.
	LocalSocket   string
	ExecNamespace string
	Name          string
	User          string
	// AuthMethod is DBAuthPassword, DBAuthCert or DBAuthLocal.
	AuthMethod   string
	PasswordFile string
	SSLMode      string
	SSLRootCert  string
	// SSLCert and SSLKey are the client certificate for DBAuthCert, reloaded when the
	// files change.
	SSLCert string
	SSLKey  string
}

// How drain-guard logs in to the lock database.
const (
	// DBAuthPassword sends the password over TLS (or plain TCP) to Hosts.
	DBAuthPassword = "password"
	// DBAuthCert presents SSLCert to Hosts. It needs a "cert" hba rule for the user and a
	// certificate whose CN is the user name.
	DBAuthCert = "cert"
	// DBAuthLocal sends the password over LocalSocket, with ysqlsh in a tserver pod. It
	// needs a "local" hba rule for the user.
	DBAuthLocal = "local"
)

// Flags holds the parsed flag values until Config validates and converts them.
type Flags struct {
	cfg                           Config
	dbHosts                       string
	lockTTL, validationWait       string
	requestDeadline, checkTimeout string
	followerLag, settleTimeout    string
	uptimeReportLag               string
	heartbeatTimeout              string
	tserverMinAvailable           string
	masterMinAvailable            string
	guardedPodNameRegex           string
	masterHTTPAddresses           string
}

// BindFlags registers the drain-guard flags on fs. Each default comes from the matching
// DG_* variable in getenv, so flags override the environment.
func BindFlags(fs *pflag.FlagSet, getenv func(string) string) *Flags {
	f := &Flags{}
	f.bindServerFlags(fs, getenv)
	f.bindDBLockFlags(fs, getenv)
	f.bindLockTimeFlags(fs, getenv)
	f.bindDBClusterFlags(fs, getenv)
	return f
}

func env(getenv func(string) string, name, def string) string {
	if v := getenv("DG_" + strings.ToUpper(name)); v != "" {
		return v
	}
	return def
}

func (f *Flags) bindServerFlags(fs *pflag.FlagSet, getenv func(string) string) {
	fs.StringVar(
		&f.cfg.ListenAddr,
		"listen",
		env(getenv, "LISTEN", ":8443"),
		"HTTPS listen address",
	)
	fs.StringVar(
		&f.cfg.TLSCertFile,
		"tls-cert",
		env(getenv, "TLS_CERT", "/opt/certs/tls.crt"),
		"Webhook server TLS certificate",
	)
	fs.StringVar(
		&f.cfg.TLSKeyFile,
		"tls-key",
		env(getenv, "TLS_KEY", "/opt/certs/tls.key"),
		"Webhook server TLS key",
	)
	f.bindTestFlags(fs, getenv)
}

func (f *Flags) bindDBLockFlags(fs *pflag.FlagSet, getenv func(string) string) {
	fs.StringVar(&f.cfg.DB.LocalSocket, "db-local-socket", env(getenv, "DB_LOCAL_SOCKET", ""),
		"YSQL Unix socket file in a tserver pod, a glob such as /tmp/.yb.*:5433/.s.PGSQL.5433; "+
			"for --db-auth=local, which runs ysqlsh in a tserver pod through pods/exec instead of connecting to --db-hosts")
	fs.StringVar(&f.cfg.DB.ExecNamespace, "db-exec-namespace", env(getenv, "DB_EXEC_NAMESPACE", ""),
		"Namespace of the tserver pods for --db-auth=local")
	fs.StringVar(
		&f.dbHosts,
		"db-hosts",
		env(getenv, "DB_HOSTS", ""),
		"Comma-separated YSQL host:port entries (required unless --db-auth=local)",
	)
	fs.StringVar(
		&f.cfg.DB.Name,
		"db-name",
		env(getenv, "DB_NAME", "yb_drain_guard"),
		"Lock database name",
	)
	fs.StringVar(
		&f.cfg.DB.User,
		"db-user",
		env(getenv, "DB_USER", "drain_guard"),
		"Lock database user",
	)
	fs.StringVar(
		&f.cfg.DB.AuthMethod,
		"db-auth",
		env(getenv, "DB_AUTH", DBAuthPassword),
		"Lock database login: password or cert over --db-hosts, or local (password over --db-local-socket)",
	)
	fs.StringVar(
		&f.cfg.DB.PasswordFile,
		"db-password-file",
		env(getenv, "DB_PASSWORD_FILE", "/opt/drain-guard/db-password"),
		"File holding the database password",
	)
	fs.StringVar(
		&f.cfg.DB.SSLMode,
		"db-sslmode",
		env(getenv, "DB_SSLMODE", "verify-full"),
		"YSQL sslmode",
	)
	fs.StringVar(
		&f.cfg.DB.SSLRootCert,
		"db-sslrootcert",
		env(getenv, "DB_SSLROOTCERT", "/opt/certs/ca.crt"),
		"YSQL root certificate",
	)
	fs.StringVar(
		&f.cfg.DB.SSLCert,
		"db-sslcert",
		env(getenv, "DB_SSLCERT", "/opt/drain-guard/db-client/tls.crt"),
		"YSQL client certificate for --db-auth=cert",
	)
	fs.StringVar(
		&f.cfg.DB.SSLKey,
		"db-sslkey",
		env(getenv, "DB_SSLKEY", "/opt/drain-guard/db-client/tls.key"),
		"YSQL client key for --db-auth=cert",
	)
}

func (f *Flags) bindLockTimeFlags(fs *pflag.FlagSet, getenv func(string) string) {
	fs.StringVar(
		&f.lockTTL,
		"lock-ttl",
		env(getenv, "LOCK_TTL", "45s"),
		"Lock lifetime before a decision is made",
	)
	fs.StringVar(
		&f.checkTimeout,
		"check-timeout",
		env(getenv, "CHECK_TIMEOUT", "40s"),
		"Total timeout for the background safety check",
	)
	fs.StringVar(
		&f.settleTimeout,
		"eviction-settle-timeout",
		env(getenv, "EVICTION_SETTLE_TIMEOUT", "7m"),
		"Longest an allowed eviction keeps the lock while its server goes down",
	)
	fs.StringVar(
		&f.validationWait,
		"validation-wait",
		env(getenv, "VALIDATION_WAIT", "20s"),
		"Time a request waits for the safety check before it is left in the background",
	)
	fs.StringVar(
		&f.requestDeadline,
		"request-deadline",
		env(getenv, "REQUEST_DEADLINE", "25s"),
		"Internal deadline for one admission HTTP request",
	)

}

func (f *Flags) bindDBClusterFlags(fs *pflag.FlagSet, getenv func(string) string) {
	fs.StringVar(&f.heartbeatTimeout, "heartbeat-timeout", env(getenv, "HEARTBEAT_TIMEOUT", "15s"),
		"Oldest a tserver's last heartbeat can be for it to count as available")
	fs.StringVar(&f.uptimeReportLag, "uptime-report-lag", env(getenv, "UPTIME_REPORT_LAG", "6s"),
		"How much more than its heartbeat age a tserver's reported uptime can be behind: "+
			"tserver_heartbeat_metrics_interval_ms plus 1s. Detects restarts before 2026.2")
	fs.StringVar(
		&f.followerLag,
		"follower-lag-bound",
		env(getenv, "FOLLOWER_LAG_BOUND", "1000ms"),
		"Follower lag bound passed to are_nodes_safe_to_take_down",
	)
	fs.StringVar(
		&f.cfg.UniverseID,
		"universe-id",
		env(getenv, "UNIVERSE_ID", ""),
		"universe UUID (required)",
	)
	fs.StringVar(
		&f.cfg.Cluster,
		"cluster",
		env(getenv, "CLUSTER", ""),
		"Name of this Kubernetes cluster (required)",
	)

	// The webhook's matchConditions filter on the same regex from Kubernetes 1.28; older
	// versions send every eviction in the namespace here. The regex also selects the pods for
	// the other-pod-disrupted check and for --db-local-socket. There is no default: a
	// pattern that accepts any release prefix would match another universe's pods in the
	// same namespace, so YBA passes one scoped to this universe's releases.
	fs.StringVar(&f.guardedPodNameRegex, "guarded-pod-name-regex",
		env(getenv, "GUARDED_POD_NAME_REGEX", ""),
		"Regular expression for the names of this universe's master and tserver pods (required), "+
			"e.g. ^(ybu1-us-west1-a-xlkb-)?yb-(master|tserver)(-[0-9]+)?-[0-9]+$")

	fs.StringVar(
		&f.cfg.ClusterDomain,
		"cluster-domain",
		env(getenv, "CLUSTER_DOMAIN", "cluster.local"),
		"Kubernetes cluster DNS domain for {cluster_domain}",
	)
	// The template builds a pod's host, which is matched against the hosts the master's
	// /api/v1/tablet-servers and /api/v1/masters list each server by.
	fs.StringVar(
		&f.cfg.PodAddressTemplate,
		"pod-address-template",
		env(
			getenv,
			"POD_ADDRESS_TEMPLATE",
			"{pod_name}.{service_name}.{namespace}.svc.{cluster_domain}",
		),
		"Host the master lists a pod's server by (a tserver's broadcast or HTTP host; a master's "+
			"RPC, broadcast or HTTP host); placeholders {pod_name}, {service_name}, {namespace}, "+
			"{cluster_domain}",
	)

	fs.StringVar(
		&f.tserverMinAvailable,
		"tserver-min-available",
		env(getenv, "TSERVER_MIN_AVAILABLE", "1"),
		"Tservers, other than the one taken down, that must stay ALIVE; 0 skips the check",
	)
	fs.StringVar(
		&f.masterMinAvailable,
		"master-min-available",
		env(getenv, "MASTER_MIN_AVAILABLE", "1"),
		"Masters, other than the one taken down, that must stay ALIVE; 0 skips the check",
	)
	fs.StringVar(
		&f.cfg.YBAdminPath,
		"yb-admin",
		env(getenv, "YB_ADMIN", "/home/yugabyte/bin/yb-admin"),
		"yb-admin binary",
	)
	fs.StringVar(
		&f.cfg.YBAdminCertsDir,
		"yb-admin-certs-dir",
		env(getenv, "YB_ADMIN_CERTS_DIR", ""),
		"yb-admin --certs_dir_name; empty when node-to-node TLS is off",
	)
	fs.StringVar(
		&f.masterHTTPAddresses,
		"master-http-addresses",
		env(getenv, "MASTER_HTTP_ADDRESSES", ""),
		"Comma-separated master web server host:port entries (required); prefix an entry with "+
			"https:// when the master web server uses TLS",
	)
	fs.StringVar(
		&f.cfg.MasterRPCAddresses,
		"master-rpc-addresses",
		env(getenv, "MASTER_RPC_ADDRESSES", ""),
		"Comma-separated master RPC addresses (required)",
	)

}

// Config validates the parsed flags and returns the configuration.
func (f *Flags) Config() (*Config, error) {
	cfg := &f.cfg
	dbHosts := f.dbHosts

	var errs []error
	required := map[string]string{
		"universe-id":            cfg.UniverseID,
		"cluster":                cfg.Cluster,
		"master-rpc-addresses":   cfg.MasterRPCAddresses,
		"master-http-addresses":  f.masterHTTPAddresses,
		"guarded-pod-name-regex": f.guardedPodNameRegex,
	}
	if cfg.DB.AuthMethod != DBAuthLocal {
		required["db-hosts"] = dbHosts
	} else {
		required["db-local-socket"] = cfg.DB.LocalSocket
		required["db-exec-namespace"] = cfg.DB.ExecNamespace
	}
	if cfg.DB.LocalSocket != "" {
		if !socketPathRE.MatchString(cfg.DB.LocalSocket) ||
			!socketFileRE.MatchString(filepath.Base(cfg.DB.LocalSocket)) {
			errs = append(
				errs,
				fmt.Errorf(
					"--db-local-socket: %q is not an absolute .s.PGSQL.<port> socket path",
					cfg.DB.LocalSocket,
				),
			)
		}
	}
	errs = append(errs, validateDBAuth(cfg.DB)...)
	// TestPodsFile replaces the Kubernetes client, which DBAuthLocal needs to exec into pods.
	// It is always empty in a release build.
	if cfg.TestPodsFile != "" && cfg.DB.AuthMethod == DBAuthLocal {
		errs = append(errs, errors.New(
			"--test-pods-file cannot be used with --db-auth=local, which execs into pods"+
				" through the Kubernetes API"))
	}
	for name, v := range required {
		if strings.TrimSpace(v) == "" {
			errs = append(errs, fmt.Errorf("--%s is required", name))
		}
	}
	hostname, err := os.Hostname()
	if err != nil {
		errs = append(errs, fmt.Errorf("reading the hostname: %w", err))
	}
	cfg.Server = cfg.Cluster + "/" + hostname

	if cfg.GuardedPodNameRegex, err = regexp.Compile(f.guardedPodNameRegex); err != nil {
		errs = append(errs, fmt.Errorf("--guarded-pod-name-regex: %w", err))
	}
	// Without the pod name every pod maps to the same host, and so to one server's UUID.
	if !strings.Contains(cfg.PodAddressTemplate, "{pod_name}") {
		errs = append(errs, errors.New("--pod-address-template must contain {pod_name}"))
	}
	f.parseCSVs()
	errs = append(errs, f.parseDurations()...)
	errs = append(errs, f.parseInts()...)

	if len(errs) > 0 {
		return nil, errors.Join(errs...)
	}

	if cfg.RequestDeadline >= maxWebhookTimeout {
		errs = append(errs, fmt.Errorf("--request-deadline must be below %s", maxWebhookTimeout))
	}
	if cfg.ValidationWait >= cfg.RequestDeadline {
		errs = append(errs, errors.New("--validation-wait must be below --request-deadline"))
	}
	if cfg.CheckTimeout >= cfg.LockTTL {
		errs = append(errs, errors.New("--check-timeout must be below --lock-ttl"))
	}
	if cfg.EvictionSettleTimeout < cfg.LockTTL {
		errs = append(errs, errors.New("--eviction-settle-timeout must not be below --lock-ttl"))
	}
	if cfg.UptimeReportLag < minUptimeReportLag {
		errs = append(
			errs,
			fmt.Errorf("--uptime-report-lag must be at least %s", minUptimeReportLag),
		)
	}
	if cfg.UptimeReportLag >= cfg.EvictionSettleTimeout {
		errs = append(
			errs,
			errors.New("--uptime-report-lag must be below --eviction-settle-timeout"),
		)
	}
	if len(errs) > 0 {
		return nil, errors.Join(errs...)
	}
	return cfg, nil
}

func validateDBAuth(db DBConfig) (errs []error) {
	switch db.AuthMethod {
	case DBAuthPassword, DBAuthLocal:
	case DBAuthCert:
		// pgx sends the certificate only after verifying the server.
		if db.SSLMode != "verify-full" && db.SSLMode != "verify-ca" {
			errs = append(
				errs,
				errors.New("--db-auth=cert needs --db-sslmode=verify-full or verify-ca"),
			)
		}
	default:
		return []error{fmt.Errorf("--db-auth: %q is not password, cert or local", db.AuthMethod)}
	}
	// A socket set alongside a network login would be silently ignored.
	if db.LocalSocket != "" && db.AuthMethod != DBAuthLocal {
		errs = append(
			errs,
			fmt.Errorf("--db-local-socket needs --db-auth=local, not %s", db.AuthMethod),
		)
	}
	return errs
}

func (f *Flags) parseDurations() (errs []error) {
	durations := []struct {
		name string
		raw  string
		dst  *time.Duration
	}{
		{"lock-ttl", f.lockTTL, &f.cfg.LockTTL},
		{"validation-wait", f.validationWait, &f.cfg.ValidationWait},
		{"request-deadline", f.requestDeadline, &f.cfg.RequestDeadline},
		{"check-timeout", f.checkTimeout, &f.cfg.CheckTimeout},
		{"eviction-settle-timeout", f.settleTimeout, &f.cfg.EvictionSettleTimeout},
		{"uptime-report-lag", f.uptimeReportLag, &f.cfg.UptimeReportLag},
		{"heartbeat-timeout", f.heartbeatTimeout, &f.cfg.HeartbeatTimeout},
		{"follower-lag-bound", f.followerLag, &f.cfg.FollowerLagBound},
	}
	for _, d := range durations {
		v, err := time.ParseDuration(d.raw)
		if err != nil || v <= 0 {
			errs = append(errs, fmt.Errorf("--%s: invalid duration %q", d.name, d.raw))
			continue
		}
		*d.dst = v
	}
	return errs
}

func (f *Flags) parseCSVs() {
	csvs := []struct {
		name string
		raw  string
		dst  *[]string
	}{
		{"db-hosts", f.dbHosts, &f.cfg.DB.Hosts},
		{"master-http-addresses", f.masterHTTPAddresses, &f.cfg.MasterHTTPAddresses},
	}
	for _, csv := range csvs {
		*csv.dst = splitList(csv.raw)
	}
}

func (f *Flags) parseInts() (errs []error) {
	counts := []struct {
		name string
		raw  string
		dst  *int
	}{
		{"tserver-min-available", f.tserverMinAvailable, &f.cfg.TServerMinAvailable},
		{"master-min-available", f.masterMinAvailable, &f.cfg.MasterMinAvailable},
	}
	for _, c := range counts {
		if _, err := fmt.Sscan(c.raw, c.dst); err != nil || *c.dst < 0 {
			errs = append(errs, fmt.Errorf("--%s: invalid value %q", c.name, c.raw))
		}
	}
	return errs
}

func splitList(s string) []string {
	var out []string
	for _, v := range strings.Split(s, ",") {
		if v = strings.TrimSpace(v); v != "" {
			out = append(out, v)
		}
	}
	return out
}
