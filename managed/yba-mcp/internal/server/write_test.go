/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"context"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/calllog"
)

const testTask = "0e5c3b4e-1111-2222-3333-444455556666"

// writeCLI is a fake CLI that writes its argv to the file ran and prints a task.
func writeCLI(ran string) string {
	return `echo "$*" > ` + ran + `; echo '[{"taskUUID":"` + testTask +
		`","resourceUUID":"0e5c3b4e-aaaa-bbbb-cccc-ddddeeeeffff"}]'`
}

// answers is a client elicitation handler that gives one action and keeps each message.
type answers struct {
	action string
	mu     sync.Mutex
	msgs   []string
}

func (a *answers) opts() *mcp.ClientOptions {
	return &mcp.ClientOptions{ElicitationHandler: func(_ context.Context,
		r *mcp.ElicitRequest) (*mcp.ElicitResult, error) {
		a.mu.Lock()
		defer a.mu.Unlock()
		a.msgs = append(a.msgs, r.Params.Message)
		return &mcp.ElicitResult{Action: a.action}, nil
	}}
}

func (a *answers) count() int {
	a.mu.Lock()
	defer a.mu.Unlock()
	return len(a.msgs)
}

func ranCLI(t *testing.T, ran string) bool {
	t.Helper()
	_, err := os.Stat(ran)
	return err == nil
}

var awsCreate = map[string]any{"target": "local", "command": []any{"provider", "aws", "create"},
	"flags": map[string]any{"name": "p1", "custom-ssh-keypair-file-path": "/home/u/.ssh/my key",
		"skip-ssh-keypair-validation": true}}

func TestRunWriteOffByDefault(t *testing.T) {
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	cs := sessionWith(t, writeCLI(ran), sessOpts{client: a.opts()})
	res, err := cs.ListTools(context.Background(), nil)
	if err != nil {
		t.Fatal(err)
	}
	for _, tl := range res.Tools {
		if tl.Name == "yba_run_write" {
			t.Error("yba_run_write is listed without --allow-writes")
		}
	}
	r, err := cs.CallTool(context.Background(), &mcp.CallToolParams{Name: "yba_run_write",
		Arguments: awsCreate})
	if (err == nil && !r.IsError) || ranCLI(t, ran) || a.count() != 0 {
		t.Errorf("write ran or asked without --allow-writes: %v %+v", err, r)
	}
}

func TestRunWriteAnnotations(t *testing.T) {
	cs := sessionWith(t, `echo x`, sessOpts{writes: true})
	res, err := cs.ListTools(context.Background(), nil)
	if err != nil {
		t.Fatal(err)
	}
	for _, tl := range res.Tools {
		if tl.Name != "yba_run_write" {
			continue
		}
		an := tl.Annotations
		if an.ReadOnlyHint || an.DestructiveHint == nil || !*an.DestructiveHint {
			t.Errorf("annotations: %+v", an)
		}
		return
	}
	t.Error("yba_run_write is not listed with --allow-writes")
}

// Both the 2026-07-28 input_required round trip and the SDK's elicitation for older clients.
func TestRunWriteConfirmedRuns(t *testing.T) {
	for _, proto := range []string{"", "2025-11-25"} {
		ran := filepath.Join(t.TempDir(), "ran")
		a := &answers{action: "accept"}
		cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: a.opts(),
			proto: proto})
		out, isErr := call(t, cs, "yba_run_write", awsCreate)
		if isErr || !strings.Contains(out, "task "+testTask) ||
			!strings.Contains(out, "yba_get_task") {
			t.Errorf("proto %q: result %t\n%s", proto, isErr, out)
		}
		b, _ := os.ReadFile(ran)
		argv := string(b)
		if !strings.HasPrefix(argv, "provider aws create ") ||
			!strings.Contains(argv, " --wait=false") || !strings.Contains(argv, " --config ") ||
			!strings.Contains(argv, "-o json") {
			t.Errorf("proto %q: argv %q", proto, argv)
		}
		if a.count() != 1 {
			t.Fatalf("proto %q: %d confirmations", proto, a.count())
		}
		msg := a.msgs[0]
		for _, want := range []string{
			"target local (http://h:9000)",
			"yba provider aws create ",
			"--wait=false",
			"\n  --custom-ssh-keypair-file-path \"/home/u/.ssh/my key\" (reads a local file",
			"skip a safety check:\n  --skip-ssh-keypair-validation=true\n",
		} {
			if !strings.Contains(msg, want) {
				t.Errorf("proto %q: confirmation lacks %q:\n%s", proto, want, msg)
			}
		}
	}
}

