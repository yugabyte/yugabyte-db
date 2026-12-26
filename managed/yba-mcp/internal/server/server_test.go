/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/calllog"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/classes"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/runner"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

func testManifest() *manifest.Manifest {
	leaf := func(p string, flags ...string) manifest.Command {
		c := manifest.Command{Path: strings.Fields(p), Leaf: true}
		for _, f := range flags {
			n, typ, _ := strings.Cut(f, ":")
			c.Flags = append(c.Flags, manifest.Flag{Name: n, Type: typ})
		}
		return c
	}
	root := []manifest.Flag{{Name: "apiToken"}, {Name: "host"}, {Name: "output"}}
	return &manifest.Manifest{GlobalFlags: root, Commands: []manifest.Command{
		{Path: []string{}},
		{Path: []string{"universe"}},
		leaf("universe list", "name:string", "path:string"),
		leaf("universe create", "name:string", "ysql-password:string",
			"config-template:string"),
		leaf("universe delete", "name:string", "force:bool"),
		{Path: []string{"backup"}},
		leaf("backup list", "universe-names:string", "force:bool"),
		{Path: []string{"ha"}},
		leaf("ha describe"),
		{Path: []string{"task"}},
		leaf("task list", "uuid:string"),
		leaf("task describe", "uuid:string"),
		leaf("auth"),
		{Path: []string{"provider"}},
		{Path: []string{"provider", "aws"}},
		leaf("provider aws create", "name:string", "custom-ssh-keypair-file-path:string",
			"skip-ssh-keypair-validation:bool", "secret-access-key:string"),
		{Path: []string{"provider", "kubernetes"}},
		leaf("provider kubernetes create", "name:string", "region:stringArray"),
		{Path: []string{"ear"}},
		{Path: []string{"ear", "hashicorp-vault"}},
		leaf("ear hashicorp-vault create", "name:string", "vault-address:string",
			"mount-path:string"),
		{Path: []string{"storage-config"}},
		{Path: []string{"storage-config", "azure"}},
		leaf("storage-config azure create", "name:string", "backup-location:string"),
	}}
}

// session starts the server with a fake CLI script and returns a connected client.
func session(t *testing.T, script string) *mcp.ClientSession {
	t.Helper()
	return sessionWith(t, script, sessOpts{})
}

// sessOpts sets up a session: writes sets --allow-writes, client holds the client options,
// proto is the protocol version the client asks for (empty: the latest), and setup changes the
// server and its MCP server before connect.
type sessOpts struct {
	writes bool
	client *mcp.ClientOptions
	proto  string
	setup  func(*Server, *mcp.Server)
}

func sessionWith(t *testing.T, script string, o sessOpts) *mcp.ClientSession {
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
	s := New("test", testManifest(), cf, reg, r, t.TempDir(), 2000)
	s.AllowWrites = o.writes
	srv := s.MCP()
	if o.setup != nil {
		o.setup(s, srv)
	}
	ct, st := mcp.NewInMemoryTransports()
	ctx := context.Background()
	if _, err := srv.Connect(ctx, st, nil); err != nil {
		t.Fatal(err)
	}
	c := mcp.NewClient(&mcp.Implementation{Name: "test", Version: "0"}, o.client)
	cs, err := c.Connect(ctx, ct, &mcp.ClientSessionOptions{ProtocolVersion: o.proto})
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { cs.Close() })
	return cs
}

func call(t *testing.T, cs *mcp.ClientSession, tool string, args map[string]any) (string, bool) {
	t.Helper()
	res, err := cs.CallTool(context.Background(), &mcp.CallToolParams{Name: tool, Arguments: args})
	if err != nil {
		t.Fatalf("%s: protocol error: %v", tool, err)
	}
	var sb strings.Builder
	for _, c := range res.Content {
		if tc, ok := c.(*mcp.TextContent); ok {
			sb.WriteString(tc.Text)
		}
	}
	return sb.String(), res.IsError
}

func TestToolsAreReadOnly(t *testing.T) {
	cs := session(t, `echo x`)
	res, err := cs.ListTools(context.Background(), nil)
	if err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, tl := range res.Tools {
		names = append(names, tl.Name)
		if !tl.Annotations.ReadOnlyHint {
			t.Errorf("%s is not read-only", tl.Name)
		}
	}
	if len(names) != 5 {
		t.Errorf("want 5 read-only tools, got %v", names)
	}
}

