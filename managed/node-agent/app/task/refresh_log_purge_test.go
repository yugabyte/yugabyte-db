// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"os"
	"os/user"
	"path/filepath"
	"strings"
	"testing"

	pb "node-agent/generated/service"
)

// useTestLogPurgeScriptTemplate points the refresh at the template in this source tree.
func useTestLogPurgeScriptTemplate(t *testing.T) {
	template, err := filepath.Abs(auditTemplatePath)
	if err != nil {
		t.Fatalf("template path: %v", err)
	}
	saved := logPurgeScriptTemplate
	logPurgeScriptTemplate = template
	t.Cleanup(func() { logPurgeScriptTemplate = saved })
}

func newTestRefreshLogPurge(t *testing.T, param *pb.RefreshLogPurgeInput) *RefreshLogPurge {
	currentUser, err := user.Current()
	if err != nil {
		t.Fatalf("current user: %v", err)
	}
	useTestLogPurgeScriptTemplate(t)
	return NewRefreshLogPurgeHandler(param, currentUser.Username)
}

// The refresh runs on nodes that never had a collector, so <yb_home>/otel-collector may not
// exist. A yb_home with a space or a quote must stay one shell argument.
func TestRefreshLogPurgeWritesEnvAndScript(t *testing.T) {
	for _, name := range []string{"yugabyte", "yb home", "o'neil yb"} {
		ybHome := filepath.Join(t.TempDir(), name)
		if err := os.MkdirAll(filepath.Join(ybHome, "bin"), 0755); err != nil {
			t.Fatalf("mkdir: %v", err)
		}
		handler := newTestRefreshLogPurge(t, &pb.RefreshLogPurgeInput{
			YbHomeDir:                 ybHome,
			YcqlAuditLogLevel:         "WARNING",
			YsqlAuditLogRetentionDays: 7,
			YcqlAuditLogRetentionDays: 3,
			YsqlAuditLineStartRegex:   "^[0-9]{4}",
		})

		resp, err := handler.Handle(context.Background())
		if err != nil {
			t.Fatalf("%q: Handle: %v", name, err)
		}
		if resp.GetRefreshLogPurgeOutput() == nil {
			t.Fatalf("%q: want a RefreshLogPurgeOutput, got %v", name, resp)
		}
		env, err := os.ReadFile(filepath.Join(ybHome, "otel-collector", "log_cleanup_env"))
		if err != nil {
			t.Fatalf("%q: read log_cleanup_env: %v", name, err)
		}
		want := "preserve_audit_logs=true\n" +
			"ycql_audit_log_level=WARNING\n" +
			"ysql_audit_log_retention_days=7\n" +
			"ycql_audit_log_retention_days=3\n" +
			"ysql_audit_line_start_regex='^[0-9]{4}'\n"
		if string(env) != want {
			t.Fatalf("%q: log_cleanup_env = %q, want %q", name, env, want)
		}
		script := filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh")
		info, err := os.Stat(script)
		if err != nil {
			t.Fatalf("%q: zip_purge_yb_logs.sh was not written: %v", name, err)
		}
		if info.Mode().Perm() != 0755 {
			t.Fatalf("%q: script mode = %v, want 0755", name, info.Mode().Perm())
		}
		body, err := os.ReadFile(script)
		if err != nil || !strings.Contains(string(body), "YB_HOME_DIR=("+ybHome+")") {
			t.Fatalf("%q: script was not rendered for this yb_home, err=%v", name, err)
		}
	}
}

