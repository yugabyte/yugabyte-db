/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Command yba-mcp manages the targets and the command manifest of the yba-mcp MCP server.
package main

import (
	"encoding/json"
	"flag"
	"fmt"
	"log"
	"os"
	"path/filepath"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

// Version is set at build time.
var Version = "dev"

const usage = `usage:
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
