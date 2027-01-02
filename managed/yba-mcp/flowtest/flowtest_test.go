/*
 * Copyright (c) YugabyteDB, Inc.
 */

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/classes"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/runner"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/server"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

const testTask = "0e5c3b4e-1111-2222-3333-444455556666"

func testManifest() *manifest.Manifest {
	leaf := func(p string, flags ...string) manifest.Command {
		c := manifest.Command{Path: strings.Fields(p), Leaf: true}
		for _, f := range flags {
			c.Flags = append(c.Flags, manifest.Flag{Name: f, Type: "string"})
		}
		return c
	}
	return &manifest.Manifest{GlobalFlags: []manifest.Flag{{Name: "host"}},
		Commands: []manifest.Command{
			{Path: []string{}},
			{Path: []string{"storage-config"}},
			leaf("storage-config list", "name"),
			{Path: []string{"storage-config", "nfs"}},
			leaf("storage-config nfs create", "name", "backup-location"),
			{Path: []string{"backup"}},
			leaf("backup create", "universe-name", "storage-config-name", "table-type"),
			{Path: []string{"task"}},
			leaf("task describe", "uuid"),
		}}
}

// fakeCLI is a yba CLI that answers by command and writes each argv to dir/argv. Task
// describe says Running for the first polls, then status.
func fakeCLI(dir string, runningPolls int, status string) string {
	return `echo "$*" >> ` + dir + `/argv
case "$1 $2" in
"storage-config list") echo '[{"configName":"nfs1","configUUID":"u-1"}]' ;;
"storage-config nfs") echo '{"configName":"nfs1"}' ;;
"backup create") echo '{"taskUUID":"` + testTask + `"}' ;;
"task describe")
  n=$(cat ` + dir + `/polls 2>/dev/null || echo 0); n=$((n+1)); echo $n > ` + dir + `/polls
  if [ $n -le ` + strconv.Itoa(runningPolls) + ` ]; then s=Running; else s=` + status + `; fi
  echo "{\"status\":\"$s\",\"percent\":50,\"title\":\"Create Backup\"}" ;;
esac`
}

