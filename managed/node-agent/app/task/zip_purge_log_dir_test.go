// Copyright (c) YugabyteDB, Inc.

package task

import (
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"testing"
	"time"
)

// A daemon with --log_dir set writes its logs there, not to $YB_HOME/<daemon>/logs, so
// zip_purge_yb_logs.sh must clean the directory named in server.conf (PLAT-24516).

func readPurgeTemplate(t *testing.T) string {
	t.Helper()
	raw, err := os.ReadFile(auditTemplatePath)
	if err != nil {
		t.Fatalf("read template: %v", err)
	}
	return string(raw)
}

func TestResolveLogDir(t *testing.T) {
	fn := regexp.MustCompile(`(?s)\nresolve_log_dir\(\) \{.*?\n\}\n`).
		FindString(readPurgeTemplate(t))
	if fn == "" {
		t.Fatal("could not extract resolve_log_dir from template")
	}
	tests := []struct {
		name string
		conf string // server.conf content; "-" means no file
		want string // relative to home unless absolute
	}{
		{"no server.conf", "-", "tserver/logs/"},
		{"log_dir not set", "--minloglevel=0\n--fs_data_dirs=/mnt/d0\n", "tserver/logs/"},
		{"log_dir set", "--minloglevel=0\n--log_dir=/log/tserver\n", "/log/tserver/"},
		{"trailing slash kept single", "--log_dir=/log/tserver/\n", "/log/tserver/"},
		{"last value wins", "--log_dir=/log/a\n--log_dir=/log/b\n", "/log/b/"},
		{"single dash", "-log_dir=/log/c\n", "/log/c/"},
		{"empty value", "--log_dir=\n", "tserver/logs/"},
		{"only whitespace", "--log_dir=  \n", "tserver/logs/"},
		{"trailing whitespace trimmed", "--log_dir=/log/d  \t\n", "/log/d/"},
		{"CRLF line", "--log_dir=/log/e\r\n", "/log/e/"},
		{"similar flag ignored", "--ysql_log_dir=/x\n--log_dir_extra=/y\n", "tserver/logs/"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			home := t.TempDir()
			if tc.conf != "-" {
				writeServerConf(t, home, "tserver", tc.conf)
			}
			script := "set -euo pipefail\nYB_HOME_DIR=\"$1\"\n" + fn + "resolve_log_dir tserver\n"
			out, err := exec.Command("bash", "-c", script, "bash", home).CombinedOutput()
			if err != nil {
				t.Fatalf("resolve_log_dir failed: %v\n%s", err, out)
			}
			want := tc.want
			if !filepath.IsAbs(want) {
				want = home + "/" + want
			}
			if got := strings.TrimSuffix(string(out), "\n"); got != want {
				t.Errorf("resolve_log_dir = %q, want %q", got, want)
			}
		})
	}
}

func mkdirs(t *testing.T, dirs ...string) {
	t.Helper()
	for _, d := range dirs {
		if err := os.MkdirAll(d, 0o755); err != nil {
			t.Fatal(err)
		}
	}
}

func writeServerConf(t *testing.T, home, daemon, conf string) {
	t.Helper()
	confDir := filepath.Join(home, daemon, "conf")
	mkdirs(t, confDir)
	err := os.WriteFile(filepath.Join(confDir, "server.conf"), []byte(conf), 0o644)
	if err != nil {
		t.Fatal(err)
	}
}

// writeAgedFiles writes names into dir, oldest first, an hour apart and all at least an
// hour old.
func writeAgedFiles(t *testing.T, dir, content string, names []string) {
	t.Helper()
	base := time.Now().Add(-time.Duration(len(names)+1) * time.Hour)
	for i, n := range names {
		p := filepath.Join(dir, n)
		if err := os.WriteFile(p, []byte(content), 0o644); err != nil {
			t.Fatal(err)
		}
		mtime := base.Add(time.Duration(i) * time.Hour)
		if err := os.Chtimes(p, mtime, mtime); err != nil {
			t.Fatal(err)
		}
	}
}