// A write gets only the YBA_MCP_ secrets that its create reads, under their CLI names; the
// user sees the names only.
func TestRunWriteGetsSecrets(t *testing.T) {
	t.Setenv("YBA_MCP_AWS_SECRET_ACCESS_KEY", "sk-BY-REFERENCE")
	t.Setenv("YBA_MCP_VAULT_TOKEN", "vt-BY-REFERENCE")
	t.Setenv("AWS_SECRET_ACCESS_KEY", "inherited")
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	cs := sessionWith(t, `echo "key=$AWS_SECRET_ACCESS_KEY vault=$VAULT_TOKEN" > `+ran+
		`.env; `+writeCLI(ran), sessOpts{writes: true, client: a.opts()})
	if out, isErr := call(t, cs, "yba_run_write", awsCreate); isErr {
		t.Fatalf("write failed:\n%s", out)
	}
	if b, _ := os.ReadFile(ran + ".env"); string(b) != "key=sk-BY-REFERENCE vault=\n" {
		t.Errorf("CLI env %q", b)
	}
	universe := map[string]any{"target": "local", "command": []any{"universe", "create"},
		"flags": map[string]any{"name": "u1"}}
	if out, isErr := call(t, cs, "yba_run_write", universe); isErr {
		t.Fatalf("universe create failed:\n%s", out)
	}
	if b, _ := os.ReadFile(ran + ".env"); string(b) != "key= vault=\n" {
		t.Errorf("universe create CLI env %q", b)
	}
	if a.count() != 2 {
		t.Fatalf("%d confirmations", a.count())
	}
	if msg := a.msgs[0]; !strings.Contains(msg, "YBA_MCP_AWS_SECRET_ACCESS_KEY") ||
		strings.Contains(msg, "VAULT") || strings.Contains(msg, "BY-REFERENCE") {
		t.Errorf("confirmation:\n%s", msg)
	}
	if msg := a.msgs[1]; strings.Contains(msg, "YBA_MCP_") ||
		strings.Contains(msg, "Secret variables") {
		t.Errorf("universe create confirmation names secrets:\n%s", msg)
	}
}

// A target at its rate limit asks nothing and says when to retry. A write takes its slot
// when it asks, so a read after the ask cannot make the confirmed write fail.
func TestRunWriteRateLimit(t *testing.T) {
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	o := a.opts()
	o.MultiRoundTrip = &mcp.MultiRoundTripOptions{Disabled: true}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: o,
		setup: func(s *Server, _ *mcp.Server) { s.RateLimit = 1 }})
	ctx := context.Background()
	res, err := cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write",
		Arguments: awsCreate})
	if err != nil || !res.NeedsInput() {
		t.Fatalf("first round: %v %+v", err, res)
	}
	if out, isErr := call(t, cs, "yba_run_read",
		map[string]any{"command": []any{"universe", "list"}}); !isErr ||
		!strings.Contains(out, "Try again in") {
		t.Errorf("read over the limit: %t %q", isErr, out)
	}
	res, err = cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write",
		Arguments: awsCreate, RequestState: res.RequestState,
		InputResponses: mcp.InputResponseMap{confirmID: &mcp.ElicitResult{Action: "accept"}}})
	if err != nil || res.IsError || !ranCLI(t, ran) {
		t.Fatalf("the confirmed write did not run: %v %q", err, resultText(res))
	}
	if err := os.Remove(ran); err != nil {
		t.Fatal(err)
	}
	res, err = cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write",
		Arguments: awsCreate})
	if err != nil || !res.IsError || res.NeedsInput() ||
		!strings.Contains(resultText(res), "Try again in") || ranCLI(t, ran) {
		t.Errorf("a write over the limit asked or ran: %v %+v", err, res)
	}
}