// session starts the server in process, as main.go does over stdio, with the fake CLI.
func session(t *testing.T, script string, conf *Confirmer) *mcp.ClientSession {
	t.Helper()
	dir := t.TempDir()
	cli := filepath.Join(dir, "yba")
	if err := os.WriteFile(cli, []byte("#!/bin/sh\n"+script+"\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	cfg := filepath.Join(dir, "cfg.yaml")
	if err := os.WriteFile(cfg, []byte("host: http://h:9000\napitoken: tok\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	reg := targets.Registry{Path: filepath.Join(dir, "targets.yaml")}
	if err := reg.Add("local", cfg); err != nil {
		t.Fatal(err)
	}
	cf, err := classes.Load()
	if err != nil {
		t.Fatal(err)
	}
	r := runner.New(cli, false, 5*time.Second, 1<<20, 2)
	s := server.New("test", testManifest(), cf, reg, r, t.TempDir(), 8000)
	s.AllowWrites = true
	ct, st := mcp.NewInMemoryTransports()
	ctx := context.Background()
	if _, err := s.MCP().Connect(ctx, st, nil); err != nil {
		t.Fatal(err)
	}
	cs, err := mcp.NewClient(&mcp.Implementation{Name: "test", Version: "0"},
		conf.Options()).Connect(ctx, ct, nil)
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { cs.Close() })
	return cs
}

// runSteps parses a flow and runs it on a fresh session with the fake CLI script.
func runSteps(t *testing.T, script, flowYAML string) (*Runner, string, error) {
	t.Helper()
	p := filepath.Join(t.TempDir(), "flow.yaml")
	if err := os.WriteFile(p, []byte(flowYAML), 0o600); err != nil {
		t.Fatal(err)
	}
	f, err := LoadFlow(p)
	if err != nil {
		t.Fatal(err)
	}
	vals, err := Values(f, "", "local", nil)
	if err != nil {
		t.Fatal(err)
	}
	if miss := Missing(f.Steps, vals); len(miss) > 0 {
		t.Fatalf("missing %v", miss)
	}
	conf := &Confirmer{}
	var log, tr bytes.Buffer
	r := &Runner{Session: session(t, script, conf), Confirm: conf, Values: vals, Log: &log,
		Transcript: &tr, CallTimeout: 10 * time.Second}
	err = r.Run(context.Background(), f.Steps)
	return r, tr.String(), err
}

func argv(t *testing.T, dir string) string {
	t.Helper()
	b, _ := os.ReadFile(filepath.Join(dir, "argv"))
	return string(b)
}

func TestReadStep(t *testing.T) {
	dir := t.TempDir()
	r, tr, err := runSteps(t, fakeCLI(dir, 0, "Success"), `
name: read
steps:
  - name: list
    tool: yba_run_read
    args: {target: "${TARGET}", command: [storage-config, list], flags: {name: nfs1}}
    expect: {contains: ['"configName": "nfs1"']}
    save: {CFG_UUID: 0.configUUID}
  - name: wrong expectation
    tool: yba_run_read
    args: {target: "${TARGET}", command: [storage-config, list]}
    expect: {contains: [nfs2]}
`)
	if err == nil || !strings.Contains(err.Error(), "step 2") ||
		!strings.Contains(err.Error(), `lacks "nfs2"`) {
		t.Errorf("want step 2 to fail on its expectation, got %v", err)
	}
	if r.Values["CFG_UUID"] != "u-1" {
		t.Errorf("saved %q", r.Values["CFG_UUID"])
	}
	if !strings.Contains(argv(t, dir), "storage-config list --name=nfs1 --config ") {
		t.Errorf("argv %q", argv(t, dir))
	}
	if !strings.Contains(tr, `"tool":"yba_run_read"`) {
		t.Errorf("transcript %q", tr)
	}
}

func TestWriteAccept(t *testing.T) {
	dir := t.TempDir()
	_, tr, err := runSteps(t, fakeCLI(dir, 0, "Success"), `
name: write
steps:
  - name: create nfs
    tool: yba_run_write
    args:
      target: "${TARGET}"
      command: [storage-config, nfs, create]
      flags: {name: "nfs-${RUN_ID}", backup-location: /backup}
    confirm: accept
    expect:
      contains: [the write ran]
      confirm_contains: ["target local", "storage-config nfs create --backup-location=/backup",
        "--name=nfs-${RUN_ID}"]
`)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(argv(t, dir), "storage-config nfs create") {
		t.Errorf("the write did not run: %q", argv(t, dir))
	}
	if !strings.Contains(tr, `"confirmations":["Run this write on target local`) {
		t.Errorf("transcript lacks the confirmation: %s", tr)
	}
}

func TestWriteDecline(t *testing.T) {
	dir := t.TempDir()
	_, _, err := runSteps(t, fakeCLI(dir, 0, "Success"), `
name: decline
steps:
  - name: declined
    tool: yba_run_write
    args: {target: local, command: [storage-config, nfs, create], flags: {name: n}}
    confirm: decline
    expect: {error: user declined, confirm_contains: [storage-config nfs create]}
`)
	if err != nil {
		t.Fatal(err)
	}
	if argv(t, dir) != "" {
		t.Errorf("a declined write ran: %q", argv(t, dir))
	}
	// A write step whose confirmation does not show what the flow expects fails.
	_, _, err = runSteps(t, fakeCLI(dir, 0, "Success"), `
name: decline
steps:
  - name: declined
    tool: yba_run_write
    args: {target: local, command: [storage-config, nfs, create], flags: {name: n}}
    confirm: decline
    expect: {error: user declined, confirm_contains: [backup create]}
`)
	if err == nil || !strings.Contains(err.Error(), "confirmation lacks") {
		t.Errorf("want a confirmation mismatch, got %v", err)
	}
}

func TestTaskPoll(t *testing.T) {
	backup := `
name: task
steps:
  - name: backup
    tool: yba_run_write
    args: {target: local, command: [backup, create],
      flags: {universe-name: u1, storage-config-name: nfs1, table-type: ysql}}
    confirm: accept
    task: {timeout: 5s, interval: 10ms, status: Success}
`
	dir := t.TempDir()
	_, _, err := runSteps(t, fakeCLI(dir, 2, "Success"), backup)
	if err != nil {
		t.Fatal(err)
	}
	if n := strings.Count(argv(t, dir), "task describe --uuid="+testTask); n != 3 {
		t.Errorf("want 3 polls, got %d:\n%s", n, argv(t, dir))
	}
	dir = t.TempDir()
	_, _, err = runSteps(t, fakeCLI(dir, 0, "Failure"), backup)
	if err == nil || !strings.Contains(err.Error(), "ended Failure, want Success") {
		t.Errorf("want a failed task, got %v", err)
	}
	dir = t.TempDir()
	_, _, err = runSteps(t, fakeCLI(dir, 9, "Success"),
		strings.Replace(backup, "timeout: 5s, interval: 10ms", "timeout: 50ms, "+
			"interval: 20ms", 1))
	if err == nil || !strings.Contains(err.Error(), `still "Running"`) {
		t.Errorf("want a task timeout, got %v", err)
	}
}

func TestSecretScan(t *testing.T) {
	env := []string{"YBA_MCP_VAULT_TOKEN=hvs.s3cr3t\"tok", "YBA_MCP_AWS_REGION=us-west-2",
		"YBA_MCP_SHORT=abc", "VAULT_TOKEN=not-scanned-here", "YBA_MCP_EMPTY="}
	secrets, short := SecretValues(env)
	if len(secrets) != 1 || secrets["YBA_MCP_VAULT_TOKEN"] != "hvs.s3cr3t\"tok" ||
		strings.Join(short, ",") != "YBA_MCP_SHORT" {
		t.Fatalf("secrets %v, short %v", secrets, short)
	}
	dir := t.TempDir()
	clean := filepath.Join(dir, "clean.log")
	raw := filepath.Join(dir, "raw.log")
	escaped := filepath.Join(dir, "transcript.jsonl")
	_ = os.WriteFile(clean, []byte(`{"flags":{"token":"<redacted>"},"region":"us-west-2"}`), 0o600)
	_ = os.WriteFile(raw, []byte("argv --token=hvs.s3cr3t\"tok\n"), 0o600)
	_ = os.WriteFile(escaped, []byte(`{"text":"hvs.s3cr3t\"tok"}`), 0o600)
	leaks, err := ScanFiles([]string{clean, raw, escaped, filepath.Join(dir, "none")}, secrets)
	if err != nil {
		t.Fatal(err)
	}
	var got []string
	for _, l := range leaks {
		got = append(got, l.String())
		if strings.Contains(l.String(), "s3cr3t") {
			t.Errorf("a leak report holds the value: %s", l)
		}
	}
	want := raw + ": value of YBA_MCP_VAULT_TOKEN\n" + escaped + ": value of YBA_MCP_VAULT_TOKEN"
	if strings.Join(got, "\n") != want {
		t.Errorf("leaks:\n%s\nwant:\n%s", strings.Join(got, "\n"), want)
	}
}

func TestSecretScanKeyFiles(t *testing.T) {
	dir := t.TempDir()
	const body1, body2 = "MIIEvQIBADANBgkqhkiG9w0BAQEFAASC", "AoGBAMx9qW2gcpKeyBodyLineTwo0000"
	pem := "-----BEGIN PRIVATE KEY-----\n" + body1 + "\n" + body2 + "\n-----END PRIVATE KEY-----\n"
	ociKey := filepath.Join(dir, "oci.pem")
	_ = os.WriteFile(ociKey, []byte(pem), 0o600)
	gcpJSON, _ := json.Marshal(map[string]string{"type": "service_account", "private_key": pem})
	gcpKey := filepath.Join(dir, "gcp.json")
	_ = os.WriteFile(gcpKey, gcpJSON, 0o600)
	secrets, short := SecretValues([]string{"YBA_MCP_OCI_PRIVATE_KEY_FILE=" + ociKey,
		"YBA_MCP_GOOGLE_APPLICATION_CREDENTIALS=" + gcpKey})
	if len(short) != 0 {
		t.Fatalf("short %v", short)
	}
	for n, v := range secrets {
		if v == ociKey || v == gcpKey {
			t.Errorf("%s: the key file path is scanned as a secret", n)
		}
	}
	// A transcript that holds one line of each key, JSON-escaped.
	leak := filepath.Join(dir, "transcript.jsonl")
	_ = os.WriteFile(leak, []byte(`{"text":"key: `+body2+`\\n..."}`), 0o600)
	leaks, err := ScanFiles([]string{leak}, secrets)
	if err != nil {
		t.Fatal(err)
	}
	var got []string
	for _, l := range leaks {
		got = append(got, l.Var)
	}
	want := "YBA_MCP_GOOGLE_APPLICATION_CREDENTIALS (key line 2),YBA_MCP_OCI_PRIVATE_KEY_FILE " +
		"(key line 2)"
	if strings.Join(got, ",") != want {
		t.Errorf("leaks %v, want %s", got, want)
	}
	_, short = SecretValues([]string{"YBA_MCP_OCI_PRIVATE_KEY_FILE=" + filepath.Join(dir, "none")})
	if strings.Join(short, ",") != "YBA_MCP_OCI_PRIVATE_KEY_FILE (key file)" {
		t.Errorf("an unreadable key file is not named: %v", short)
	}
}

func TestValuesAndTags(t *testing.T) {
	p := filepath.Join(t.TempDir(), "flow.yaml")
	_ = os.WriteFile(p, []byte(`
name: v
defaults: {DB: yugabyte, BUCKET: default-bucket}
steps:
  - name: a
    tags: [aws]
    tool: yba_run_read
    args: {target: "${TARGET}", command: [x], flags: {b: "${BUCKET}", r: "${AWS_REGION}"}}
    save: {UUID: uuid}
  - name: b
    tool: yba_run_read
    args: {target: "${TARGET}", command: [x], flags: {u: "${UUID}", d: "${DB}"}}
  - name: c
    tags: [gcp]
    tool: yba_run_read
    args: {command: ["${GCP_PROJECT}"]}
`), 0o600)
	f, err := LoadFlow(p)
	if err != nil {
		t.Fatal(err)
	}
	vf := filepath.Join(t.TempDir(), "values.yaml")
	_ = os.WriteFile(vf, []byte("BUCKET: file-bucket\nAWS_REGION: file-region\n"), 0o600)
	vals, err := Values(f, vf, "local", []string{"FLOW_AWS_REGION=env-region"})
	if err != nil {
		t.Fatal(err)
	}
	if vals["BUCKET"] != "file-bucket" || vals["AWS_REGION"] != "env-region" ||
		vals["DB"] != "yugabyte" || vals["TARGET"] != "local" || vals["RUN_ID"] == "" {
		t.Errorf("values %v", vals)
	}
	if m := Missing(f.Selected([]string{"aws"}), vals); len(m) != 0 {
		t.Errorf("aws steps miss %v", m)
	}
	if m := Missing(f.Selected([]string{"gcp"}), vals); strings.Join(m, ",") !=
		"GCP_PROJECT,UUID" {
		t.Errorf("gcp steps miss %v", m)
	}
	if n := Needed(f.Steps); strings.Join(n["aws"], ",") != "AWS_REGION,BUCKET" ||
		strings.Join(n[""], ",") != "DB" {
		t.Errorf("needed %v", n)
	}
}

// Every flow file in flows/ parses, and uses only commands and flags of the real CLI when
// the build has a manifest.
func TestFlowFilesLoad(t *testing.T) {
	files, _ := filepath.Glob("flows/*.yaml")
	if len(files) == 0 {
		t.Fatal("no flow files")
	}
	man, manErr := manifest.Embedded(false)
	prev, _ := manifest.Embedded(true)
	for _, p := range files {
		f, err := LoadFlow(p)
		if err != nil {
			t.Error(err)
			continue
		}
		if manErr != nil {
			continue
		}
		m := man
		if f.Preview {
			m = prev
		}
		checkFlowCommands(t, p, f, m)
	}
	if manErr != nil {
		t.Logf("no embedded manifest; command and flag names not checked: %v", manErr)
	}
}

func checkFlowCommands(t *testing.T, p string, f *Flow, m *manifest.Manifest) {
	t.Helper()
	ix := manifest.NewIndex(m)
	cf, err := classes.Load()
	if err != nil {
		t.Fatal(err)
	}
	for _, s := range f.Steps {
		a, _ := s.Args.(map[string]any)
		raw, _ := a["command"].([]any)
		if len(raw) == 0 {
			continue
		}
		var path []string
		for _, e := range raw {
			path = append(path, e.(string))
		}
		c, err := ix.Resolve(path)
		if err != nil {
			t.Errorf("%s: %s: %v", p, s.Name, err)
			continue
		}
		key := manifest.Key(c.Path)
		want := classes.Read
		if s.Tool == "yba_run_write" {
			want = classes.Write
		}
		if got := cf.Of(key); got != want && s.Expect.Error == "" {
			t.Errorf("%s: %s: %q is %s, want %s", p, s.Name, key, got, want)
		}
		known := map[string]bool{}
		for _, fl := range c.Flags {
			known[fl.Name] = true
		}
		flags, _ := a["flags"].(map[string]any)
		for n := range flags {
			if !known[n] {
				t.Errorf("%s: %s: %q has no flag --%s", p, s.Name, key, n)
			}
		}
	}
}

type failWriter struct{}

func (failWriter) Write([]byte) (int, error) { return 0, os.ErrClosed }

func TestTranscriptWriteFails(t *testing.T) {
	r := &Runner{Transcript: failWriter{}}
	if err := r.write(record{Tool: "yba_run_read"}); err == nil {
		t.Error("a lost transcript record must fail the step")
	}
}

func TestCallLogPath(t *testing.T) {
	home := t.TempDir()
	t.Setenv("HOME", home)
	if p, err := callLogPath("~/x/calls.log", "/out"); err != nil ||
		p != filepath.Join(home, "x/calls.log") {
		t.Errorf("user path: %q %v", p, err)
	}
	out := t.TempDir()
	old := filepath.Join(out, "calls.log.2")
	_ = os.WriteFile(old, []byte("old"), 0o600)
	if p, err := callLogPath("", out); err != nil || p != filepath.Join(out, "calls.log") {
		t.Errorf("default path: %q %v", p, err)
	}
	if _, err := os.Stat(old); !os.IsNotExist(err) {
		t.Errorf("old log kept: %v", err)
	}
}
