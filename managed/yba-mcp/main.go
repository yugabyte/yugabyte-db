/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Command yba-mcp is a local MCP server (stdio) that runs yba CLI commands for AI clients.
package main

import (
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"os"
	"os/signal"
	"path/filepath"
	"syscall"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/calllog"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/classes"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/runner"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/server"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

// Version is set at build time.
var Version = "dev"

const usage = `usage:
  yba-mcp serve [--target-file F] [--cli-path P] [--preview] [--call-timeout D]
                [--max-result N] [--call-log F] [--rate-limit N] [--allow-writes]
  yba-mcp targets add <name> <yba-cli config file>
  yba-mcp targets list | remove <name>
  yba-mcp scan --cli-path P --out DIR     (build step: writes the command manifests)
  yba-mcp version`

func main() {
	log.SetFlags(0)
	log.SetPrefix("yba-mcp: ")
	if len(os.Args) < 2 {
		fmt.Fprintln(os.Stderr, usage)
		os.Exit(2)
	}
	switch os.Args[1] {
	case "serve":
		serveCmd(os.Args[2:])
	case "targets":
		targetsCmd(os.Args[2:])
	case "scan":
		scanCmd(os.Args[2:])
	case "version", "--version":
		fmt.Println(Version)
	default:
		fmt.Fprintln(os.Stderr, usage)
		os.Exit(2)
	}
}

// bundledCLI is the yba binary next to yba-mcp in the release package.
func bundledCLI() string {
	exe, err := os.Executable()
	if err != nil {
		return "yba"
	}
	// Through a symlink, os.Executable can name the link; the CLI is next to the real file.
	if real, err := filepath.EvalSymlinks(exe); err == nil {
		exe = real
	}
	return filepath.Join(filepath.Dir(exe), "yba")
}

func serveCmd(args []string) {
	fs := flag.NewFlagSet("serve", flag.ExitOnError)
	cli := fs.String("cli-path", "", "yba CLI binary (default: the one next to yba-mcp)")
	reg := fs.String("target-file", targets.DefaultPath, "target registry file")
	preview := fs.Bool("preview", false, "allow preview commands (YBA_FF_PREVIEW=true)")
	writes := fs.Bool("allow-writes", false, "add yba_run_write; the user confirms each write")
	// Below the 60s request timeout of common MCP clients, so the model gets this server's
	// timeout error, with its filter-flag hint, not a generic client timeout.
	timeout := fs.Duration("call-timeout", 45*time.Second, "per-call timeout")
	maxResult := fs.Int("max-result", 40000, "max size of one tool result, in bytes, "+
		"at least 8000; keep it under the AI client's limit")
	callLog := fs.String("call-log", calllog.DefaultPath, "local log of every tool call; "+
		"empty turns it off")
	rate := fs.Int("rate-limit", 60, "max CLI calls per target per minute in this process; "+
		"0 turns it off")
	_ = fs.Parse(args)
	if *maxResult < server.MinResult {
		log.Fatalf("--max-result must be at least %d", server.MinResult)
	}
	if *timeout <= 0 {
		log.Fatalf("--call-timeout must be more than 0")
	}
	if *cli == "" {
		*cli = bundledCLI()
	}
	logPath := ""
	if *callLog != "" {
		// Before NewHelpHome: log.Fatal skips the deferred removal of the help HOME.
		p, err := targets.ExpandHome(*callLog)
		if err != nil {
			log.Fatal(err)
		}
		logPath = p
	}
	man, err := manifest.Embedded(*preview)
	if err != nil {
		log.Fatal(err)
	}
	if err := checkCLI(*cli, man); err != nil {
		log.Fatal(err)
	}
	cf, err := classes.Load()
	if err != nil {
		log.Fatal(err)
	}
	home, err := server.NewHelpHome()
	if err != nil {
		log.Fatal(err)
	}
	defer os.RemoveAll(home)
	// The read limit only protects memory; the result budget is what the model gets.
	r := runner.New(*cli, *preview, *timeout, 32<<20, 4)
	s := server.New(Version, man, cf, targets.Registry{Path: *reg}, r, home, *maxResult)
	s.RateLimit = *rate
	if *callLog != "" {
		s.CallLog = calllog.New(logPath)
	}
	s.AllowWrites = *writes
	// On SIGINT or SIGTERM, Run returns, so the deferred cleanup of the help HOME runs.
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	if err := s.MCP().Run(ctx, &mcp.StdioTransport{}); err != nil {
		log.Printf("server stopped: %v", err)
	}
}

// checkCLI refuses a CLI whose version differs from the one the manifest was built from:
// the manifest and the reviewed classes would not match the binary.
func checkCLI(cli string, man *manifest.Manifest) error {
	if _, err := os.Stat(cli); err != nil {
		return fmt.Errorf("yba CLI not found: %v; pass --cli-path", err)
	}
	got, err := manifest.CLIVersion(cli)
	if err != nil {
		return err
	}
	if got != man.CLIVersion {
		return fmt.Errorf("%s is version %q, but this yba-mcp was built for %q; "+
			"use the bundled CLI", cli, got, man.CLIVersion)
	}
	return nil
}

func targetsCmd(args []string) {
	fs := flag.NewFlagSet("targets", flag.ExitOnError)
	reg := fs.String("target-file", targets.DefaultPath, "target registry file")
	_ = fs.Parse(args)
	r := targets.Registry{Path: *reg}
	a := fs.Args()
	switch {
	case len(a) == 3 && a[0] == "add":
		if err := r.Add(a[1], a[2]); err != nil {
			log.Fatal(err)
		}
		fmt.Printf("added target %s\n", a[1])
	case len(a) == 2 && a[0] == "remove":
		if err := r.Remove(a[1]); err != nil {
			log.Fatal(err)
		}
	case len(a) == 1 && a[0] == "list":
		ts, err := r.List()
		if err != nil {
			log.Fatal(err)
		}
		b, _ := json.MarshalIndent(ts, "", "  ")
		fmt.Println(string(b))
	default:
		fmt.Fprintln(os.Stderr, usage)
		os.Exit(2)
	}
}

func scanCmd(args []string) {
	fs := flag.NewFlagSet("scan", flag.ExitOnError)
	cli := fs.String("cli-path", "", "yba CLI binary to scan")
	out := fs.String("out", "", "output directory")
	_ = fs.Parse(args)
	if *cli == "" || *out == "" {
		fmt.Fprintln(os.Stderr, usage)
		os.Exit(2)
	}
	clean, prev, err := manifest.ScanBoth(*cli)
	if err != nil {
		log.Fatal(err)
	}
	for name, m := range map[string]*manifest.Manifest{
		manifest.CleanFile: clean, manifest.PreviewFile: prev} {
		b, err := json.MarshalIndent(m, "", " ")
		if err != nil {
			log.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(*out, name), append(b, '\n'), 0o644); err != nil {
			log.Fatal(err)
		}
		fmt.Printf("%s: %d commands, %d issues\n", name, len(m.Commands), len(m.Issues))
	}
}