// A client cancel after the user accepted does not kill the write: the CLI runs to its end
// and the call log says ran.
func TestRunWriteSurvivesCancel(t *testing.T) {
	dir := t.TempDir()
	ran, log := filepath.Join(dir, "ran"), filepath.Join(dir, "calls.log")
	started := filepath.Join(dir, "started")
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	o := &mcp.ClientOptions{ElicitationHandler: func(context.Context,
		*mcp.ElicitRequest) (*mcp.ElicitResult, error) {
		// Cancel once the CLI has started, like a client timeout during the write.
		go func() {
			for i := 0; i < 200; i++ {
				if _, err := os.Stat(started); err == nil {
					cancel()
					return
				}
				time.Sleep(10 * time.Millisecond)
			}
		}()
		return &mcp.ElicitResult{Action: "accept"}, nil
	}}
	cs := sessionWith(t, `touch `+started+`; sleep 0.5; `+writeCLI(ran),
		sessOpts{writes: true, client: o, proto: "2025-11-25",
			setup: func(s *Server, _ *mcp.Server) { s.CallLog = calllog.New(log) }})
	if _, err := cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write",
		Arguments: awsCreate}); err == nil {
		t.Fatal("the cancelled call returned no error")
	}
	for i := 0; i < 300 && !ranCLI(t, log); i++ {
		time.Sleep(10 * time.Millisecond)
	}
	if !ranCLI(t, ran) {
		t.Fatal("the cancel killed the CLI")
	}
	es := readLog(t, log)
	if e := es[len(es)-1]; e.Status != calllog.StatusRan || e.ExitCode == nil ||
		*e.ExitCode != 0 {
		t.Errorf("call log: %+v", e)
	}
}

// Relative local paths become absolute before the user sees them, and the CLI gets the same
// path. Other path-like flags stay as given.
func TestRunWriteAbsolutePaths(t *testing.T) {
	wd, err := os.Getwd()
	if err != nil {
		t.Fatal(err)
	}
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: a.opts()})
	aws := map[string]any{"target": "local", "command": []any{"provider", "aws", "create"},
		"flags": map[string]any{"name": "p1", "custom-ssh-keypair-file-path": "keys/../k.pem"}}
	k8s := map[string]any{"target": "local",
		"command": []any{"provider", "kubernetes", "create"}, "flags": map[string]any{
			"name": "k1", "region": []any{"region-name=r1::config-file-path=kube.yaml"}}}
	vault := map[string]any{"target": "local",
		"command": []any{"ear", "hashicorp-vault", "create"},
		"flags":   map[string]any{"name": "v1", "mount-path": "transit/"}}
	for _, c := range []struct {
		args map[string]any
		want string
	}{
		{aws, "--custom-ssh-keypair-file-path=" + filepath.Join(wd, "k.pem")},
		{k8s, "--region=region-name=r1::config-file-path=" + filepath.Join(wd, "kube.yaml")},
		{vault, "--mount-path=transit/"},
	} {
		if out, isErr := call(t, cs, "yba_run_write", c.args); isErr {
			t.Fatalf("%v: %s", c.args["command"], out)
		}
		b, _ := os.ReadFile(ran)
		if !strings.Contains(string(b), c.want+" ") {
			t.Errorf("argv %q lacks %q", b, c.want)
		}
		if msg := a.msgs[len(a.msgs)-1]; !strings.Contains(msg, c.want) {
			t.Errorf("confirmation lacks %q:\n%s", c.want, msg)
		}
	}
}

// The confirmation binds the absolute path: an answer after the working dir changed runs
// nothing.
func TestRunWriteBindsAbsolutePath(t *testing.T) {
	ran := filepath.Join(t.TempDir(), "ran")
	o := (&answers{action: "accept"}).opts()
	o.MultiRoundTrip = &mcp.MultiRoundTripOptions{Disabled: true}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: o})
	args := map[string]any{"target": "local", "command": []any{"provider", "aws", "create"},
		"flags": map[string]any{"name": "p1", "custom-ssh-keypair-file-path": "k.pem"}}
	ctx := context.Background()
	res, err := cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write", Arguments: args})
	if err != nil || !res.NeedsInput() {
		t.Fatalf("first round: %v %+v", err, res)
	}
	t.Chdir(t.TempDir())
	res, err = cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write", Arguments: args,
		RequestState: res.RequestState, InputResponses: mcp.InputResponseMap{
			confirmID: &mcp.ElicitResult{Action: "accept"}}})
	if err != nil || !res.IsError || ranCLI(t, ran) {
		t.Errorf("an answer for another file ran: %v %q", err, resultText(res))
	}
}

