// Copyright (c) YugabyteDB, Inc.

package module

import (
	"context"
	"os"
	"os/exec"
	"os/user"
	"path/filepath"
	"slices"
	"strconv"
	"strings"
	"syscall"
	"testing"
	"time"
)

func writeTestTemplate(t *testing.T, content string) string {
	testFile, err := os.CreateTemp("/tmp", "*test.j2")
	if err != nil {
		t.Fatalf("Failed to create temp directory: %v", err)
	}
	defer testFile.Close()
	err = os.WriteFile(testFile.Name(), []byte(content), 0644)
	if err != nil {
		t.Fatalf("Failed to write to temp file: %v", err)
	}
	return testFile.Name()
}

func TestServerTemplate(t *testing.T) {
	gflags := map[string]string{
		"key1": "value1",
		"key2": "value2",
		"key3": "value3",
	}
	gflagsContext := map[string]any{
		"gflags": gflags,
	}
	projectDir := os.Getenv("PROJECT_DIR")
	templatePath := filepath.Join(projectDir, "resources/templates/server/yb-server-gflags.j2")
	output, err := ResolveTemplate(
		context.TODO(),
		gflagsContext,
		templatePath,
	)
	if err != nil {
		t.Fatalf("Failed to copy file: %v", err)
	}
	t.Logf("Output: %s", output)
}

func TestCleanCoresTemplate(t *testing.T) {
	projectDir := os.Getenv("PROJECT_DIR")
	if projectDir == "" {
		t.Fatal("PROJECT_DIR is not set")
	}
	templatePath := filepath.Join(projectDir, "resources/templates/server/clean_cores.sh.j2")

	tests := []struct {
		name          string
		values        map[string]any
		wantLine      string
		wantErrSubstr string
	}{
		{
			name: "uses provided num_cores_to_keep",
			values: map[string]any{
				"num_cores_to_keep": 10,
				"yb_home_dir":       "/home/yugabyte",
				"yb_cores_dir":      "/home/yugabyte/cores",
			},
			wantLine: "num_cores_to_keep=10",
		},
		{
			name: "defaults num_cores_to_keep to 5",
			values: map[string]any{
				"yb_home_dir":  "/home/yugabyte",
				"yb_cores_dir": "/home/yugabyte/cores",
			},
			wantLine: "num_cores_to_keep=5",
		},
		{
			name: "fails when required vars are missing",
			values: map[string]any{
				"num_cores_to_keep": 5,
			},
			wantErrSubstr: "yb_home_dir",
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			output, err := ResolveTemplateStrict(
				context.TODO(),
				tc.values,
				templatePath,
				true, /*strictUndefined*/
			)
			if tc.wantErrSubstr != "" {
				if err == nil {
					t.Fatalf(
						"expected error containing %q, got output:\n%s",
						tc.wantErrSubstr,
						output,
					)
				}
				if !strings.Contains(err.Error(), tc.wantErrSubstr) {
					t.Fatalf("expected error containing %q, got: %v", tc.wantErrSubstr, err)
				}
				return
			}
			if err != nil {
				t.Fatalf("ResolveTemplateStrict failed: %v", err)
			}
			if !strings.Contains(output, tc.wantLine) {
				t.Fatalf("Expected %q in output:\n%s", tc.wantLine, output)
			}
			if !strings.Contains(
				output,
				`if [[ -z "${num_cores_to_keep}" || ! "${num_cores_to_keep}" =~ ^[0-9]+$ ]]; then`,
			) {
				t.Fatalf("Expected num_cores_to_keep validation in output:\n%s", output)
			}
			if strings.Contains(output, "yb_num_clean_cores_to_keep") {
				t.Fatalf("Output still references obsolete template variable")
			}
		})
	}
}