func TestRunRead(t *testing.T) {
	cs := session(t, `echo "$*"`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{
		"command": []any{"universe", "list"}, "flags": map[string]any{"name": "u 1"}})
	if isErr || !strings.HasPrefix(out, "universe list --name=u 1 --config ") ||
		!strings.HasSuffix(strings.TrimSpace(out), "-o json") {
		t.Errorf("universe list: %q %t", out, isErr)
	}
	out, _ = call(t, cs, "yba_run_read", map[string]any{"target": "local",
		"command": []any{"backup", "list"}, "flags": map[string]any{"universe-names": "u1"}})
	if !strings.HasSuffix(strings.TrimSpace(out), "-o json --force") {
		t.Errorf("a read that prompts per page needs --force: %q", out)
	}
}

func TestRunReadRejects(t *testing.T) {
	cs := session(t, `echo ran`)
	cases := []struct {
		args map[string]any
		want string
	}{
		{map[string]any{"command": []any{"universe", "create"},
			"flags": map[string]any{"name": "u1"}}, "class write"},
		{map[string]any{"command": []any{"universe", "delete"},
			"flags": map[string]any{"name": "u1"}}, "outside the Phase 1 scope"},
		{map[string]any{"command": []any{"ha", "describe"}}, "class denied"},
		{map[string]any{"command": []any{"auth"}}, "not available"},
		{map[string]any{"command": []any{"universe"}}, "command group"},
		{map[string]any{"command": []any{"universe", "nope"}}, "unknown command"},
		{map[string]any{"command": []any{"universe", "list"},
			"flags": map[string]any{"host": "http://evil"}}, "not allowed"},
		{map[string]any{"command": []any{"backup", "list"},
			"flags": map[string]any{"force": false}}, "not allowed"},
		{map[string]any{"target": "prod", "command": []any{"universe", "list"}},
			"unknown target"},
	}
	for _, c := range cases {
		out, isErr := call(t, cs, "yba_run_read", c.args)
		if !isErr || !strings.Contains(out, c.want) || strings.Contains(out, "ran") {
			t.Errorf("%v: got %q (isError=%t), want %q", c.args, out, isErr, c.want)
		}
	}
}

