/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Command flowtest runs a scripted day-0 flow through yba-mcp, as an MCP client with no AI.
// It starts "yba-mcp serve --allow-writes" over stdio, answers each write confirmation as the
// flow says, and then checks that no YBA_MCP_ secret value is in the call log, the transcript,
// or the server's stderr.
package main

import (
	"context"
	"flag"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"sort"
	"strings"
	"syscall"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

func main() {
	os.Exit(run(os.Args[1:]))
}

func run(argv []string) int {
	fs := flag.NewFlagSet("flowtest", flag.ExitOnError)
	bin := fs.String("yba-mcp", "", "yba-mcp binary (required)")
	flowPath := fs.String("flow", "", "flow file (required)")
	valuesPath := fs.String("values", "", "YAML file of NAME: value; FLOW_<NAME> env wins")
	target := fs.String("target", "", "target name in the target file (required to run)")
	targetFile := fs.String("target-file", "", "target registry; default: the server's")
	cliPath := fs.String("cli-path", "", "yba CLI for the server; default: next to yba-mcp")
	tags := fs.String("tags", "", "comma-separated tags; run untagged steps and these only")
	outDir := fs.String("out", "", "directory for the transcript, stderr, and call log")
	callLog := fs.String("call-log", "", "call log path; default: <out>/calls.log")
	callTimeout := fs.Duration("call-timeout", 2*time.Minute, "max time of one tool call")
	serverTimeout := fs.String("server-call-timeout", "", "--call-timeout of the server")
	secretEnv := fs.String("secret-env", "", "comma-separated env vars that also hold "+
		"secrets to scan for, for example the YSQL password of a config template")
	check := fs.Bool("check", false, "print the values the selected steps need, and exit")
	_ = fs.Parse(argv)
	if *flowPath == "" || (*bin == "" && !*check) {
		fs.Usage()
		return 2
	}
	f, err := LoadFlow(*flowPath)
	if err != nil {
		return fail("%v", err)
	}
	steps := f.Selected(split(*tags))
	if len(steps) == 0 {
		return fail("no steps match --tags %q", *tags)
	}
	if *check {
		printNeeded(f, steps)
		return 0
	}
	if *target == "" {
		return fail("--target is required")
	}
	vals, err := Values(f, *valuesPath, *target, os.Environ())
	if err != nil {
		return fail("%v", err)
	}
	if miss := Missing(steps, vals); len(miss) > 0 {
		return fail("missing values: %s. Set them in --values or as FLOW_<NAME>",
			strings.Join(miss, ", "))
	}
	if *outDir == "" {
		if *outDir, err = os.MkdirTemp("", "yba-mcp-flowtest-"); err != nil {
			return fail("%v", err)
		}
	} else if err := os.MkdirAll(*outDir, 0o700); err != nil {
		return fail("%v", err)
	}
	if *callLog, err = callLogPath(*callLog, *outDir); err != nil {
		return fail("%v", err)
	}
	transcript := filepath.Join(*outDir, "transcript.jsonl")
	stderrPath := filepath.Join(*outDir, "server.stderr")
	fmt.Printf("flow %q, %d steps, RUN_ID=%s, output in %s\n", f.Name, len(steps),
		vals["RUN_ID"], *outDir)

	runErr := runFlow(steps, vals, serveArgs(f, *targetFile, *cliPath, *callLog,
		*serverTimeout), *bin, transcript, stderrPath, *callTimeout)

	secrets, short := SecretValues(os.Environ())
	for _, n := range split(*secretEnv) {
		if v := os.Getenv(n); len(v) >= minSecretLen {
			secrets[n] = v
		} else {
			short = append(short, n)
		}
	}
	if len(short) > 0 {
		fmt.Printf("not scanned (unset or under %d chars): %s\n", minSecretLen,
			strings.Join(short, ", "))
	}
	files := []string{transcript, stderrPath}
	files = append(files, rotated(*callLog)...)
	// A missing log is skipped by the scan, so a run that wrote none must not pass.
	if _, err := os.Stat(*callLog); err != nil && runErr == nil {
		return fail("the server wrote no call log at %s: %v", *callLog, err)
	}
	leaks, err := ScanFiles(files, secrets)
	if err != nil {
		return fail("secret scan: %v", err)
	}
	fmt.Printf("secret scan: %d values in %d files\n", len(secrets), len(files))
	for _, l := range leaks {
		fmt.Printf("LEAK %s\n", l)
	}
	switch {
	case runErr != nil:
		return fail("flow failed: %v", runErr)
	case len(leaks) > 0:
		return fail("flow passed, but %d secret values leaked", len(leaks))
	}
	fmt.Println("PASS")
	return 0
}

func serveArgs(f *Flow, targetFile, cliPath, callLog, timeout string) []string {
	a := []string{"serve", "--allow-writes", "--call-log", callLog}
	if f.Preview {
		a = append(a, "--preview")
	}
	if targetFile != "" {
		a = append(a, "--target-file", targetFile)
	}
	if cliPath != "" {
		a = append(a, "--cli-path", cliPath)
	}
	if timeout != "" {
		a = append(a, "--call-timeout", timeout)
	}
	return a
}

// runFlow starts the server over stdio and runs steps on it.
func runFlow(steps []Step, vals map[string]string, args []string, bin,
	transcript, stderrPath string, callTimeout time.Duration) error {
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	tf, err := os.OpenFile(transcript, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	defer tf.Close()
	ef, err := os.OpenFile(stderrPath, os.O_WRONLY|os.O_CREATE|os.O_TRUNC, 0o600)
	if err != nil {
		return err
	}
	defer ef.Close()
	cmd := exec.Command(bin, args...)
	cmd.Stderr = ef
	conf := &Confirmer{}
	c := mcp.NewClient(&mcp.Implementation{Name: "yba-mcp-flowtest", Version: "0"},
		conf.Options())
	cs, err := c.Connect(ctx, &mcp.CommandTransport{Command: cmd}, nil)
	if err != nil {
		return fmt.Errorf("start %s: %v (see %s)", bin, err, stderrPath)
	}
	defer cs.Close()
	r := &Runner{Session: cs, Confirm: conf, Values: vals, Log: os.Stdout, Transcript: tf,
		CallTimeout: callTimeout}
	return r.Run(ctx, steps)
}

// callLogPath returns the call log path, with "~/" expanded as the server does. The default,
// <out>/calls.log, is cleared first: the server appends, and an earlier run's log in this
// folder would fail the scan.
func callLogPath(p, outDir string) (string, error) {
	if p != "" {
		return targets.ExpandHome(p)
	}
	p = filepath.Join(outDir, "calls.log")
	for _, f := range rotated(p) {
		_ = os.Remove(f)
	}
	return p, nil
}

// rotated returns the call log and its rotated files.
func rotated(path string) []string {
	out := []string{path}
	for i := 1; i <= 4; i++ {
		out = append(out, fmt.Sprintf("%s.%d", path, i))
	}
	return out
}

func printNeeded(f *Flow, steps []Step) {
	fmt.Printf("flow %q (preview=%t)\n", f.Name, f.Preview)
	needed := Needed(steps)
	tags := make([]string, 0, len(needed))
	for t := range needed {
		tags = append(tags, t)
	}
	sort.Strings(tags)
	for _, t := range tags {
		label := t
		if label == "" {
			label = "(untagged)"
		}
		var names []string
		for _, n := range needed[t] {
			if d, ok := f.Defaults[n]; ok {
				n += " (default " + d + ")"
			}
			names = append(names, n)
		}
		if len(names) == 0 {
			names = []string{"(none)"}
		}
		fmt.Printf("  %s: %s\n", label, strings.Join(names, ", "))
	}
}

func split(s string) []string {
	var out []string
	for _, p := range strings.Split(s, ",") {
		if p = strings.TrimSpace(p); p != "" {
			out = append(out, p)
		}
	}
	return out
}

func fail(format string, a ...any) int {
	fmt.Fprintf(os.Stderr, "flowtest: "+format+"\n", a...)
	return 1
}