func TestCleanCoresScript(t *testing.T) {
	if err := exec.Command("find", "/", "-maxdepth", "0", "-printf", "").Run(); err != nil {
		t.Skip("Script requires GNU find with -printf")
	}
	projectDir := os.Getenv("PROJECT_DIR")
	if projectDir == "" {
		t.Fatal("PROJECT_DIR is not set")
	}
	templatePath := filepath.Join(projectDir, "resources/templates/server/clean_cores.sh.j2")
	coresDir := t.TempDir()
	output, err := ResolveTemplateStrict(
		context.TODO(),
		map[string]any{
			"num_cores_to_keep": 2,
			"yb_home_dir":       "/home/yugabyte",
			"yb_cores_dir":      coresDir,
		},
		templatePath,
		true, /*strictUndefined*/
	)
	if err != nil {
		t.Fatalf("ResolveTemplateStrict failed: %v", err)
	}
	script := filepath.Join(t.TempDir(), "clean_cores.sh")
	if err := os.WriteFile(script, []byte(output), 0755); err != nil {
		t.Fatalf("Failed to write script: %v", err)
	}
	// Oldest first. The kernel appends " (deleted)" to the executable path when the
	// crashed binary was replaced on disk.
	cores := []string{
		"core_1351_1771476246_!usr!sbin!auditd (deleted)",
		"core_99_*",
		"core_1",
		"core_2",
		"core_3",
	}
	now := time.Now()
	for i, name := range cores {
		path := filepath.Join(coresDir, name)
		if err := os.WriteFile(path, nil, 0644); err != nil {
			t.Fatalf("Failed to create %s: %v", name, err)
		}
		mtime := now.Add(time.Duration(i-len(cores)) * time.Hour)
		if err := os.Chtimes(path, mtime, mtime); err != nil {
			t.Fatalf("Failed to set mtime on %s: %v", name, err)
		}
	}
	cmd := exec.Command("bash", script)
	cmd.Env = []string{"PATH=/usr/bin:/bin", "USER=yugabyte"}
	if out, err := cmd.CombinedOutput(); err != nil {
		t.Fatalf("Script failed: %v\n%s", err, out)
	}
	entries, err := os.ReadDir(coresDir)
	if err != nil {
		t.Fatalf("Failed to read cores dir: %v", err)
	}
	var remaining []string
	for _, e := range entries {
		remaining = append(remaining, e.Name())
	}
	if want := []string{"core_2", "core_3"}; !slices.Equal(remaining, want) {
		t.Fatalf("Expected remaining cores %v, got %v", want, remaining)
	}
}

func TestClockSyncTemplate(t *testing.T) {
	projectDir := os.Getenv("PROJECT_DIR")
	if projectDir == "" {
		t.Fatal("PROJECT_DIR is not set")
	}
	templatePath := filepath.Join(projectDir, "resources/templates/server/clock-sync.sh.j2")

	tests := []struct {
		name     string
		values   map[string]any
		wantLine string
	}{
		{
			name: "uses provided clock skew knobs",
			values: map[string]any{
				"is_acceptable_clock_skew_wait_enabled": false,
				"acceptable_clock_skew_sec":             1.5,
				"acceptable_clock_skew_max_tries":       60,
				"mount_paths":                           "/mnt/d0",
			},
			wantLine: `is_acceptable_clock_skew_wait_enabled="False"`,
		},
		{
			name: "defaults when knobs are unset",
			values: map[string]any{
				"mount_paths": "/mnt/d0",
			},
			wantLine: `is_acceptable_clock_skew_wait_enabled="True"`,
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			output, err := ResolveTemplate(
				context.TODO(),
				tc.values,
				templatePath,
			)
			if err != nil {
				t.Fatalf("ResolveTemplate failed: %v", err)
			}
			if !strings.Contains(output, tc.wantLine) {
				t.Fatalf("Expected %q in output:\n%s", tc.wantLine, output)
			}
			if tc.name == "uses provided clock skew knobs" {
				if !strings.Contains(output, `acceptable_clock_skew_sec="1.5"`) {
					t.Fatalf("Expected acceptable_clock_skew_sec=1.5 in output:\n%s", output)
				}
				if !strings.Contains(output, `max_tries="60"`) {
					t.Fatalf("Expected max_tries=60 in output:\n%s", output)
				}
			}
		})
	}
}