func TestEmptyOutputAndErrors(t *testing.T) {
	cs := session(t, `echo '[]' >&2`)
	if out, isErr := call(t, cs, "yba_run_read",
		map[string]any{"command": []any{"universe", "list"}}); isErr || out != "[]" {
		t.Errorf("empty: %q %t", out, isErr)
	}
	// A message before the [] is kept; a message with [] in the middle is not an empty list.
	cs = session(t, `echo 'No --name given, operating on YBA-only bundles' >&2; echo '[]' >&2`)
	if out, isErr := call(t, cs, "yba_run_read",
		map[string]any{"command": []any{"universe", "list"}}); isErr ||
		!strings.Contains(out, "[]") ||
		!strings.Contains(out, "the CLI also printed: No --name given") {
		t.Errorf("empty with a message: %q %t", out, isErr)
	}
	cs = session(t, `echo 'flag --names [] is not valid here' >&2`)
	if out, _ := call(t, cs, "yba_run_read",
		map[string]any{"command": []any{"universe", "list"}}); !strings.Contains(out,
		"the CLI said:\nflag --names [] is not valid here") {
		t.Errorf("[] in a message: %q", out)
	}
	cs = session(t, `printf '\033[31mError\033[0m: 401 Unauthorized\n' >&2; exit 1`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if !isErr || !strings.Contains(out, "code 1") || !strings.Contains(out, "Hint") ||
		strings.Contains(out, "\x1b") {
		t.Errorf("401: %q", out)
	}
}

func TestGetTask(t *testing.T) {
	cs := session(t, `echo "$*"`)
	if out, isErr := call(t, cs, "yba_get_task",
		map[string]any{"task_uuid": "x; rm"}); !isErr || !strings.Contains(out, "not a UUID") {
		t.Errorf("bad uuid: %q", out)
	}
	u := "0e5c3b4e-1111-2222-3333-444455556666"
	out, isErr := call(t, cs, "yba_get_task", map[string]any{"task_uuid": strings.ToUpper(u)})
	if isErr || !strings.HasPrefix(out, "task describe --uuid="+u+" --config ") {
		t.Errorf("task: %q", out)
	}
	// For an unknown UUID the CLI exits 1 with its own error, which the result keeps.
	cs = session(t, `echo "No task with UUID $3 found (404)" >&2; exit 1`)
	out, isErr = call(t, cs, "yba_get_task", map[string]any{"task_uuid": u})
	if !isErr || !strings.Contains(out, "No task with UUID") {
		t.Errorf("missing task: %q %t", out, isErr)
	}
}

func TestHelpAndStderrOnlyResults(t *testing.T) {
	cs := session(t, `echo 'bad help' >&2; exit 2`)
	out, isErr := call(t, cs, "yba_get_command_help", map[string]any{
		"command": []any{"universe", "list"}})
	if !isErr || !strings.Contains(out, "bad help") {
		t.Errorf("failed help: %q %t", out, isErr)
	}
	cs = session(t, `echo 'level=warning msg="Universe u1 is paused"' >&2`)
	out, isErr = call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if isErr || !strings.Contains(out, "is paused") {
		t.Errorf("stderr-only result: %q %t", out, isErr)
	}
}

// fortyItems is a fake CLI that counts its runs in the file count and prints 40 items, too
// many for the 2000-byte budget.
func fortyItems(count string) string {
	return `echo x >> ` + count + `; printf '['; i=0; while [ $i -lt 40 ]; do ` +
		`[ $i -gt 0 ] && printf ','; printf '{"name":"u%d","pad":"%0100d"}' $i 0; ` +
		`i=$((i+1)); done; echo ']'`
}

// A later page must come from the cache, and a first page must run the CLI again.
func TestPagingUsesCache(t *testing.T) {
	count := filepath.Join(t.TempDir(), "runs")
	cs := session(t, fortyItems(count))
	runs := func() int {
		b, _ := os.ReadFile(count)
		return strings.Count(string(b), "x")
	}
	args := map[string]any{"command": []any{"universe", "list"}}
	out, isErr := call(t, cs, "yba_run_read", args)
	var p struct {
		Total      int    `json:"total"`
		Returned   int    `json:"returned"`
		NextOffset int    `json:"next_offset"`
		OutputID   string `json:"output_id"`
		Truncated  bool   `json:"truncated"`
	}
	if err := json.Unmarshal([]byte(out), &p); err != nil || isErr || !p.Truncated ||
		p.Total != 40 || p.NextOffset != p.Returned || len(out) > 2000 {
		t.Fatalf("first page: %v %+v\n%s", err, p, out)
	}
	args["offset"], args["output_id"] = p.NextOffset, p.OutputID
	if out, _ = call(t, cs, "yba_run_read", args); !strings.Contains(out, `"u`+
		fmt.Sprint(p.NextOffset)+`"`) || runs() != 1 ||
		!strings.Contains(out, "reuses the CLI output from") {
		t.Errorf("second page: runs=%d\n%s", runs(), out)
	}
	delete(args, "offset")
	delete(args, "output_id")
	call(t, cs, "yba_run_read", args)
	if runs() != 2 {
		t.Errorf("first page must run the CLI again: runs=%d", runs())
	}
}

func TestHelpDropsRootFlags(t *testing.T) {
	cs := session(t, `cat <<'X'
List universes

Usage:
  yba universe list [flags]

Flags:
  -h, --help   help for list

Global Flags:
  -a, --apiToken string   YBA api token.
      --host string       YBA host.
  -n, --name string       Universe name, passed down
                          from the parent group.
      --force             Skip prompts.
X`)
	out, isErr := call(t, cs, "yba_get_command_help", map[string]any{
		"command": []any{"universe", "list"}})
	if isErr || strings.Contains(out, "apiToken") || strings.Contains(out, "--host") ||
		strings.Contains(out, "Global Flags") || strings.Contains(out, "Skip prompts") ||
		!strings.Contains(out, "Flags from the parent command:\n  -n, --name string") ||
		!strings.Contains(out, "from the parent group.") {
		t.Errorf("help:\n%s", out)
	}
}

// A group has no flags in the manifest, but its help keeps the flags its parent passes down.
func TestGroupHelpKeepsParentFlags(t *testing.T) {
	cs := session(t, `cat <<'X'
Usage:
  yba universe [command]

Global Flags:
      --host string       YBA host.
  -n, --name string       Universe name.
X`)
	out, _ := call(t, cs, "yba_get_command_help", map[string]any{"command": []any{"universe"}})
	if strings.Contains(out, "--host") || !strings.Contains(out, "--name") {
		t.Errorf("group help:\n%s", out)
	}
}

// Each first page names its own output. A caller that pages with an older output_id keeps
// getting that output, even after a newer run of the same call.
func TestPagesFollowTheirOutput(t *testing.T) {
	count := filepath.Join(t.TempDir(), "runs")
	cs := session(t, `echo x >> `+count+`; n=$(wc -l < `+count+`); printf '['; i=0; `+
		`while [ $i -lt 40 ]; do [ $i -gt 0 ] && printf ','; `+
		`printf '{"name":"r%d-u%d","pad":"%0100d"}' $n $i 0; i=$((i+1)); done; echo ']'`)
	first := func() (int, string) {
		out, _ := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
		var p struct {
			NextOffset int    `json:"next_offset"`
			OutputID   string `json:"output_id"`
		}
		if err := json.Unmarshal([]byte(out), &p); err != nil || p.OutputID == "" {
			t.Fatalf("first page: %v\n%s", err, out)
		}
		return p.NextOffset, p.OutputID
	}
	off, id1 := first()
	if _, id2 := first(); id2 == id1 {
		t.Fatal("two different outputs have the same output_id")
	}
	page := func(id string) string {
		out, _ := call(t, cs, "yba_run_read", map[string]any{
			"command": []any{"universe", "list"}, "offset": off, "output_id": id})
		return out
	}
	if out := page(id1); !strings.Contains(out, `"r1-u`) || strings.Contains(out, "ran again") {
		t.Errorf("page of the first output:\n%s", out)
	}
	if out := page("stale"); !strings.Contains(out, "ran again") {
		t.Errorf("an unknown output_id must run the CLI again and say so:\n%s", out)
	}
}

func TestSecretFlagsRejected(t *testing.T) {
	c := &testManifest().Commands[3]
	if manifest.Key(c.Path) != "universe create" {
		t.Fatalf("test manifest order changed: %v", c.Path)
	}
	_, err := BuildArgs(c, map[string]any{"name": "u1", "ysql-password": "pw-SECRET-123"}, "cfg")
	if err == nil || !strings.Contains(err.Error(), "--config-template") ||
		strings.Contains(err.Error(), "SECRET") {
		t.Errorf("secret flag: %v", err)
	}
	// The secret flag is named in the help summary, with its reference.
	if s := flagSummary(c); !strings.Contains(s, "--ysql-password (put ysql-password in") {
		t.Errorf("summary: %q", s)
	}
	// A secret with no reference reads as a sentence, not "Ask the user to no reference".
	_, err = BuildArgs(c, map[string]any{"name": "u1", "password": "pw-SECRET-123"}, "cfg")
	if err == nil || strings.Contains(err.Error(), "Ask the user to") ||
		!strings.Contains(err.Error(), "run it in a terminal") {
		t.Errorf("no-reference secret: %v", err)
	}
}

func TestAuthHintOnlyForAuthErrors(t *testing.T) {
	cs := session(t, `echo 'Universe svc-403 not found' >&2; exit 1`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if !isErr || strings.Contains(out, "Hint") {
		t.Errorf("non-auth error: %q", out)
	}
}

func TestSearchAndTargets(t *testing.T) {
	cs := session(t, `echo x`)
	out, _ := call(t, cs, "yba_search_commands", map[string]any{"query": "universe"})
	if !strings.Contains(out, `"universe",`) || !strings.Contains(out, `"class": "write"`) {
		t.Errorf("search: %s", out)
	}
	if out, _ := call(t, cs, "yba_search_commands", map[string]any{"query": "auth"}); out != "[]" {
		t.Errorf("excluded command in search: %s", out)
	}
	out, _ = call(t, cs, "yba_list_targets", nil)
	if !strings.Contains(out, "http://h:9000") || strings.Contains(out, "tok") {
		t.Errorf("targets: %s", out)
	}
}

// A later page with no cached output runs the CLI again and says so.
func TestLaterPageWithoutCacheSaysSo(t *testing.T) {
	cs := session(t, fortyItems(filepath.Join(t.TempDir(), "runs")))
	out, isErr := call(t, cs, "yba_run_read", map[string]any{
		"command": []any{"universe", "list"}, "offset": 5})
	if isErr || !strings.Contains(out, "ran again") || !strings.Contains(out, `"u5"`) {
		t.Errorf("uncached page: %t\n%s", isErr, out)
	}
}

func TestHelpOnGroupHasNoClass(t *testing.T) {
	cs := session(t, `echo "Manage universes"`)
	out, isErr := call(t, cs, "yba_get_command_help", map[string]any{"command": []any{"universe"}})
	if isErr || !strings.HasPrefix(out, "command group") || strings.Contains(out, "denied") {
		t.Errorf("group help: %q %t", out, isErr)
	}
}

func TestBuildArgsWholeNumber(t *testing.T) {
	c := &manifest.Command{Path: []string{"x"}, Flags: []manifest.Flag{{Name: "n", Type: "int"}}}
	args, err := BuildArgs(c, map[string]any{"n": float64(86400000)}, "cfg")
	if err != nil || args[1] != "--n=86400000" {
		t.Errorf("args %q %v", args, err)
	}
}

// A read with a limit has later pages even when it fits, so its output is kept.
func TestLimitPagesUseCache(t *testing.T) {
	count := filepath.Join(t.TempDir(), "runs")
	cs := session(t, `echo x >> `+count+`; echo '[{"n":1},{"n":2},{"n":3}]'`)
	args := map[string]any{"command": []any{"universe", "list"}, "limit": 1}
	out, _ := call(t, cs, "yba_run_read", args)
	var p struct {
		OutputID string `json:"output_id"`
	}
	if err := json.Unmarshal([]byte(out), &p); err != nil {
		t.Fatal(err)
	}
	args["offset"], args["output_id"] = 1, p.OutputID
	out, _ = call(t, cs, "yba_run_read", args)
	b, _ := os.ReadFile(count)
	if runs := strings.Count(string(b), "x"); runs != 1 || strings.Contains(out, "ran again") {
		t.Errorf("runs=%d\n%s", runs, out)
	}
}

func TestFileFlagRefusedOnRead(t *testing.T) {
	cs := session(t, `echo "$*"`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{
		"command": []any{"universe", "list"}, "flags": map[string]any{"path": "/tmp/x"}})
	if !isErr || !strings.Contains(out, "names a file") {
		t.Errorf("file flag: %q %t", out, isErr)
	}
}

func TestSearchFitsTheBudget(t *testing.T) {
	m := &manifest.Manifest{Commands: []manifest.Command{{Path: []string{}}}}
	for i := 0; i < 60; i++ {
		m.Commands = append(m.Commands, manifest.Command{Leaf: true,
			Path:  []string{"universe", fmt.Sprintf("cmd%02d", i)},
			Short: strings.Repeat("summary text ", 12)})
	}
	cf, err := classes.Load()
	if err != nil {
		t.Fatal(err)
	}
	s := New("test", m, cf, targets.Registry{}, nil, t.TempDir(), MinResult)
	res, _, _ := s.search(context.Background(), nil, searchIn{Query: "universe", Limit: 50})
	out := res.Content[0].(*mcp.TextContent).Text
	var hits []map[string]any
	if err := json.Unmarshal([]byte(out), &hits); err != nil || len(out) > MinResult ||
		len(hits) < 10 {
		t.Errorf("search: %d bytes, %d hits, %v", len(out), len(hits), err)
	}
}

// The CLI prints compact JSON. Output that fits compact but not indented is still paged,
// so its later pages must come from the cache.
func TestIndentedPagesUseCache(t *testing.T) {
	count := filepath.Join(t.TempDir(), "runs")
	cs := session(t, `echo x >> `+count+`; printf '['; i=0; while [ $i -lt 40 ]; do `+
		`[ $i -gt 0 ] && printf ','; printf '{"a":1,"b":2,"c":3,"d":4,"e":5}'; `+
		`i=$((i+1)); done; echo ']'`)
	args := map[string]any{"command": []any{"universe", "list"}}
	out, _ := call(t, cs, "yba_run_read", args)
	var p struct {
		NextOffset int    `json:"next_offset"`
		OutputID   string `json:"output_id"`
	}
	if err := json.Unmarshal([]byte(out), &p); err != nil || p.NextOffset == 0 {
		t.Fatalf("first page must be paged: %v\n%s", err, out)
	}
	args["offset"], args["output_id"] = p.NextOffset, p.OutputID
	out, _ = call(t, cs, "yba_run_read", args)
	b, _ := os.ReadFile(count)
	if runs := strings.Count(string(b), "x"); runs != 1 || strings.Contains(out, "ran again") {
		t.Errorf("runs=%d\n%s", runs, out)
	}
}

func TestCacheKeyFollowsConfigFile(t *testing.T) {
	cfg := filepath.Join(t.TempDir(), "cfg.yaml")
	if err := os.WriteFile(cfg, []byte("apitoken: a\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	tg := targets.Target{Name: "local", Config: cfg, Host: "http://h"}
	k1 := cacheKey(tg, []string{"universe", "list"})
	if err := os.WriteFile(cfg, []byte("apitoken: another\n"), 0o600); err != nil {
		t.Fatal(err)
	}
	if k2 := cacheKey(tg, []string{"universe", "list"}); k1 == k2 {
		t.Error("a new login into the same config file kept the cache key")
	}
}

func TestErrorTextIsCut(t *testing.T) {
	cs := session(t, `echo "$*"`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{
		"command": []any{"universe", "list"},
		"flags":   map[string]any{strings.Repeat("x", 10000): "1"}})
	if !isErr || len(out) > MinResult+100 {
		t.Errorf("error result: %t, %d bytes", isErr, len(out))
	}
}

// The CLI prints its error last, after any warnings; the error result must keep it. The
// warnings are over the 4 KiB stderr tail, so the tail cap runs too.
func TestErrorKeepsCLIErrorLine(t *testing.T) {
	cs := session(t, `i=0; while [ $i -lt 200 ]; do echo "warning line $i of some text" >&2; `+
		`i=$((i+1)); done; echo "Error: 404 Not Found: universe u1" >&2; exit 1`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if !isErr || !strings.Contains(out, "404 Not Found") {
		t.Errorf("error result: %t\n%s", isErr, out)
	}
}

// A timeout tells the model to pass filter flags, the usual way to make a read faster.
func TestTimeoutHasFilterHint(t *testing.T) {
	cli := filepath.Join(t.TempDir(), "yba")
	if err := os.WriteFile(cli, []byte("#!/bin/sh\nsleep 5\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	r := runner.New(cli, false, 200*time.Millisecond, 1<<20, 1)
	s := New("test", testManifest(), nil, targets.Registry{}, r, t.TempDir(), 2000)
	_, res := s.exec(context.Background(), targets.Target{Name: "local"}, []string{"backup",
		"list"})
	if res == nil || !strings.Contains(resultText(res), "timed out") ||
		!strings.Contains(resultText(res), "pass filter flags") ||
		strings.Contains(resultText(res), "CLI slot") {
		t.Errorf("timeout result: %+v", res)
	}
}

func resultText(res *mcp.CallToolResult) string {
	var sb strings.Builder
	for _, c := range res.Content {
		if tc, ok := c.(*mcp.TextContent); ok {
			sb.WriteString(tc.Text)
		}
	}
	return sb.String()
}

// A large task result can be cut down with fields, and a CLI warning on a run that worked
// reaches the model as a note.
func TestGetTaskFieldsAndWarning(t *testing.T) {
	cs := session(t, `echo 'Could not get the failed subtasks: 500' >&2; `+
		`printf '{"status":"Failure","percent":40,"title":"Create u1","failedSubTasks":["`+
		`'; head -c 5000 /dev/zero | tr '\0' x; echo '"]}'`)
	u := "0e5c3b4e-1111-2222-3333-444455556666"
	out, isErr := call(t, cs, "yba_get_task", map[string]any{"task_uuid": u,
		"fields": []any{"status", "percent"}})
	if isErr || !strings.Contains(out, `"Failure"`) || strings.Contains(out, "xxxx") ||
		!strings.Contains(out, "the CLI also printed: Could not get the failed subtasks") {
		t.Errorf("task:\n%s", out)
	}
}

// A CLI warning on a read that worked reaches the model as a note.
func TestReadWarning(t *testing.T) {
	cs := session(t, `echo 'partial result: 1 region failed' >&2; echo '[{"name":"u1"}]'`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{
		"command": []any{"universe", "list"}})
	if isErr || !strings.Contains(out, `"u1"`) ||
		!strings.Contains(out, "the CLI also printed: partial result: 1 region failed") {
		t.Errorf("read:\n%s", out)
	}
}

// Item 0 over the budget: the note asks for offset 0 with the output_id, and that call must
// reuse the output, not run the CLI again.
func TestOversizedFirstItemReusesOutput(t *testing.T) {
	count := filepath.Join(t.TempDir(), "runs")
	cs := session(t, `echo x >> `+count+`; printf '[{"a":"%03000d"},{"a":"b"}]' 0`)
	args := map[string]any{"command": []any{"universe", "list"}}
	out, _ := call(t, cs, "yba_run_read", args)
	var p struct {
		OutputID string `json:"output_id"`
	}
	if err := json.Unmarshal([]byte(out), &p); err != nil || p.OutputID == "" ||
		!strings.Contains(out, "call again with offset 0 and this output_id") {
		t.Fatalf("first call: %v\n%s", err, out)
	}
	args["offset"], args["output_id"] = 0, p.OutputID
	args["fields"] = []any{"a"}
	out, _ = call(t, cs, "yba_run_read", args)
	b, _ := os.ReadFile(count)
	if n := strings.Count(string(b), "x"); n != 1 || strings.Contains(out, "ran again") {
		t.Errorf("runs=%d\n%s", n, out)
	}
}

// Storing a key that is already cached must not evict another output.
func TestStoreAgainKeepsOthers(t *testing.T) {
	s := &Server{cache: map[string]cached{}}
	for i := range maxCached {
		s.store(fmt.Sprint(i), "out")
		time.Sleep(time.Millisecond) // a clear order of age
	}
	last := fmt.Sprint(maxCached - 1)
	s.store(last, "new")
	for i := range maxCached {
		if _, ok := s.cache[fmt.Sprint(i)]; !ok || s.cache[last].out != "new" {
			t.Errorf("key %d: cache %v", i, s.cache)
		}
	}
}

// fakeClock is a clock that the test moves.
type fakeClock struct {
	mu sync.Mutex
	t  time.Time
}

func (c *fakeClock) now() time.Time {
	c.mu.Lock()
	defer c.mu.Unlock()
	return c.t
}

func (c *fakeClock) add(d time.Duration) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.t = c.t.Add(d)
}

func readLog(t *testing.T, path string) []calllog.Entry {
	t.Helper()
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var out []calllog.Entry
	for _, line := range strings.Split(strings.TrimSpace(string(b)), "\n") {
		var e calllog.Entry
		if err := json.Unmarshal([]byte(line), &e); err != nil {
			t.Fatalf("bad log line %q: %v", line, err)
		}
		out = append(out, e)
	}
	return out
}

func TestCallLogNeverHoldsSecrets(t *testing.T) {
	path := filepath.Join(t.TempDir(), "calls.log")
	cs := sessionWith(t, `echo '[]'`, sessOpts{setup: func(s *Server, _ *mcp.Server) {
		s.CallLog = calllog.New(path)
	}})
	call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "create"},
		"flags": map[string]any{"name": "u1", "ysql-password": "SEKRET1"}})
	call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"},
		"flags": map[string]any{"--secret-access-key": "SEKRET2", "db-api-key": "SEKRET3",
			"Access-Key-Id": "SEKRET4", "access_key_id": "SEKRET5",
			"ssh_keypair_file_contents": "SEKRET6"}})
	call(t, cs, "yba_run_read", map[string]any{"command": []any{"storage-config", "s3",
		"create", "--secret-access-key=SEKRET7"}})
	call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"},
		"flags": map[string]any{"secret-access-key=SEKRET8": true, "--token=SEKRET9": ""}})
	call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"},
		"flags": map[string]any{"name": "u1"}})
	b, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(string(b), "SEKRET") {
		t.Fatalf("the call log holds a secret:\n%s", b)
	}
	es := readLog(t, path)
	if len(es) != 5 {
		t.Fatalf("want 5 lines, got %d", len(es))
	}
	if es[0].Flags["ysql-password"] != notLogged || es[0].Flags["name"] != notLogged ||
		!es[0].Error || es[0].ExitCode != nil || es[0].Status != calllog.StatusNotRun {
		t.Errorf("rejected call: %+v", es[0])
	}
	if len(es[1].Flags) != 5 || es[1].Flags["Access-Key-Id"] != notLogged {
		t.Errorf("rejected call logs other than flag names: %+v", es[1])
	}
	if got := strings.Join(es[2].Command, " "); got != "storage-config s3 create "+notLogged {
		t.Errorf("rejected call logs a command word that is not a name: %q", got)
	}
	if len(es[3].Flags) != 2 {
		t.Errorf("rejected call with secrets in flag names: %+v", es[3])
	}
	last := es[4]
	if last.Client != "test" || last.Tool != "yba_run_read" || last.Error ||
		last.ExitCode == nil || *last.ExitCode != 0 || last.Status != calllog.StatusRan ||
		strings.Join(last.Command, " ") != "universe list" || last.Flags["name"] != "u1" ||
		len(last.Flags) != 1 {
		t.Errorf("good call: %+v", last)
	}
}

