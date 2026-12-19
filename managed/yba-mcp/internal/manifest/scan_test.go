/*
 * Copyright (c) YugabyteDB, Inc.
 */

package manifest

import (
	"os"
	"path/filepath"
	"strings"
	"testing"
)

const helpFixture = `Describe a universe

Usage:
  yba universe describe [flags]

Aliases:
  describe, get

Universe Operation Commands
  backup         Manage backups

Additional Commands:
  tree           Visualize the command tree

Flags:
  -n, --name string        [Required] The name.
      --dry-run            Dry run. (default false)
      --gflags string      First line
                           second line
  -h, --help               help for describe

Global Flags:
  -a, --apiToken string    YugabyteDB Anywhere api token.
`

func TestParseHelp(t *testing.T) {
	h, bad, err := parseHelp(helpFixture)
	if err != nil {
		t.Fatal(err)
	}
	if len(bad) != 0 {
		t.Fatalf("bad lines: %v", bad)
	}
	if strings.Join(h.aliases, ",") != "describe,get" {
		t.Errorf("aliases: %v", h.aliases)
	}
	if strings.Join(h.subcmds, ",") != "backup,tree" {
		t.Errorf("subcommands (grouped headers): %v", h.subcmds)
	}
	if len(h.local) != 4 || h.local[0].Type != "string" || h.local[0].Short != "n" {
		t.Fatalf("local flags: %+v", h.local)
	}
	if h.local[1].Type != "bool" || !h.local[1].TypeInferred {
		t.Errorf("dry-run should be inferred bool: %+v", h.local[1])
	}
	if !strings.Contains(h.local[2].Description, "second line") || h.multiline != 1 {
		t.Errorf("multi-line description: %+v", h.local[2])
	}
	if len(h.global) != 1 || h.global[0].Name != "apiToken" {
		t.Errorf("global flags: %+v", h.global)
	}
}

func TestParseComplete(t *testing.T) {
	es := parseComplete("--name\t[Required] x\n--help\thelp\n:4\n")
	if len(es) != 2 || es[0].value != "--name" || es[1].desc != "help" {
		t.Fatalf("got %+v", es)
	}
}

func TestResolveAliases(t *testing.T) {
	m := &Manifest{Commands: []Command{
		{Path: []string{}},
		{Path: []string{"universe"}, Aliases: []string{"u"}},
		{Path: []string{"universe", "describe"}, Aliases: []string{"get"}, Leaf: true},
	}}
	ix := NewIndex(m)
	c, err := ix.Resolve([]string{"u", "get"})
	if err != nil || Key(c.Path) != "universe describe" {
		t.Fatalf("got %v, %v", c, err)
	}
	if _, err := ix.Resolve([]string{"universe", "nope"}); err == nil {
		t.Error("expected unknown command")
	}
	if _, err := ix.Resolve(nil); err == nil {
		t.Error("expected empty path error")
	}
}

// A leaf keeps the flags that its parent group passes down, but not the root flags.
func TestInheritedFlags(t *testing.T) {
	m, err := Embedded(false)
	if err != nil {
		t.Skipf("no embedded manifest (run 'make manifest'): %v", err)
	}
	c, err := NewIndex(m).Resolve([]string{"provider", "aws", "describe"})
	if err != nil {
		t.Fatal(err)
	}
	var name, host bool
	for _, f := range c.Flags {
		name = name || f.Name == "name"
		host = host || f.Name == "host"
	}
	if !name || host {
		t.Errorf("provider aws describe flags: %+v; want --name and no --host", c.Flags)
	}
}