func TestChronyTemplate(t *testing.T) {
	templatePath := filepath.Join(
		os.Getenv("PROJECT_DIR"), "resources/ynp/modules/provision/chrony/templates/run.j2")
	const ntsRm = "rm -f /etc/chrony/sources.d/ubuntu-ntp-pools.sources"
	tests := []struct {
		name      string
		values    map[string]any
		wantRm    bool
		wantWrite string
	}{
		{"custom servers", map[string]any{"chrony_servers": "10.0.0.1", "is_cloud": "False"},
			true, "server 10.0.0.1 prefer iburst minpoll 4 maxpoll 4' \"${CHRONY_CONF}\""},
		{"aws", map[string]any{"chrony_servers": "", "is_cloud": "True", "cloud_type": "aws"},
			true, "server 169.254.169.123 prefer iburst minpoll 4 maxpoll 4' \"${CHRONY_CONF}\""},
		{"onprem no servers", map[string]any{"chrony_servers": "", "is_cloud": "False"},
			false, "systemctl restart chronyd"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			output, err := ResolveTemplate(context.TODO(), tc.values, templatePath)
			if err != nil {
				t.Fatalf("ResolveTemplate failed: %v", err)
			}
			if !strings.Contains(output, tc.wantWrite) {
				t.Fatalf("Expected %q in output:\n%s", tc.wantWrite, output)
			}
			// sed/grep take the file after a quoted arg, echo after >>.
			for _, old := range []string{"' /etc/chrony.conf", ">> /etc/chrony.conf"} {
				if strings.Contains(output, old) {
					t.Fatalf(
						"Expected writes to go through CHRONY_CONF, found %q:\n%s",
						old,
						output,
					)
				}
			}
			if strings.Contains(output, ntsRm) != tc.wantRm {
				t.Fatalf("Expected NTS pool removal=%v in output:\n%s", tc.wantRm, output)
			}
			if strings.Contains(output, "exit 1") != tc.wantRm {
				t.Fatalf("Expected chrony.conf check only when it is edited:\n%s", output)
			}
		})
	}
}

func TestCollectMetricsWrapperTemplate(t *testing.T) {
	projectDir := os.Getenv("PROJECT_DIR")
	if projectDir == "" {
		t.Fatal("PROJECT_DIR is not set")
	}
	templatePath := filepath.Join(
		projectDir,
		"resources/templates/server/collect_metrics_wrapper.sh.j2",
	)

	tests := []struct {
		name     string
		values   map[string]any
		wantLine string
	}{
		{
			name: "uses provided yb_metrics_dir",
			values: map[string]any{
				"yb_home_dir":    "/home/yugabyte",
				"yb_metrics_dir": "/tmp/yugabyte/metrics",
			},
			wantLine: "filename=(/tmp/yugabyte/metrics/node_metrics.prom)",
		},
		{
			name: "defaults yb_metrics_dir to yb_home_dir/metrics",
			values: map[string]any{
				"yb_home_dir": "/home/yugabyte",
			},
			wantLine: "filename=(/home/yugabyte/metrics/node_metrics.prom)",
		},
	}

	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			output, err := ResolveTemplateStrict(
				context.TODO(),
				tc.values,
				templatePath,
				true, /*strictUndefined*/
			)
			if err != nil {
				t.Fatalf("ResolveTemplateStrict failed: %v", err)
			}
			if !strings.Contains(output, tc.wantLine) {
				t.Fatalf("Expected %q in output:\n%s", tc.wantLine, output)
			}
			if strings.Contains(output, "filename=({{ yb_home_dir }}/metrics/node_metrics.prom)") {
				t.Fatalf("Output still hardcodes yb_home_dir/metrics")
			}
		})
	}
}