func TestCallLogExitCodeAndTask(t *testing.T) {
	path := filepath.Join(t.TempDir(), "calls.log")
	cs := sessionWith(t, `echo boom >&2; exit 3`, sessOpts{setup: func(s *Server, _ *mcp.Server) {
		s.CallLog = calllog.New(path)
	}})
	call(t, cs, "yba_get_task", map[string]any{"target": "local",
		"task_uuid": "0e5c3b4e-1111-2222-3333-444455556666"})
	e := readLog(t, path)[0]
	if e.Target != "local" || !e.Error || e.ExitCode == nil || *e.ExitCode != 3 ||
		strings.Join(e.Command, " ") != "task describe" ||
		e.Flags["uuid"] != "0e5c3b4e-1111-2222-3333-444455556666" {
		t.Errorf("task call: %+v", e)
	}
}

// A CLI that started and was killed by the timeout logs as killed, with no exit code.
func TestCallLogKilledRun(t *testing.T) {
	path := filepath.Join(t.TempDir(), "calls.log")
	cs := sessionWith(t, `exec sleep 5`, sessOpts{setup: func(s *Server, _ *mcp.Server) {
		s.CallLog = calllog.New(path)
		s.run.Timeout = 200 * time.Millisecond
	}})
	call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	e := readLog(t, path)[0]
	if e.Status != calllog.StatusKilled || e.ExitCode != nil || !e.Error ||
		strings.Join(e.Command, " ") != "universe list" {
		t.Errorf("killed call: %+v", e)
	}
}