// The user sees where each secret goes, and a pinned YBA_MCP_VAULT_ADDR refuses another host.
func TestRunWriteSecretEndpoints(t *testing.T) {
	t.Setenv("YBA_MCP_VAULT_TOKEN", "vt-BY-REFERENCE")
	t.Setenv("YBA_MCP_AZURE_STORAGE_SAS_TOKEN", "sas-BY-REFERENCE")
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: a.opts()})
	vault := func(addr string) map[string]any {
		f := map[string]any{"name": "v1"}
		if addr != "" {
			f["vault-address"] = addr
		}
		return map[string]any{"target": "local",
			"command": []any{"ear", "hashicorp-vault", "create"}, "flags": f}
	}
	azure := map[string]any{"target": "local", "command": []any{"storage-config", "azure",
		"create"}, "flags": map[string]any{"name": "a1",
		"backup-location": "https://acct.blob.core.windows.net/c"}}
	for _, c := range []struct {
		args map[string]any
		want string
	}{
		{vault("https://evil.example:8200"),
			"\n  VAULT_TOKEN goes to --vault-address https://evil.example:8200\n"},
		{azure, "\n  AZURE_STORAGE_SAS_TOKEN goes to --backup-location " +
			"https://acct.blob.core.windows.net/c\n"},
	} {
		if out, isErr := call(t, cs, "yba_run_write", c.args); isErr {
			t.Fatalf("%v: %s", c.args["command"], out)
		}
		if msg := a.msgs[len(a.msgs)-1]; !strings.Contains(msg, c.want) ||
			strings.Contains(msg, "BY-REFERENCE") {
			t.Errorf("confirmation lacks %q:\n%s", c.want, msg)
		}
	}

	t.Setenv("YBA_MCP_VAULT_ADDR", "https://vault.corp:8200")
	asked := a.count()
	out, isErr := call(t, cs, "yba_run_write", vault("https://evil.example:8200"))
	if !isErr || !strings.Contains(out, "differs from YBA_MCP_VAULT_ADDR") ||
		a.count() != asked {
		t.Errorf("another vault host: %t %q", isErr, out)
	}
	for _, addr := range []string{"https://vault.corp:8200/", ""} {
		if out, isErr := call(t, cs, "yba_run_write", vault(addr)); isErr {
			t.Errorf("vault address %q: %s", addr, out)
		}
	}
	if msg := a.msgs[len(a.msgs)-1]; !strings.Contains(msg,
		"\n  VAULT_TOKEN goes to the address in YBA_MCP_VAULT_ADDR\n") {
		t.Errorf("confirmation with no --vault-address:\n%s", msg)
	}
}

// A write stopped after the CLI started may have reached YBA, so the error says to check first.
func TestRunWriteCancelHint(t *testing.T) {
	var srv *Server
	sessionWith(t, `exec sleep 5`, sessOpts{writes: true,
		setup: func(s *Server, _ *mcp.Server) { srv = s }})
	tg, err := srv.targets.Pick("local")
	if err != nil {
		t.Fatal(err)
	}
	for _, write := range []bool{true, false} {
		ctx, cancel := context.WithCancel(context.Background())
		time.AfterFunc(200*time.Millisecond, cancel)
		_, _, errRes := srv.execWarn(ctx, tg, []string{"universe", "create"}, write)
		if errRes == nil {
			t.Fatalf("write=%t: a cancelled run worked", write)
		}
		if got := strings.Contains(resultText(errRes), writeTimeoutHint); got != write {
			t.Errorf("write=%t: hint %t in %q", write, got, resultText(errRes))
		}
	}
}

func TestRunWriteDeclinedRunsNothing(t *testing.T) {
	for _, action := range []string{"decline", "cancel"} {
		ran := filepath.Join(t.TempDir(), "ran")
		a := &answers{action: action}
		cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: a.opts()})
		out, isErr := call(t, cs, "yba_run_write", awsCreate)
		if !isErr || !strings.Contains(out, "Nothing ran") || ranCLI(t, ran) || a.count() != 1 {
			t.Errorf("%s: %t %q", action, isErr, out)
		}
	}
}

