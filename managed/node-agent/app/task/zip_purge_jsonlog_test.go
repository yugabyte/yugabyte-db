// Copyright (c) YugabyteDB, Inc.

package task

import (
	"crypto/rand"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// Runs the whole purge script on a tserver log dir holding both postgresql-*.log and
// postgresql-*.json files (log_destination=stderr,jsonlog).
func TestPurgeHandlesPostgresJsonlogFiles(t *testing.T) {
	if exec.Command("stat", "-c", "%s", auditTemplatePath).Run() != nil {
		t.Skip("the script needs GNU stat")
	}
	t.Run("default", func(t *testing.T) { runPurgeOnJsonlogDir(t, false, true) })
	// Plain .log files stay under the budget, so only the 24h rule gzips them.
	t.Run("preserve_audit_logs", func(t *testing.T) { runPurgeOnJsonlogDir(t, true, true) })
	// log_destination no longer has jsonlog: a .log without a .json twin is archived whatever
	// its name.
	t.Run("jsonlog_off", func(t *testing.T) { runPurgeOnJsonlogDir(t, false, false) })
}

func runPurgeOnJsonlogDir(t *testing.T, preserveAuditLogs, jsonlogOn bool) {
	raw, err := os.ReadFile(auditTemplatePath)
	if err != nil {
		t.Fatalf("read template: %v", err)
	}
	home := t.TempDir()
	logDir := filepath.Join(home, "tserver", "logs")
	for _, d := range []string{filepath.Join(home, "cores"), filepath.Join(home, "otel-collector"),
		filepath.Join(logDir, "audit", "ysql")} {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
	script := filepath.Join(home, "zip_purge_yb_logs.sh")
	body := strings.Replace(string(raw), "{{ yb_home_dir }}", home, 1)
	if err := os.WriteFile(script, []byte(body), 0o755); err != nil {
		t.Fatal(err)
	}
	env := "ysql_audit_log_retention_days=7\n"
	if preserveAuditLogs {
		env += "preserve_audit_logs=true\n"
	}
	if err := os.WriteFile(filepath.Join(home, "otel-collector", "log_cleanup_env"),
		[]byte(env), 0o644); err != nil {
		t.Fatal(err)
	}

	pgConf := filepath.Join(home, "ysql_pg.conf")
	destination := "log_destination='stderr'\n"
	if jsonlogOn {
		destination = "log_destination='stderr,jsonlog'\n"
	}
	if err := os.WriteFile(pgConf,
		[]byte("#log_destination = 'stderr'\n"+destination), 0o644); err != nil {
		t.Fatal(err)
	}

	now := time.Now()
	write := func(name string, data []byte, age time.Duration) {
		t.Helper()
		p := filepath.Join(logDir, name)
		if err := os.WriteFile(p, data, 0o644); err != nil {
			t.Fatal(err)
		}
		if err := os.Chtimes(p, now.Add(-age), now.Add(-age)); err != nil {
			t.Fatal(err)
		}
	}
	// 600 KB each: three of them exceed the 1 MB budget given with -s 1.
	oldGz := func() []byte {
		b := make([]byte, 600*1024)
		if _, err := rand.Read(b); err != nil {
			t.Fatal(err)
		}
		return b
	}
	day := 24 * time.Hour
	write("postgresql-a.log.gz", oldGz(), 5*day)
	write("postgresql-b.json.gz", oldGz(), 4*day)
	write("postgresql-c.log.gz", oldGz(), 3*day)
	write("postgresql-1.log",
		[]byte("2024-04-19 15:26:08.973 UTC [1] LOG:  AUDIT: SESSION,1,1,READ,SELECT,,,x,<none>\n"),
		2*day)
	write("postgresql-1.json",
		[]byte(`{"timestamp":"2024-04-19 15:26:08.973 UTC","error_severity":"LOG",`+
			`"message":"AUDIT: SESSION,1,1,READ,SELECT,,,x,<none>"}`+"\n"),
		2*day)
	// Written before jsonlog was turned on: no .json twin.
	write("postgresql-0.log",
		[]byte("2024-04-18 15:26:08.973 UTC [1] WARNING:  AUDIT: SESSION,1,1,READ,SELECT,,,w,<none>\n"),
		3*day)
	// log_destination=jsonlog: the syslogger still opens the .log, which gets only stray stderr
	// output.
	write("postgresql-3.log", []byte("stray stderr output\n"), time.Hour)
	write("postgresql-3.json",
		[]byte(`{"timestamp":"2024-04-21 10:00:00.000 UTC","error_severity":"LOG",`+
			`"message":"AUDIT: SESSION,2,1,READ,SELECT,,,y,<none>"}`+"\n"),
		time.Hour)
	// Started by size-based rotation after the latest .log/.json pair (postgresql-3).
	write("postgresql-4.log",
		[]byte("2024-04-21 11:00:00.000 UTC [1] LOG:  AUDIT: SESSION,3,1,READ,SELECT,,,z,<none>\n"),
		2*day)
	write("postgresql-2.log", []byte("current\n"), 0)
	write("postgresql-2.json", []byte("{}\n"), 0)
	// Scratch file left by a failed archive run.
	write("audit/ysql/postgresql-0.audit.json", []byte("{}\n"), 2*day)

	cmd := exec.Command("bash", script, "-s", "1")
	cmd.Env = append(os.Environ(), "USER=yugabyte", "ysql_pg_conf_file="+pgConf)
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("purge run failed: %v\n%s", err, out)
	}

	for name, wantExists := range map[string]bool{
		// Oldest archives of either format go first until the shared budget is met.
		"postgresql-a.log.gz":  false,
		"postgresql-b.json.gz": false,
		"postgresql-c.log.gz":  true,
		"postgresql-0.log":     false,
		"postgresql-0.log.gz":  true,
		"postgresql-1.log":     false,
		"postgresql-1.log.gz":  true,
		"postgresql-1.json":    false,
		"postgresql-1.json.gz": true,
		// .json files get no plain budget: all but the newest are gzipped.
		"postgresql-3.json":    false,
		"postgresql-3.json.gz": true,
		// The newest file of each format may still be open, so it stays plain.
		"postgresql-2.log":  true,
		"postgresql-2.json": true,
		// A .log is archived only without a .json twin, which gets every record when jsonlog
		// is on.
		"audit/ysql/postgresql-0.log.audit.log.gz": true,
		"audit/ysql/postgresql-1.log.audit.log.gz": false,
		"audit/ysql/postgresql-1.audit.json.gz":    true,
		"audit/ysql/postgresql-3.log.audit.log.gz": false,
		"audit/ysql/postgresql-3.audit.json.gz":    true,
		// With jsonlog on, its records are in the .json files that rotated alongside it.
		"audit/ysql/postgresql-4.log.audit.log.gz": !jsonlogOn,
		"audit/ysql/postgresql-0.audit.json":       false,
	} {
		_, err := os.Stat(filepath.Join(logDir, name))
		if exists := err == nil; exists != wantExists {
			t.Errorf("%s: exists=%v, want %v", name, exists, wantExists)
		}
	}
}