// Renders yb-server-exec.sh.j2 with an empty context, as YNP does, and returns the script's path.
func writeServerExecScript(t *testing.T) string {
	t.Helper()
	projectDir := os.Getenv("PROJECT_DIR")
	if projectDir == "" {
		t.Fatal("PROJECT_DIR is not set")
	}
	templatePath := filepath.Join(projectDir, "resources/templates/server/yb-server-exec.sh.j2")
	output, err := ResolveTemplateStrict(
		context.TODO(), map[string]any{}, templatePath, true /*strictUndefined*/)
	if err != nil {
		t.Fatalf("ResolveTemplateStrict failed: %v", err)
	}
	script := filepath.Join(t.TempDir(), "yb-server-exec.sh")
	if err := os.WriteFile(script, []byte(output), 0755); err != nil {
		t.Fatalf("Failed to write script: %v", err)
	}
	return script
}

// Writes a fake uname that reports the given kernel release and returns its directory.
func fakeUnameDir(t *testing.T, kernel string) string {
	t.Helper()
	binDir := t.TempDir()
	fakeUname := "#!/bin/sh\necho '" + kernel + "'\n"
	if err := os.WriteFile(filepath.Join(binDir, "uname"), []byte(fakeUname), 0755); err != nil {
		t.Fatalf("Failed to write fake uname: %v", err)
	}
	return binDir
}

func TestServerExecTemplate(t *testing.T) {
	script := writeServerExecScript(t)

	const unset = "<unset>"
	tests := []struct {
		name     string
		kernel   string
		existing string
		want     string
	}{
		{"el9 kernel", "5.14.0-503.el9.x86_64", "", "glibc.pthread.rseq=0"},
		{"ubuntu 22.04 kernel", "5.15.0-91-generic", "", "glibc.pthread.rseq=0"},
		{
			"appends to existing tunables",
			"5.14.0-503.el9.x86_64",
			"glibc.malloc.tcache_count=0",
			"glibc.malloc.tcache_count=0:glibc.pthread.rseq=0",
		},
		{"keeps explicit rseq=1", "5.14.0-503.el9.x86_64", "glibc.pthread.rseq=1",
			"glibc.pthread.rseq=1"},
		{"keeps explicit rseq=0", "5.14.0-503.el9.x86_64", "glibc.pthread.rseq=0",
			"glibc.pthread.rseq=0"},
		{"6.18 is unaffected", "6.18.9", "", "glibc.pthread.rseq=0"},
		{"6.19.0 is affected", "6.19.0", "", unset},
		{"6.19 with suffix is affected", "6.19.5-200.fc44.x86_64", "", unset},
		{"affected kernel keeps existing", "6.19.0", "glibc.malloc.tcache_count=0",
			"glibc.malloc.tcache_count=0"},
		{"7.0.0 is affected", "7.0.0", "", unset},
		{"7.0.13 is affected", "7.0.13-generic", "", unset},
		{"7.0 without patch is affected", "7.0", "", unset},
		{"7.0.14 is fixed", "7.0.14", "", "glibc.pthread.rseq=0"},
		{"7.1.0 is fixed", "7.1.0", "", "glibc.pthread.rseq=0"},
		{"unparseable release", "weird", "", "glibc.pthread.rseq=0"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			// Fake uname first on PATH to control the kernel release.
			binDir := fakeUnameDir(t, tc.kernel)
			cmd := exec.Command(
				script, "bash", "-c", `echo "${GLIBC_TUNABLES-`+unset+`}"`)
			cmd.Env = []string{"PATH=" + binDir + ":/usr/bin:/bin"}
			if tc.existing != "" {
				cmd.Env = append(cmd.Env, "GLIBC_TUNABLES="+tc.existing)
			}
			out, err := cmd.CombinedOutput()
			if err != nil {
				t.Fatalf("Script failed: %v\n%s", err, out)
			}
			if got := strings.TrimSpace(string(out)); got != tc.want {
				t.Fatalf("Kernel %s: expected GLIBC_TUNABLES=%q, got %q", tc.kernel, tc.want, got)
			}
		})
	}
}

