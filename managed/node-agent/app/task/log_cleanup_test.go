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

// bin/log_cleanup.sh is the Kubernetes counterpart of zip_purge_yb_logs.sh: the yb-cleanup
// sidecar runs it in every tserver pod.
const logCleanupScriptPath = "../../../../bin/log_cleanup.sh"

// Copies log_cleanup.sh into a temp home, pointed at that home, and returns the script path and
// the tserver log dir.
func setUpLogCleanup(t *testing.T) (string, string) {
	if exec.Command("stat", "-c", "%s", logCleanupScriptPath).Run() != nil {
		t.Skip("the script needs GNU stat")
	}
	raw, err := os.ReadFile(logCleanupScriptPath)
	if err != nil {
		t.Fatalf("read script: %v", err)
	}
	home := t.TempDir()
	logDir := filepath.Join(home, "tserver", "logs")
	if err := os.MkdirAll(logDir, 0o755); err != nil {
		t.Fatal(err)
	}
	body := string(raw)
	for old, new := range map[string]string{
		`YB_HOME_DIR="/home/yugabyte"`:       `YB_HOME_DIR="` + home + `"`,
		`YB_CORES_DIR="/var/yugabyte/cores"`: `YB_CORES_DIR="` + filepath.Join(home, "cores") + `"`,
	} {
		if !strings.Contains(body, old) {
			t.Fatalf("script no longer sets %s", old)
		}
		body = strings.Replace(body, old, new, 1)
	}
	script := filepath.Join(home, "log_cleanup.sh")
	if err := os.WriteFile(script, []byte(body), 0o755); err != nil {
		t.Fatal(err)
	}
	return script, logDir
}

func runLogCleanup(t *testing.T, script string, preserveAuditLogs bool) {
	cmd := exec.Command("bash", script, "-s", "1")
	cmd.Env = append(os.Environ(), "PRESERVE_AUDIT_LOGS=false")
	if preserveAuditLogs {
		cmd.Env = append(os.Environ(), "PRESERVE_AUDIT_LOGS=true")
	}
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("log_cleanup.sh failed: %v\n%s", err, out)
	}
}

func writeAgedFile(t *testing.T, dir, name string, data []byte, age time.Duration) {
	t.Helper()
	p := filepath.Join(dir, name)
	if err := os.WriteFile(p, data, 0o644); err != nil {
		t.Fatal(err)
	}
	mtime := time.Now().Add(-age)
	if err := os.Chtimes(p, mtime, mtime); err != nil {
		t.Fatal(err)
	}
}

// Random, so gzip can't shrink it.
func randomKB(t *testing.T, kb int) []byte {
	b := make([]byte, kb*1024)
	if _, err := rand.Read(b); err != nil {
		t.Fatal(err)
	}
	return b
}

func assertFiles(t *testing.T, dir string, want map[string]bool) {
	t.Helper()
	for name, wantExists := range want {
		_, err := os.Stat(filepath.Join(dir, name))
		if exists := err == nil; exists != wantExists {
			t.Errorf("%s: exists=%v, want %v", name, exists, wantExists)
		}
	}
}

// A tserver log dir holding both postgresql-*.log and postgresql-*.json files
// (log_destination=stderr,jsonlog).
func TestLogCleanupHandlesPostgresJsonlogFiles(t *testing.T) {
	for _, preserveAuditLogs := range []bool{false, true} {
		name := "default"
		if preserveAuditLogs {
			name = "preserve_audit_logs"
		}
		t.Run(name, func(t *testing.T) {
			script, logDir := setUpLogCleanup(t)
			day := 24 * time.Hour
			// 600 KB each: three of them exceed the 1 MB budget given with -s 1.
			writeAgedFile(t, logDir, "postgresql-a.log.gz", randomKB(t, 600), 5*day)
			writeAgedFile(t, logDir, "postgresql-b.json.gz", randomKB(t, 600), 4*day)
			writeAgedFile(t, logDir, "postgresql-c.log.gz", randomKB(t, 600), 3*day)
			// Gzipping stops once a pattern's plain files total no more than its budget, counted in
			// whole KB, so these are large enough to keep the total above it.
			writeAgedFile(t, logDir, "postgresql-1.log", randomKB(t, 5), 2*time.Hour)
			writeAgedFile(t, logDir, "postgresql-1.json", randomKB(t, 5), 2*time.Hour)
			writeAgedFile(t, logDir, "postgresql-2.json", []byte("{}\n"), time.Hour)
			writeAgedFile(t, logDir, "postgresql-2.log", []byte("current\n"), 0)

			runLogCleanup(t, script, preserveAuditLogs)

			assertFiles(t, logDir, map[string]bool{
				// Oldest archives of either format go first until the shared budget is met.
				"postgresql-a.log.gz":  false,
				"postgresql-b.json.gz": false,
				"postgresql-c.log.gz":  true,
				// With PRESERVE_AUDIT_LOGS, plain .log files stay under their budget for the
				// otel collector to read.
				"postgresql-1.log":    preserveAuditLogs,
				"postgresql-1.log.gz": !preserveAuditLogs,
				// .json files get no plain budget: all but the newest are gzipped.
				"postgresql-1.json":    false,
				"postgresql-1.json.gz": true,
				// The newest file of each format may still be open, so it stays plain.
				"postgresql-2.json": true,
				"postgresql-2.log":  true,
			})
		})
	}
}

// When deleting archives isn't enough, older plain files are deleted, oldest first, but never the
// newest of either format, even when the newest .json is the oldest plain file.
func TestLogCleanupKeepsNewestPlainFileOfEachFormat(t *testing.T) {
	script, logDir := setUpLogCleanup(t)
	writeAgedFile(t, logDir, "postgresql-1.json", randomKB(t, 800), 3*time.Hour)
	writeAgedFile(t, logDir, "postgresql-2.log", randomKB(t, 400), 2*time.Hour)
	writeAgedFile(t, logDir, "postgresql-3.log", randomKB(t, 50), 0)

	// The .log files fit the 500 KB plain budget, so nothing is gzipped and the 1 MB budget is
	// only met by deleting a plain file.
	runLogCleanup(t, script, true)

	assertFiles(t, logDir, map[string]bool{
		"postgresql-1.json": true,
		"postgresql-2.log":  false,
		"postgresql-3.log":  true,
	})
}