// runPurgeScript renders the template for home and runs it with args. It skips the test
// where the script can't run: it needs GNU stat.
func runPurgeScript(t *testing.T, home string, args ...string) (string, error) {
	t.Helper()
	if err := exec.Command("stat", "-c", "%s", auditTemplatePath).Run(); err != nil {
		t.Skip("the script needs GNU stat")
	}
	script := strings.Replace(readPurgeTemplate(t), "{{ yb_home_dir }}", home, 1)
	scriptPath := filepath.Join(t.TempDir(), "zip_purge_yb_logs.sh")
	if err := os.WriteFile(scriptPath, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	cmd := exec.Command("bash", append([]string{scriptPath}, args...)...)
	cmd.Env = append(os.Environ(), "USER=yugabyte")
	out, err := cmd.CombinedOutput()
	return string(out), err
}

func exists(path string) bool {
	_, err := os.Stat(path)
	return err == nil
}

// The whole script, run against a custom log_dir: the logs there are gzipped and the
// default directory is left alone.
func TestPurgeCleansCustomLogDir(t *testing.T) {
	root := t.TempDir()
	home := filepath.Join(root, "home")
	customDir := filepath.Join(root, "log", "tserver")
	defaultDir := filepath.Join(home, "tserver", "logs")
	mkdirs(t, customDir, defaultDir, filepath.Join(home, "cores"))
	writeServerConf(t, home, "tserver", "--fs_data_dirs=/mnt/d0\n--log_dir="+customDir+"\n")
	// Three INFO logs, oldest first; all but the newest get gzipped.
	names := []string{
		"yb-tserver.host.yugabyte.log.INFO.20261201-000000.1",
		"yb-tserver.host.yugabyte.log.INFO.20261202-000000.2",
		"yb-tserver.host.yugabyte.log.INFO.20261203-000000.3",
	}
	writeAgedFiles(t, customDir, "I1201 log line\n", names)
	writeAgedFiles(t, defaultDir, "I1201 log line\n", names)

	if out, err := runPurgeScript(t, home, "--gzip_only"); err != nil {
		t.Fatalf("script failed: %v\n%s", err, out)
	}

	for i, n := range names {
		gz := i < len(names)-1
		if got := exists(filepath.Join(customDir, n+".gz")); got != gz {
			t.Errorf("%s in log_dir: gzipped = %v, want %v", n, got, gz)
		}
		if !exists(filepath.Join(defaultDir, n)) {
			t.Errorf("%s in the default dir was touched", n)
		}
	}
}

// A master and a tserver that share a log_dir: the master pass must leave the postgres
// logs to the tserver pass, which archives their audit lines before gzipping them.
func TestPurgeSharedLogDirKeepsPostgresAuditLines(t *testing.T) {
	root := t.TempDir()
	home := filepath.Join(root, "home")
	sharedDir := filepath.Join(root, "log")
	mkdirs(t, sharedDir, filepath.Join(home, "cores"), filepath.Join(home, "otel-collector"))
	for _, daemon := range []string{"master", "tserver"} {
		writeServerConf(t, home, daemon, "--log_dir="+sharedDir+"\n")
	}
	err := os.WriteFile(filepath.Join(home, "otel-collector", "log_cleanup_env"),
		[]byte("ysql_audit_log_retention_days=7\n"), 0o644)
	if err != nil {
		t.Fatal(err)
	}
	names := []string{
		"postgresql-2026-12-01_000000.log",
		"postgresql-2026-12-02_000000.log",
		"postgresql-2026-12-03_000000.log",
	}
	audit := `2026-12-01 00:00:00.000 UTC [10011] LOG:  AUDIT: SESSION,1,1,DDL,CREATE TABLE,,,` +
		`"CREATE TABLE t1(id int);",<none>` + "\n"
	writeAgedFiles(t, sharedDir, audit, names)

	if out, err := runPurgeScript(t, home, "--gzip_only"); err != nil {
		t.Fatalf("script failed: %v\n%s", err, out)
	}

	for i, n := range names {
		gz := i < len(names)-1
		if got := exists(filepath.Join(sharedDir, n+".gz")); got != gz {
			t.Errorf("%s: gzipped = %v, want %v", n, got, gz)
		}
		archive := filepath.Join(sharedDir, "audit", "ysql", n+".audit.log.gz")
		if got := exists(archive); got != gz {
			t.Errorf("%s: audit archived = %v, want %v", n, got, gz)
		}
	}
}

var twoTserverLogs = []string{
	"yb-tserver.host.yugabyte.log.INFO.20261201-000000.1",
	"yb-tserver.host.yugabyte.log.INFO.20261202-000000.2",
}

// A log_dir from server.conf is a path, never shell code: the logs in it are cleaned and a
// command substitution in its name does not run.
func TestPurgeLogDirIsNotEvaluated(t *testing.T) {
	root := t.TempDir()
	home := filepath.Join(root, "home")
	marker := filepath.Join(root, "marker")
	logDir := filepath.Join(root, "a$(id>"+marker+")")
	mkdirs(t, logDir, filepath.Join(home, "cores"))
	writeServerConf(t, home, "tserver", "--log_dir="+logDir+"\n")
	writeAgedFiles(t, logDir, "I1201 log line\n", twoTserverLogs)

	out, err := runPurgeScript(t, home, "--gzip_only")
	if err != nil {
		t.Fatalf("script failed: %v\n%s", err, out)
	}
	if exists(marker) {
		t.Errorf("log_dir was run as shell code\n%s", out)
	}
	if !exists(filepath.Join(logDir, twoTserverLogs[0]+".gz")) {
		t.Errorf("the older log in log_dir was not gzipped\n%s", out)
	}
}

// The script splits file lists on whitespace, so it can't clean a log_dir with a space in
// it. It fails the run and names the directory instead of skipping it quietly.
func TestPurgeLogDirWithWhitespaceFailsTheRun(t *testing.T) {
	root := t.TempDir()
	home := filepath.Join(root, "home")
	logDir := filepath.Join(root, "yb logs")
	mkdirs(t, logDir, filepath.Join(home, "cores"))
	writeServerConf(t, home, "tserver", "--log_dir="+logDir+"\n")
	writeAgedFiles(t, logDir, "I1201 log line\n", twoTserverLogs)

	out, err := runPurgeScript(t, home, "--gzip_only")
	if err == nil || !strings.Contains(out, "contains whitespace") {
		t.Errorf("want a failed run naming the whitespace, got err=%v\n%s", err, out)
	}
}

// yb-master starts postgres during a YSQL major upgrade, and its logs land in the master's
// log_dir. With the default layout, the master pass still gzips them.
func TestPurgeCleansMasterPostgresLogs(t *testing.T) {
	root := t.TempDir()
	home := filepath.Join(root, "home")
	masterDir := filepath.Join(home, "master", "logs")
	mkdirs(t, masterDir, filepath.Join(home, "tserver", "logs"), filepath.Join(home, "cores"))
	names := []string{
		"postgresql-2026-12-01_000000.log",
		"postgresql-2026-12-02_000000.log",
		"postgresql-2026-12-03_000000.log",
	}
	writeAgedFiles(t, masterDir, "2026-12-01 00:00:00.000 UTC [1] LOG:  upgrade\n", names)

	if out, err := runPurgeScript(t, home, "--gzip_only"); err != nil {
		t.Fatalf("script failed: %v\n%s", err, out)
	}

	for i, n := range names {
		gz := i < len(names)-1
		if got := exists(filepath.Join(masterDir, n+".gz")); got != gz {
			t.Errorf("%s in master/logs: gzipped = %v, want %v", n, got, gz)
		}
	}
}

// Audit archives written before the tserver's log_dir was changed stay in the default
// directory and are still expired after the retention window.
func TestPurgeKeepsAuditRetentionInDefaultDirAfterLogDirChange(t *testing.T) {
	root := t.TempDir()
	home := filepath.Join(root, "home")
	customDir := filepath.Join(root, "log", "tserver")
	defaultAudit := filepath.Join(home, "tserver", "logs", "audit", "ysql")
	mkdirs(t, customDir, defaultAudit, filepath.Join(home, "cores"),
		filepath.Join(home, "otel-collector"))
	writeServerConf(t, home, "tserver", "--log_dir="+customDir+"\n")
	err := os.WriteFile(filepath.Join(home, "otel-collector", "log_cleanup_env"),
		[]byte("ysql_audit_log_retention_days=7\n"), 0o644)
	if err != nil {
		t.Fatal(err)
	}
	expired := filepath.Join(defaultAudit, "postgresql-2026-11-01_000000.log.audit.log.gz")
	recent := filepath.Join(defaultAudit, "postgresql-2026-12-14_000000.log.audit.log.gz")
	for path, age := range map[string]time.Duration{
		expired: 30 * 24 * time.Hour,
		recent:  24 * time.Hour,
	} {
		if err := os.WriteFile(path, []byte("archive"), 0o644); err != nil {
			t.Fatal(err)
		}
		mtime := time.Now().Add(-age)
		if err := os.Chtimes(path, mtime, mtime); err != nil {
			t.Fatal(err)
		}
	}

	if out, err := runPurgeScript(t, home, "--gzip_only"); err != nil {
		t.Fatalf("script failed: %v\n%s", err, out)
	}

	if exists(expired) {
		t.Errorf("expired archive in the default dir was kept")
	}
	if !exists(recent) {
		t.Errorf("archive inside the retention window was deleted")
	}
}
