// Copyright (c) YugabyteDB, Inc.

package nodeexporter

import (
	"archive/tar"
	"compress/gzip"
	"context"
	"net"
	"node-agent/app/task/module"
	"os"
	"os/exec"
	"os/user"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"testing"
)

func writeExecutable(t *testing.T, path, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatalf("create directory for %s: %v", path, err)
	}
	if err := os.WriteFile(path, []byte(content), 0o755); err != nil {
		t.Fatalf("write %s: %v", path, err)
	}
}

// writePackage writes a node_exporter tarball laid out like the release one.
func writePackage(t *testing.T, path, dirName string) {
	t.Helper()
	f, err := os.Create(path)
	if err != nil {
		t.Fatalf("create %s: %v", path, err)
	}
	defer f.Close()
	gz := gzip.NewWriter(f)
	tw := tar.NewWriter(gz)
	body := []byte("#!/bin/bash\n")
	hdr := &tar.Header{Name: dirName + "/node_exporter", Mode: 0o755, Size: int64(len(body))}
	if err := tw.WriteHeader(hdr); err != nil {
		t.Fatalf("write tar header: %v", err)
	}
	if _, err := tw.Write(body); err != nil {
		t.Fatalf("write tar body: %v", err)
	}
	if err := tw.Close(); err != nil {
		t.Fatalf("close tar: %v", err)
	}
	if err := gz.Close(); err != nil {
		t.Fatalf("close gzip: %v", err)
	}
}

// renderUnit runs the provisioning script with stand-ins for root-only commands and returns the
// node_exporter arguments from the systemd unit it writes.
func renderUnit(t *testing.T) []string {
	t.Helper()
	bash, err := exec.LookPath("bash")
	if err != nil {
		t.Skip("bash is required to run the rendered script")
	}
	cur, err := user.Current()
	if err != nil {
		t.Fatalf("current user: %v", err)
	}
	dir := t.TempDir()
	pkgDir := filepath.Join(dir, "thirdparty")
	if err := os.MkdirAll(pkgDir, 0o755); err != nil {
		t.Fatalf("create %s: %v", pkgDir, err)
	}
	writePackage(t, filepath.Join(pkgDir, "node_exporter-1.13.1-fips.linux-amd64.tar.gz"),
		"node_exporter-1.13.1-fips.linux-amd64")
	stubDir := filepath.Join(dir, "stubs")
	writeExecutable(t, filepath.Join(stubDir, "su"), "#!/bin/bash\nexec bash -c \"$4\"\n")
	writeExecutable(t, filepath.Join(stubDir, "chown"), "#!/bin/bash\nexit 0\n")
	writeExecutable(t, filepath.Join(stubDir, "systemctl"), "#!/bin/bash\nexit 0\n")
	writeExecutable(t, filepath.Join(stubDir, "uname"), "#!/bin/bash\necho x86_64\n")

	// The script waits for the exporter port to accept connections.
	ln, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatalf("listen: %v", err)
	}
	defer ln.Close()
	port := ln.Addr().(*net.TCPAddr).Port

	userHome := filepath.Join(dir, "userhome")
	values := map[string]any{
		"package_path":       pkgDir,
		"ynp_dir":            filepath.Join(dir, "ynp"),
		"yb_user":            cur.Username,
		"yb_user_home":       userHome,
		"yb_home_dir":        filepath.Join(dir, "home"),
		"node_exporter_port": strconv.Itoa(port),
		"configure_fips":     "False",
	}
	templatePath := filepath.Join("..", "..", "..", "..", "resources", "ynp", "modules",
		"provision", "node_exporter", "templates", "run.j2")
	script, err := module.ResolveTemplateStrict(
		context.Background(), values, templatePath, true /*strictUndefined*/)
	if err != nil {
		t.Fatalf("ResolveTemplateStrict() error = %v", err)
	}
	scriptPath := filepath.Join(dir, "run.sh")
	writeExecutable(t, scriptPath, script)
	cmd := exec.Command(bash, scriptPath)
	cmd.Dir = dir
	cmd.Env = append(os.Environ(),
		"PATH="+stubDir+string(os.PathListSeparator)+os.Getenv("PATH"), "SUDO_ACCESS=false")
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("run.sh failed: %v\n%s", err, out)
	}

	unit, err := os.ReadFile(
		filepath.Join(userHome, ".config", "systemd", "user", "node_exporter.service"))
	if err != nil {
		t.Fatalf("read unit: %v", err)
	}
	for _, line := range strings.Split(string(unit), "\n") {
		if cmdLine, ok := strings.CutPrefix(line, "ExecStart="); ok {
			return strings.Fields(cmdLine)[1:]
		}
	}
	t.Fatalf("unit has no ExecStart:\n%s", unit)
	return nil
}

// node_exporter's vmstat collector exports the /proc/vmstat fields its --collector.vmstat.fields
// regexp matches. The unit must keep node_exporter's default fields and add page reclaim.
func TestRunTemplateVmstatFields(t *testing.T) {
	var pattern string
	found := false
	for _, arg := range renderUnit(t) {
		if v, ok := strings.CutPrefix(arg, "--collector.vmstat.fields="); ok {
			pattern, found = v, true
		}
	}
	if !found {
		t.Fatal("ExecStart has no --collector.vmstat.fields")
	}
	re, err := regexp.Compile(pattern)
	if err != nil {
		t.Fatalf("vmstat fields %q don't compile: %v", pattern, err)
	}
	// node_exporter 1.13.1's default is ^(oom_kill|pgpg|pswp|pg.*fault).*
	exported := []string{
		"oom_kill", "pgpgin", "pgpgout", "pswpin", "pswpout", "pgfault", "pgmajfault",
		"pgsteal_kswapd", "pgsteal_direct", "pgsteal_khugepaged", "pgsteal_anon", "pgsteal_file",
		"pgscan_kswapd", "pgscan_direct", "pgscan_khugepaged", "pgscan_direct_throttle",
		"pgscan_anon", "pgscan_file",
	}
	for _, f := range exported {
		if !re.MatchString(f) {
			t.Errorf("vmstat fields %q don't match %s", pattern, f)
		}
	}
	for _, f := range []string{
		"nr_free_pages", "pgalloc_normal", "pgfree", "pgrefill", "workingset_refault_file",
		"thp_fault_alloc",
	} {
		if re.MatchString(f) {
			t.Errorf("vmstat fields %q match %s, which node_exporter doesn't export by default", pattern, f)
		}
	}
}