// Secret names match in any case and with '_' for '-'.
func TestRedactNormalizesNames(t *testing.T) {
	got := redact(map[string]any{"Access-Key-Id": "s1", "access_key_id": "s2",
		"--SSH_KEYPAIR_FILE_CONTENTS": "s3", "Client_Secret": "s4", "name": "u1"})
	for n, v := range got {
		if (n == "name") != (v != redacted) {
			t.Errorf("%s = %v", n, v)
		}
	}
}

// A call that passed BuildArgs logs its values, even when the rate limit stops the CLI.
func TestCallLogKeepsBuiltFlags(t *testing.T) {
	path := filepath.Join(t.TempDir(), "calls.log")
	cs := sessionWith(t, `echo '[]'`, sessOpts{setup: func(s *Server, _ *mcp.Server) {
		s.CallLog, s.RateLimit = calllog.New(path), 1
	}})
	for i := 0; i < 2; i++ {
		call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"},
			"flags": map[string]any{"name": "u1"}})
	}
	e := readLog(t, path)[1]
	if e.Status != calllog.StatusNotRun || !e.Error || e.Flags["name"] != "u1" {
		t.Errorf("rate-limited call: %+v", e)
	}
	// yba_get_task over the limit also logs the command it would have run.
	u := "0e5c3b4e-1111-2222-3333-444455556666"
	call(t, cs, "yba_get_task", map[string]any{"task_uuid": u})
	e = readLog(t, path)[2]
	if e.Status != calllog.StatusNotRun || strings.Join(e.Command, " ") != "task describe" ||
		e.Flags["uuid"] != u {
		t.Errorf("rate-limited task call: %+v", e)
	}
}