// The tserver gets glibc.pthread.rseq=0 only from a DB release that keeps YSQL processes on
// per-thread TCMalloc caches (yugabyte/yugabyte-db#40365), which lists the gflag
// ysql_tcmalloc_per_cpu_caches in tserver_flags.xml. yb-master always gets it.
func TestServerExecTemplateDBRelease(t *testing.T) {
	script := writeServerExecScript(t)
	pathEnv := "PATH=" + fakeUnameDir(t, "5.14.0-503.el9.x86_64") + ":/usr/bin:/bin"
	const unset = "<unset>"
	const printTunables = "#!/bin/sh\necho \"${GLIBC_TUNABLES-" + unset + "}\"\n"
	const newFlags = "<AllFlags><flag><name>ysql_tcmalloc_per_cpu_caches</name></flag></AllFlags>\n"
	const oldFlags = "<AllFlags><flag><name>ysql_enable_auth</name></flag></AllFlags>\n"

	// Lays out a release under yb-software/ and links its top-level entries into the master and
	// tserver homes, as InstallSoftwareHandler.setupSymlinks does. flagsXML "" means no
	// tserver_flags.xml.
	makeHome := func(t *testing.T, flagsXML string) string {
		t.Helper()
		home := t.TempDir()
		release := filepath.Join(home, "yb-software", "yugabyte-release")
		if err := os.MkdirAll(filepath.Join(release, "bin"), 0755); err != nil {
			t.Fatal(err)
		}
		for _, name := range []string{"yb-master", "yb-tserver"} {
			if err := os.WriteFile(
				filepath.Join(release, "bin", name), []byte(printTunables), 0755); err != nil {
				t.Fatal(err)
			}
		}
		if flagsXML != "" {
			if err := os.WriteFile(
				filepath.Join(release, "tserver_flags.xml"), []byte(flagsXML), 0644); err != nil {
				t.Fatal(err)
			}
		}
		entries, err := os.ReadDir(release)
		if err != nil {
			t.Fatal(err)
		}
		for _, proc := range []string{"master", "tserver"} {
			if err := os.MkdirAll(filepath.Join(home, proc), 0755); err != nil {
				t.Fatal(err)
			}
			for _, e := range entries {
				if err := os.Symlink(
					filepath.Join(release, e.Name()), filepath.Join(home, proc, e.Name())); err != nil {
					t.Fatal(err)
				}
			}
		}
		// Stands in for yb-tserver-cgroup-exec.sh, which the unit puts before the tserver.
		wrapper := filepath.Join(home, "bin", "yb-tserver-cgroup-exec.sh")
		if err := os.MkdirAll(filepath.Dir(wrapper), 0755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(wrapper, []byte("#!/bin/sh\nexec \"$@\"\n"), 0755); err != nil {
			t.Fatal(err)
		}
		return home
	}

	tests := []struct {
		name     string
		flagsXML string
		args     []string
		existing string
		want     string
	}{
		{"tserver from a new release", newFlags, []string{"tserver/bin/yb-tserver"}, "",
			"glibc.pthread.rseq=0"},
		{"tserver from an old release", oldFlags, []string{"tserver/bin/yb-tserver"}, "", unset},
		{"tserver without tserver_flags.xml", "", []string{"tserver/bin/yb-tserver"}, "", unset},
		{"tserver behind the cgroup wrapper, new release", newFlags,
			[]string{"bin/yb-tserver-cgroup-exec.sh", "tserver/bin/yb-tserver"}, "",
			"glibc.pthread.rseq=0"},
		{"tserver behind the cgroup wrapper, old release", oldFlags,
			[]string{"bin/yb-tserver-cgroup-exec.sh", "tserver/bin/yb-tserver"}, "", unset},
		{"tserver from an old release keeps other tunables", oldFlags,
			[]string{"tserver/bin/yb-tserver"}, "glibc.malloc.tcache_count=0",
			"glibc.malloc.tcache_count=0"},
		{"tserver from a new release appends to other tunables", newFlags,
			[]string{"tserver/bin/yb-tserver"}, "glibc.malloc.tcache_count=0",
			"glibc.malloc.tcache_count=0:glibc.pthread.rseq=0"},
		{"tserver from an old release keeps explicit rseq=0", oldFlags,
			[]string{"tserver/bin/yb-tserver"}, "glibc.pthread.rseq=0", "glibc.pthread.rseq=0"},
		{"master from an old release", oldFlags, []string{"master/bin/yb-master"}, "",
			"glibc.pthread.rseq=0"},
		{"master without tserver_flags.xml", "", []string{"master/bin/yb-master"}, "",
			"glibc.pthread.rseq=0"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			home := makeHome(t, tc.flagsXML)
			args := make([]string, len(tc.args))
			for i, a := range tc.args {
				args[i] = filepath.Join(home, a)
			}
			args = append(args, "--flagfile", filepath.Join(home, "tserver/conf/server.conf"))
			cmd := exec.Command(script, args...)
			cmd.Env = []string{pathEnv}
			if tc.existing != "" {
				cmd.Env = append(cmd.Env, "GLIBC_TUNABLES="+tc.existing)
			}
			out, err := cmd.CombinedOutput()
			if err != nil {
				t.Fatalf("Script failed: %v\n%s", err, out)
			}
			if got := strings.TrimSpace(string(out)); got != tc.want {
				t.Fatalf("Expected GLIBC_TUNABLES=%q, got %q", tc.want, got)
			}
		})
	}
}