// A root node agent must not write through a symlink that the yugabyte user plants at the
// script path. The rename replaces the link and leaves its target alone.
func TestRefreshLogPurgeDoesNotFollowScriptSymlink(t *testing.T) {
	ybHome := t.TempDir()
	if err := os.MkdirAll(filepath.Join(ybHome, "bin"), 0755); err != nil {
		t.Fatalf("mkdir: %v", err)
	}
	victim := filepath.Join(t.TempDir(), "victim")
	if err := os.WriteFile(victim, []byte("keep"), 0644); err != nil {
		t.Fatalf("write victim: %v", err)
	}
	script := filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh")
	if err := os.Symlink(victim, script); err != nil {
		t.Fatalf("symlink: %v", err)
	}
	handler := newTestRefreshLogPurge(t, &pb.RefreshLogPurgeInput{YbHomeDir: ybHome})

	if _, err := handler.Handle(context.Background()); err != nil {
		t.Fatalf("Handle: %v", err)
	}
	if got, err := os.ReadFile(victim); err != nil || string(got) != "keep" {
		t.Fatalf("the symlink target changed: %q, err=%v", got, err)
	}
	info, err := os.Lstat(script)
	if err != nil || !info.Mode().IsRegular() {
		t.Fatalf("want a regular script file, got mode %v, err=%v", info.Mode(), err)
	}
}

// mv moves a file into a directory that the target links to, so a link to a directory must not
// turn the refresh into a silent no-op.
func TestRefreshLogPurgeReplacesScriptSymlinkToDir(t *testing.T) {
	ybHome := t.TempDir()
	if err := os.MkdirAll(filepath.Join(ybHome, "bin"), 0755); err != nil {
		t.Fatalf("mkdir: %v", err)
	}
	linkedDir := t.TempDir()
	script := filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh")
	if err := os.Symlink(linkedDir, script); err != nil {
		t.Fatalf("symlink: %v", err)
	}
	handler := newTestRefreshLogPurge(t, &pb.RefreshLogPurgeInput{YbHomeDir: ybHome})

	if _, err := handler.Handle(context.Background()); err != nil {
		t.Fatalf("Handle: %v", err)
	}
	if entries, err := os.ReadDir(linkedDir); err != nil || len(entries) != 0 {
		t.Fatalf("the linked directory changed: %v, err=%v", entries, err)
	}
	info, err := os.Lstat(script)
	if err != nil || !info.Mode().IsRegular() {
		t.Fatalf("want a regular script file, got mode %v, err=%v", info.Mode(), err)
	}
}

func TestRefreshLogPurgeFailsOnScriptDir(t *testing.T) {
	ybHome := t.TempDir()
	script := filepath.Join(ybHome, "bin", "zip_purge_yb_logs.sh")
	if err := os.MkdirAll(script, 0755); err != nil {
		t.Fatalf("mkdir: %v", err)
	}
	handler := newTestRefreshLogPurge(t, &pb.RefreshLogPurgeInput{YbHomeDir: ybHome})

	if _, err := handler.Handle(context.Background()); err == nil {
		t.Fatalf("want an error when the script path is a directory")
	}
	if entries, err := os.ReadDir(script); err != nil || len(entries) != 0 {
		t.Fatalf("want the directory left empty, got %v (err %v)", entries, err)
	}
	if left, _ := filepath.Glob(script + ".*"); len(left) != 0 {
		t.Fatalf("want no temp file left, got %v", left)
	}
}

// The script sets its own default regex before it sources the env, so an empty one must not
// be written there.
func TestRefreshLogPurgeOmitsEmptyLineStartRegex(t *testing.T) {
	ybHome := t.TempDir()
	if err := os.MkdirAll(filepath.Join(ybHome, "bin"), 0755); err != nil {
		t.Fatalf("mkdir: %v", err)
	}
	handler := newTestRefreshLogPurge(t, &pb.RefreshLogPurgeInput{YbHomeDir: ybHome})
	if _, err := handler.Handle(context.Background()); err != nil {
		t.Fatalf("Handle: %v", err)
	}
	env, err := os.ReadFile(filepath.Join(ybHome, "otel-collector", "log_cleanup_env"))
	if err != nil {
		t.Fatalf("read log_cleanup_env: %v", err)
	}
	if strings.Contains(string(env), "ysql_audit_line_start_regex") {
		t.Fatalf("log_cleanup_env = %q, want no regex line", env)
	}
}

func TestRefreshLogPurgeRequiresYbHome(t *testing.T) {
	handler := newTestRefreshLogPurge(t, &pb.RefreshLogPurgeInput{})
	if _, err := handler.Handle(context.Background()); err == nil {
		t.Fatalf("want an error for an empty ybHomeDir")
	}
}