func TestArgvFlagsDropsServerFlags(t *testing.T) {
	path, flags := argvFlags([]string{"backup", "list", "--universe-name=u", "--force",
		"--help", "--wait=false", "--config", "/c.yaml", "-o", "json", "--output=json"})
	if strings.Join(path, " ") != "backup list" || len(flags) != 1 ||
		flags["universe-name"] != "u" {
		t.Errorf("argvFlags = %v %v", path, flags)
	}
}

// A tool added later is logged by the middleware with no code of its own.
func TestCallLogCoversNewTools(t *testing.T) {
	path := filepath.Join(t.TempDir(), "calls.log")
	cs := sessionWith(t, `echo '{}'`, sessOpts{setup: func(s *Server, srv *mcp.Server) {
		s.CallLog = calllog.New(path)
		mcp.AddTool(srv, &mcp.Tool{Name: "yba_new_tool"}, s.runRead)
	}})
	call(t, cs, "yba_new_tool", map[string]any{"command": []any{"universe", "list"}})
	e := readLog(t, path)[0]
	if e.Tool != "yba_new_tool" || e.ExitCode == nil || *e.ExitCode != 0 {
		t.Errorf("new tool: %+v", e)
	}
}

func TestCallLogFailureDoesNotFailTheCall(t *testing.T) {
	dir := t.TempDir()
	if err := os.WriteFile(filepath.Join(dir, "file"), nil, 0o600); err != nil {
		t.Fatal(err)
	}
	cs := sessionWith(t, `echo '[1]'`, sessOpts{setup: func(s *Server, _ *mcp.Server) {
		// The parent is a file, so every write fails.
		s.CallLog = calllog.New(filepath.Join(dir, "file", "calls.log"))
	}})
	for i := 0; i < 2; i++ {
		out, isErr := call(t, cs, "yba_run_read",
			map[string]any{"command": []any{"universe", "list"}})
		if isErr || !strings.Contains(out, "1") {
			t.Fatalf("call %d: %q %t", i, out, isErr)
		}
	}
}