// fakeCLI writes a shell script that answers the scanner like a CLI with one leaf,
// "describe", that has a required --version flag. The call that matches the shell pattern
// fail exits 1.
// fakeCLI emulates cobra. The call that matches fail exits 1. With ownHost, describe declares
// its own --host, which shadows the root --host.
func fakeCLI(t *testing.T, fail string, ownHost bool) string {
	t.Helper()
	own := ""
	if ownHost {
		own = `  printf '      --host string      Own host.\n'
`
	}
	script := `#!/bin/sh
case "$*" in ` + fail + `) echo "Error: boom from the CLI" >&2; exit 1 ;; esac
case "$*" in
"--version") echo "yba version: 1.0" ;;
"__complete ") printf 'describe\tDescribe\n:4\n' ;;
"--help") printf 'Usage:\n  yba [command]\n\nAvailable Commands:\n  describe    Describe\n\n'
  printf 'Flags:\n  -v, --version         version for yba\n      --host string     Host.\n' ;;
"__complete describe ") printf ':4\n' ;;
"describe --help")
  printf 'Usage:\n  yba describe [flags]\n\nFlags:\n'
  printf '  -v, --version string   [Required] The version.\n'
` + own + `  printf '\n'
  printf 'Global Flags:\n      --host string     Host.\n' ;;
"__complete describe --") printf -- '--version\t[Required] The version.\n:4\n' ;;
*) printf -- '--help\thelp\n--host\tHost.\n:4\n' ;;
esac
`
	p := filepath.Join(t.TempDir(), "yba")
	if err := os.WriteFile(p, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return p
}

func TestScanKeepsLeafVersionFlag(t *testing.T) {
	m, err := Scan(fakeCLI(t, "no-such-call", false), false)
	if err != nil {
		t.Fatal(err)
	}
	c, err := NewIndex(m).Resolve([]string{"describe"})
	if err != nil {
		t.Fatal(err)
	}
	if len(c.Flags) != 1 || c.Flags[0].Name != "version" || !c.Flags[0].Required {
		t.Errorf("describe flags: %+v; want a required --version", c.Flags)
	}
	for _, g := range m.GlobalFlags {
		if g.Name == "version" {
			t.Errorf("--version is in the global flags: %+v", m.GlobalFlags)
		}
	}
}

func TestScanFailsWhenCLIRunFails(t *testing.T) {
	for fail, want := range map[string]string{
		`"describe --help"`:                 "describe: --help failed",
		`"__complete describe --version="*`: "describe: __complete -- with required flags",
	} {
		if _, err := Scan(fakeCLI(t, fail, false), false); err == nil ||
			!strings.Contains(err.Error(), want) ||
			!strings.Contains(err.Error(), "boom from the CLI") {
			t.Errorf("%s: err = %v; want %q", fail, err, want)
		}
	}
}

// A leaf flag that shadows a root flag is the leaf's own flag, so it stays in the manifest.
func TestScanKeepsLeafFlagThatShadowsRootFlag(t *testing.T) {
	m, err := Scan(fakeCLI(t, "no-such-call", true), false)
	if err != nil {
		t.Fatal(err)
	}
	c, err := NewIndex(m).Resolve([]string{"describe"})
	if err != nil {
		t.Fatal(err)
	}
	var names []string
	for _, f := range c.Flags {
		names = append(names, f.Name)
	}
	if strings.Join(names, ",") != "host,version" {
		t.Errorf("describe flags: %v; want host,version", names)
	}
}

func TestParseHelpReportsScannerError(t *testing.T) {
	long := "Flags:\n  --x string  " + strings.Repeat("a", 2<<20) + "\n"
	if _, _, err := parseHelp(long); err == nil {
		t.Error("a help line over the buffer did not return an error")
	}
}

func TestSecretVars(t *testing.T) {
	t.Setenv("YBA_MCP_VAULT_TOKEN", "t")
	t.Setenv("YBA_MCP_AWS_SECRET_ACCESS_KEY", "k")
	t.Setenv("YBA_MCP_AWS_SESSION_TOKEN", "not-sent-by-the-cli")
	t.Setenv("VAULT_TOKEN", "inherited")
	vault := []string{"ear", "hashicorp-vault", "create", "--name=v"}
	if got := strings.Join(SecretVars(vault), ","); got != "YBA_MCP_VAULT_TOKEN" {
		t.Errorf("SecretVars(vault create) = %s; want YBA_MCP_VAULT_TOKEN", got)
	}
	// A create gets only the variables its CLI code reads; one that reads none gets none.
	s3 := []string{"storage-config", "s3", "create"}
	if got := strings.Join(SecretVars(s3), ","); got != "YBA_MCP_AWS_SECRET_ACCESS_KEY" {
		t.Errorf("SecretVars(s3 create) = %s", got)
	}
	if got := SecretVars([]string{"universe", "create"}); len(got) != 0 {
		t.Errorf("SecretVars(universe create) = %v; want none", got)
	}
	env := strings.Join(CleanEnv(CommandSecrets(s3)), "\n")
	if strings.Contains(env, "VAULT_TOKEN") || !strings.Contains(env, "AWS_SECRET_ACCESS_KEY=k") {
		t.Errorf("CleanEnv(s3 create) = %s", env)
	}
	// The scan and reads never get a secret.
	for _, kv := range CleanEnv(nil) {
		if strings.HasPrefix(kv, "VAULT_TOKEN=") {
			t.Errorf("CleanEnv(nil) has %s", kv)
		}
	}
}