func TestSplitString(t *testing.T) {
	values := map[string]any{
		"servers": "s1,s2,s3",
	}
	content := "servers is {{ servers | split_string }}"
	filename := writeTestTemplate(t, content)
	defer os.Remove(filename)
	output, err := ResolveTemplate(
		context.TODO(),
		values,
		filename,
	)
	if err != nil {
		t.Fatalf("Failed to copy file: %v", err)
	}
	expectedOutput := "servers is ['s1', 's2', 's3']"
	if output != expectedOutput {
		t.Fatalf("Unexpected output: %s, found %s", expectedOutput, output)
	}
	t.Logf("Output: %s", output)
}

func TestBase64Encode(t *testing.T) {
	values := map[string]any{
		"value": "/mnt/d0;$(touch /tmp/unsafe)",
	}
	filename := writeTestTemplate(t, "{{ value | base64_encode }}")
	defer os.Remove(filename)
	output, err := ResolveTemplate(context.TODO(), values, filename)
	if err != nil {
		t.Fatalf("Failed to render template: %v", err)
	}
	const expectedOutput = "L21udC9kMDskKHRvdWNoIC90bXAvdW5zYWZlKQ=="
	if output != expectedOutput {
		t.Fatalf("Unexpected output: %s, found %s", expectedOutput, output)
	}
}

func TestCustomBooleanTestFunc(t *testing.T) {
	testValues := []struct {
		Input          map[string]any
		ExpectedOutput string
	}{
		{map[string]any{"input": "true"}, " TRUE "},
		{map[string]any{"input": "false"}, " FALSE "},
		{map[string]any{"input": true}, " TRUE "},
		{map[string]any{"input": false}, " FALSE "},
	}
	content := "{% if input is true %} TRUE {% else %} FALSE {% endif %}"
	filename := writeTestTemplate(t, content)
	defer os.Remove(filename)
	for _, value := range testValues {
		output, err := ResolveTemplate(
			context.TODO(),
			value.Input,
			filename,
		)
		if err != nil {
			t.Fatalf("Failed to copy file: %v", err)
		}
		if output != value.ExpectedOutput {
			t.Fatalf("Unexpected output: %s, found %s", value.ExpectedOutput, output)
		}
		t.Logf("Output: %s", output)
	}
}

func TestConvertBoolString(t *testing.T) {
	testValues := []struct {
		Input          map[string]any
		ExpectedOutput string
	}{
		{map[string]any{"string_flag": "true"}, " TRUE "},
		{map[string]any{"string_flag": "false"}, " FALSE "},
	}
	content := "{% if string_flag | bool %} TRUE {% else %} FALSE {% endif %}"
	filename := writeTestTemplate(t, content)
	defer os.Remove(filename)
	for _, value := range testValues {
		output, err := ResolveTemplate(
			context.TODO(),
			value.Input,
			filename,
		)
		if err != nil {
			t.Fatalf("Failed to copy file: %v", err)
		}
		if output != value.ExpectedOutput {
			t.Fatalf("Unexpected output: %s, found %s", value.ExpectedOutput, output)
		}
		t.Logf("Output: %s", output)
	}
}