func TestRateLimitPerTarget(t *testing.T) {
	clk := &fakeClock{t: time.Unix(1000, 0)}
	cs := sessionWith(t, `echo '[]'`, sessOpts{setup: func(s *Server, _ *mcp.Server) {
		s.RateLimit, s.Now = 60, clk.now
	}})
	read := func() (string, bool) {
		return call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	}
	for i := 0; i < 60; i++ {
		if out, isErr := read(); isErr {
			t.Fatalf("call %d: %s", i+1, out)
		}
		clk.add(500 * time.Millisecond)
	}
	out, isErr := read()
	if !isErr || !strings.Contains(out, "rate limit") || !strings.Contains(out, "in 30s") {
		t.Fatalf("call 61: %q %t", out, isErr)
	}
	// Local tools do not count.
	if _, isErr := call(t, cs, "yba_list_targets", nil); isErr {
		t.Error("yba_list_targets hit the rate limit")
	}
	clk.add(30 * time.Second)
	if out, isErr := read(); isErr {
		t.Errorf("after the window: %s", out)
	}
}

func TestRateLimiterIsPerTarget(t *testing.T) {
	var r rateLimiter
	now := time.Unix(0, 0)
	for i := 0; i < 2; i++ {
		if _, ok := r.allow("a", 2, now); !ok {
			t.Fatal("a rejected early")
		}
	}
	if _, ok := r.allow("a", 2, now); ok {
		t.Error("a over the limit passed")
	}
	if _, ok := r.allow("b", 2, now); !ok {
		t.Error("b rejected for calls to a")
	}
	if _, ok := r.allow("a", 2, now.Add(time.Minute)); !ok {
		t.Error("a rejected after a minute")
	}
}