func TestRunWriteNeedsElicitation(t *testing.T) {
	for _, proto := range []string{"", "2025-11-25"} {
		ran := filepath.Join(t.TempDir(), "ran")
		cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, proto: proto})
		out, isErr := call(t, cs, "yba_run_write", awsCreate)
		if !isErr || !strings.Contains(out, "does not support elicitation") || ranCLI(t, ran) {
			t.Errorf("proto %q: %t %q", proto, isErr, out)
		}
	}
}

func TestRunWriteRejects(t *testing.T) {
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: a.opts()})
	aws := []any{"provider", "aws", "create"}
	cases := []struct {
		args map[string]any
		want string
	}{
		{map[string]any{"command": []any{"universe", "list"}}, "class read"},
		{map[string]any{"command": []any{"ha", "describe"}}, "class denied"},
		{map[string]any{"command": []any{"universe", "delete"},
			"flags": map[string]any{"name": "u1"}}, "outside the Phase 1 scope"},
		{map[string]any{"command": aws, "flags": map[string]any{"name": "p1",
			"secret-access-key": "SECRET-1"}}, "takes a secret"},
		{map[string]any{"command": aws, "flags": map[string]any{"wait": true}}, "not allowed"},
		{map[string]any{"command": aws, "flags": map[string]any{"nope": "x"}}, "not allowed"},
		{map[string]any{"target": "", "command": aws, "flags": map[string]any{"name": "p1"}},
			"needs 'target'"},
	}
	for _, c := range cases {
		if _, ok := c.args["target"]; !ok {
			c.args["target"] = "local"
		}
		out, isErr := call(t, cs, "yba_run_write", c.args)
		if !isErr || !strings.Contains(out, c.want) || strings.Contains(out, "SECRET-1") {
			t.Errorf("%v: got %q (isError=%t), want %q", c.args, out, isErr, c.want)
		}
	}
	if ranCLI(t, ran) || a.count() != 0 {
		t.Errorf("a refused write ran or asked the user: %d confirmations", a.count())
	}
}

// The answer is bound to the call that the user saw, and runs it once. A client that sends
// accept for other flags, with a made-up state, or twice, runs nothing.
func TestRunWriteBindsConfirmation(t *testing.T) {
	ran := filepath.Join(t.TempDir(), "ran")
	a := &answers{action: "accept"}
	o := a.opts()
	o.MultiRoundTrip = &mcp.MultiRoundTripOptions{Disabled: true}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: o})
	ctx := context.Background()
	ask := func() string {
		res, err := cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write",
			Arguments: awsCreate})
		if err != nil || !res.NeedsInput() || res.RequestState == "" {
			t.Fatalf("first round: %v %+v", err, res)
		}
		if _, ok := res.InputRequests[confirmID].(*mcp.ElicitParams); !ok {
			t.Fatalf("input requests: %+v", res.InputRequests)
		}
		return res.RequestState
	}
	answer := func(args map[string]any, state string) (string, bool) {
		res, err := cs.CallTool(ctx, &mcp.CallToolParams{Name: "yba_run_write",
			Arguments: args, RequestState: state, InputResponses: mcp.InputResponseMap{
				confirmID: &mcp.ElicitResult{Action: "accept"}}})
		if err != nil {
			t.Fatal(err)
		}
		return resultText(res), res.IsError
	}
	other := map[string]any{"target": "local", "command": []any{"provider", "aws", "create"},
		"flags": map[string]any{"name": "p2"}}
	if out, isErr := answer(other, ask()); !isErr || ranCLI(t, ran) {
		t.Errorf("accept for other flags ran: %q", out)
	}
	state := ask()
	if out, isErr := answer(awsCreate, "made-up"); !isErr || ranCLI(t, ran) {
		t.Errorf("accept with a made-up state ran: %q", out)
	}
	if out, isErr := answer(awsCreate, state); isErr || !ranCLI(t, ran) {
		t.Fatalf("accept for the asked call did not run: %q", out)
	}
	if err := os.Remove(ran); err != nil {
		t.Fatal(err)
	}
	if out, isErr := answer(awsCreate, state); !isErr || ranCLI(t, ran) {
		t.Errorf("a replayed answer ran again: %q", out)
	}
	if a.count() != 0 {
		t.Errorf("the client was asked with multi round trip off: %d", a.count())
	}
}