// A link at the destination is replaced, not written through; a missing variable fails.
// skipWithoutGNUMv skips tests of InstallFile, whose script needs GNU mv -T (not BSD mv on macOS).
func skipWithoutGNUMv(t *testing.T) {
	if exec.Command("mv", "-T", "--version").Run() != nil {
		t.Skip("InstallFile requires GNU mv with -T")
	}
}

func TestInstallFile(t *testing.T) {
	skipWithoutGNUMv(t)
	dir := t.TempDir()
	tpl, dest, target := filepath.Join(dir, "t.j2"), filepath.Join(dir, "unit"), dir+"/target"
	err := os.WriteFile(tpl, []byte("ExecStart={{ cmd }}\n"), 0644)
	if err != nil || os.Mkdir(target, 0755) != nil || os.Symlink(target, dest) != nil {
		t.Fatal("Could not set up the test")
	}
	ctx, values := context.Background(), map[string]any{"cmd": "run"}
	if err := InstallFile(ctx, values, tpl, dest, 0600, ""); err != nil {
		t.Fatal(err)
	}
	info, err := os.Lstat(dest)
	if data, _ := os.ReadFile(dest); err != nil || !info.Mode().IsRegular() ||
		info.Mode().Perm() != 0600 || string(data) != "ExecStart=run" {
		t.Fatalf("Expected a regular 0600 file holding ExecStart=run at %s, got %v", dest, info)
	}
	if entries, err := os.ReadDir(target); err != nil || len(entries) != 0 {
		t.Fatalf("Expected nothing written through the link, got %v %v", entries, err)
	}
	if InstallFile(ctx, map[string]any{}, tpl, dest, 0600, "") == nil {
		t.Fatal("Expected a missing variable to fail")
	}
	if InstallFile(ctx, values, tpl, target, 0600, "") == nil {
		t.Fatal("Expected a directory at the destination to fail")
	}
}

// As root does for the DB user: the content comes on a pipe the user can read but not reopen.
func TestInstallFileAsAnotherUser(t *testing.T) {
	skipWithoutGNUMv(t)
	if os.Geteuid() != 0 {
		t.Skip("Needs root to run a command as another user")
	}
	nobody, err := user.Lookup("nobody")
	if err != nil {
		t.Skip("No nobody user to install as")
	}
	if _, err := os.Stat(nobody.HomeDir); err != nil {
		t.Skipf("The home of nobody, %s, does not exist", nobody.HomeDir)
	}
	uid, _ := strconv.Atoi(nobody.Uid)
	gid, _ := strconv.Atoi(nobody.Gid)
	dir, err := os.MkdirTemp("", "install-file-") // not t.TempDir(): nobody must reach it
	t.Cleanup(func() { os.RemoveAll(dir) })
	tpl, dest := filepath.Join(t.TempDir(), "t.j2"), filepath.Join(dir, "creds")
	if err != nil || os.Chmod(dir, 0755) != nil || os.Chown(dir, uid, gid) != nil ||
		os.WriteFile(tpl, []byte("ExecStart={{ cmd }}\n"), 0644) != nil {
		t.Fatal("Could not set up the test")
	}
	ctx, values := context.Background(), map[string]any{"cmd": "run"}
	if err := InstallFile(ctx, values, tpl, dest, 0600, "nobody"); err != nil {
		t.Fatal(err)
	}
	info, err := os.Stat(dest)
	if data, _ := os.ReadFile(dest); err != nil || info.Mode().Perm() != 0600 ||
		info.Sys().(*syscall.Stat_t).Uid != uint32(uid) || string(data) != "ExecStart=run" {
		t.Fatalf("Expected a 0600 file of nobody holding ExecStart=run, got %v %q", info, data)
	}
}