// A template that names more local files is refused before the user is asked.
func TestRunWriteTemplateFiles(t *testing.T) {
	dir := t.TempDir()
	ran := filepath.Join(dir, "ran")
	a := &answers{action: "accept"}
	cs := sessionWith(t, writeCLI(ran), sessOpts{writes: true, client: a.opts()})
	write := func(name, body string) map[string]any {
		p := filepath.Join(dir, name)
		if err := os.WriteFile(p, []byte(body), 0o600); err != nil {
			t.Fatal(err)
		}
		return map[string]any{"target": "local", "command": []any{"universe", "create"},
			"flags": map[string]any{"name": "u1", "config-template": p}}
	}
	for _, c := range []struct{ name, body string }{
		{"k8s.yaml", "Kubernetes-Universe-Overrides-File-Path: /etc/passwd\n"},
		{"az.json", `{"kubernetes-az-overrides-file-path": ["az1=/etc/hosts"]}`},
		{"t.toml", "name = 'u1'\n"},
	} {
		out, isErr := call(t, cs, "yba_run_write", write(c.name, c.body))
		if !isErr || !strings.Contains(out, "Nothing ran") || ranCLI(t, ran) ||
			a.count() != 0 {
			t.Errorf("%s: %t %s", c.name, isErr, out)
		}
	}
	if out, isErr := call(t, cs, "yba_run_write",
		write("ok.yaml", "ysql-password: pw\n")); isErr || !ranCLI(t, ran) {
		t.Errorf("plain template: %s", out)
	}
}

// A write passes on a CLI warning, cuts a big output as text with no "call again" note, and
// over the output cap says that the write ran.
func TestRunWriteOutput(t *testing.T) {
	a := &answers{action: "accept"}
	big := `echo 'warning: tag not applied' >&2; printf '['; ` +
		`for i in $(seq 1 3000); do printf '{"n":%d},' $i; done; echo '{"n":0}]'`
	cs := sessionWith(t, big, sessOpts{writes: true, client: a.opts()})
	out, isErr := call(t, cs, "yba_run_write", awsCreate)
	if isErr || !strings.Contains(out, "the CLI also printed: warning: tag not applied") ||
		!strings.Contains(out, "do not run the write again") ||
		strings.Contains(out, "offset") || strings.Contains(out, "output_id") {
		t.Errorf("big write output: %t\n%s", isErr, out[:min(len(out), 600)])
	}
	cs = sessionWith(t, big, sessOpts{writes: true, client: a.opts(),
		setup: func(s *Server, _ *mcp.Server) { s.run.OutputCap = 1000 }})
	out, isErr = call(t, cs, "yba_run_write", awsCreate)
	if !isErr || !strings.Contains(out, "the write ran") ||
		strings.Contains(out, "filter flags") {
		t.Errorf("write over the cap: %t %s", isErr, out)
	}
}

func TestQuoteArgKeepsOneLine(t *testing.T) {
	if got := quoteArg("u1\nyba universe list"); strings.Contains(got, "\n") {
		t.Errorf("quoted: %q", got)
	}
	if got := quoteArg("--name=u1"); got != "--name=u1" {
		t.Errorf("plain arg quoted: %q", got)
	}
}

// Compact JSON under the budget can be over it once indented. Then the write output is cut as
// text too, never paged or outlined with a call-again note.
func TestFitWriteIndentedOverBudget(t *testing.T) {
	budget := 4000
	for _, out := range []string{
		`[` + strings.Repeat(`{"n":1,"m":[2,3]},`, 150) + `{"n":0}]`,
		`{"a":[` + strings.Repeat(`{"n":1,"m":[2,3]},`, 150) + `{"n":0}]}`,
	} {
		if len(out) >= budget-400 {
			t.Fatalf("test output is %d bytes; it must be under the budget", len(out))
		}
		got := fitWrite(out, "the write ran. ", budget)
		if !strings.Contains(got, "do not run the write again") ||
			strings.Contains(got, "offset") || strings.Contains(got, "fields") ||
			len(got) > budget {
			t.Errorf("%.20s...: %d bytes\n%.300s", out, len(got), got)
		}
	}
	if got := fitWrite(`{"n":1}`, "the write ran. ", budget); strings.Contains(got, "cut") {
		t.Errorf("small output cut: %s", got)
	}
}
