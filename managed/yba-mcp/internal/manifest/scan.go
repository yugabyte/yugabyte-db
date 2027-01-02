/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package manifest scans the yba CLI command tree and loads the embedded manifest.
package manifest

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"sort"
	"strings"
	"sync"
	"time"
)

// Flag is one CLI flag of a command.
type Flag struct {
	Name         string `json:"name"`
	Short        string `json:"short,omitempty"`
	Type         string `json:"type"`
	TypeInferred bool   `json:"type_inferred,omitempty"`
	Required     bool   `json:"required,omitempty"`
	Preview      bool   `json:"preview,omitempty"`
	Description  string `json:"description,omitempty"`
}

// Command is one node of the CLI command tree.
type Command struct {
	Path    []string `json:"path"`
	Aliases []string `json:"aliases,omitempty"`
	Short   string   `json:"short,omitempty"`
	Leaf    bool     `json:"leaf"`
	Preview bool     `json:"preview"`
	Flags   []Flag   `json:"flags,omitempty"`
}

// Manifest is the scanned command tree of one CLI binary.
type Manifest struct {
	CLIVersion  string    `json:"cli_version"`
	Preview     bool      `json:"preview_scan"`
	GlobalFlags []Flag    `json:"global_flags"`
	Commands    []Command `json:"commands"`
	Issues      []string  `json:"issues,omitempty"`
}

// EnvAllowlist is every parent variable that reaches the CLI under its own name. The rest,
// YBA_* and cloud credentials included, is dropped: YBA_HOST and YBA_APITOKEN would override
// the target's config file.
var EnvAllowlist = map[string]bool{
	// Needed to run, reach YBA through a proxy, and trust its CA.
	"PATH": true, "HOME": true, "TMPDIR": true, "LANG": true, "LC_ALL": true, "TZ": true,
	"HTTP_PROXY": true, "HTTPS_PROXY": true, "NO_PROXY": true,
	"http_proxy": true, "https_proxy": true, "no_proxy": true,
	"SSL_CERT_FILE": true, "SSL_CERT_DIR": true,
	// GODEBUG=fips140=on turns on FIPS mode in the CLI.
	"GODEBUG": true,
}

// SecretEnvPrefix marks a parent variable as a secret the user gave to yba-mcp. The server
// cannot tell the client's env block from the inherited shell env, so a plain AWS_* never
// passes; only YBA_MCP_<NAME> does, renamed to <NAME>.
const SecretEnvPrefix = "YBA_MCP_"

// SecretEnvByCommand is the <NAME>s that each Phase 1 create reads when its flags are empty,
// from managed/yba-cli/cmd. A write gets only its own; a create not listed gets none.
var SecretEnvByCommand = map[string][]string{
	"provider aws create":         {"AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY"},
	"provider gcp create":         {"GOOGLE_APPLICATION_CREDENTIALS"},
	"provider azure create":       azureProviderEnv,
	"storage-config s3 create":    {"AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY"},
	"storage-config gcs create":   {"GOOGLE_APPLICATION_CREDENTIALS"},
	"storage-config azure create": {"AZURE_STORAGE_SAS_TOKEN"},
	"ear aws create":              {"AWS_ACCESS_KEY_ID", "AWS_SECRET_ACCESS_KEY", "AWS_REGION"},
	"ear gcp create":              {"GOOGLE_APPLICATION_CREDENTIALS"},
	"ear azure create":            {"AZURE_CLIENT_ID", "AZURE_CLIENT_SECRET", "AZURE_TENANT_ID"},
	"ear hashicorp-vault create":  {"VAULT_ADDR", "VAULT_TOKEN"},
	"ear oci create": {"OCI_FINGERPRINT", "OCI_PRIVATE_KEY_FILE", "OCI_REGION", "OCI_TENANCY",
		"OCI_USER"},
	"eit hashicorp-vault create": {"VAULT_ADDR", "VAULT_TOKEN"},
}

var azureProviderEnv = []string{"AZURE_CLIENT_ID", "AZURE_CLIENT_SECRET", "AZURE_RG",
	"AZURE_SUBSCRIPTION_ID", "AZURE_TENANT_ID"}

// SecretEnv is every <NAME> in SecretEnvByCommand.
var SecretEnv = func() map[string]bool {
	m := map[string]bool{}
	for _, names := range SecretEnvByCommand {
		for _, n := range names {
			m[n] = true
		}
	}
	return m
}()

// CommandSecrets returns the <NAME>s that the create in argv reads. The command path is the
// args before the first flag.
func CommandSecrets(args []string) []string {
	var path []string
	for _, a := range args {
		if strings.HasPrefix(a, "-") {
			break
		}
		path = append(path, a)
	}
	return SecretEnvByCommand[Key(path)]
}

// SecretVars returns the sorted YBA_MCP_<NAME> parent variables that a write of argv gets.
func SecretVars(args []string) []string {
	var names []string
	for _, n := range CommandSecrets(args) {
		if _, ok := os.LookupEnv(SecretEnvPrefix + n); ok {
			names = append(names, SecretEnvPrefix+n)
		}
	}
	sort.Strings(names)
	return names
}

// CleanEnv returns the allowlisted parent vars, then YBA_MCP_<NAME> as <NAME> for each of
// secrets, then extra vars. A later var wins over an earlier one of the same name, because
// exec keeps the last value of a name. Only writes may pass secrets.
func CleanEnv(secrets []string, extra ...string) []string {
	var env []string
	for _, kv := range os.Environ() {
		name, _, _ := strings.Cut(kv, "=")
		if EnvAllowlist[name] {
			env = append(env, kv)
		}
	}
	for _, n := range secrets {
		if v, ok := os.LookupEnv(SecretEnvPrefix + n); ok && SecretEnv[n] {
			env = append(env, n+"="+v)
		}
	}
	return append(env, extra...)
}

// CLICommand builds a CLI call with the CleanEnv env. A non-empty home is the HOME of the call.
// secrets names the YBA_MCP_ secrets to pass; only a write sets it.
func CLICommand(ctx context.Context, cli, home string, preview bool, secrets []string,
	args ...string) *exec.Cmd {
	cmd := exec.CommandContext(ctx, cli, args...)
	var extra []string
	if home != "" {
		extra = append(extra, "HOME="+home)
	}
	if preview {
		extra = append(extra, "YBA_FF_PREVIEW=true")
	}
	cmd.Env = CleanEnv(secrets, extra...)
	return cmd
}

type scanner struct {
	cli     string
	home    string
	preview bool
	sem     chan struct{}
	mu      sync.Mutex
	issues  []string
	failed  []string
	cmds    []Command
	globals []Flag
}

// fail records a CLI run that failed. Its subtree or flags are missing, so the scan fails.
func (s *scanner) fail(format string, a ...any) {
	s.mu.Lock()
	s.failed = append(s.failed, fmt.Sprintf(format, a...))
	s.mu.Unlock()
}

func (s *scanner) issue(format string, a ...any) {
	s.mu.Lock()
	s.issues = append(s.issues, fmt.Sprintf(format, a...))
	s.mu.Unlock()
}

// run executes the CLI offline with an isolated HOME and returns stdout.
func (s *scanner) run(args ...string) (string, error) {
	s.sem <- struct{}{}
	defer func() { <-s.sem }()
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	cmd := CLICommand(ctx, s.cli, s.home, s.preview, nil, args...)
	cmd.Dir = s.home
	out, err := cmd.Output()
	var ee *exec.ExitError
	if errors.As(err, &ee) && len(ee.Stderr) > 0 {
		// Keep the CLI's own error, which it prints last.
		tail := strings.TrimSpace(string(ee.Stderr))
		if len(tail) > 500 {
			tail = "..." + strings.ToValidUTF8(tail[len(tail)-500:], "")
		}
		err = fmt.Errorf("%w: %s", err, tail)
	}
	return string(out), err
}

type entry struct{ value, desc string }

// parseComplete parses Cobra __complete output: "value<TAB>desc" lines,
// then a ":<directive>" line.
func parseComplete(out string) []entry {
	var res []entry
	for _, line := range strings.Split(out, "\n") {
		if line == "" {
			continue
		}
		if strings.HasPrefix(line, ":") {
			break
		}
		v, d, _ := strings.Cut(line, "\t")
		res = append(res, entry{v, d})
	}
	return res
}

type helpInfo struct {
	aliases []string
	local   []Flag
	global  []Flag
	subcmds []string
	// multiline counts flag description continuation lines.
	multiline int
}

var flagLineRE = regexp.MustCompile(
	`^\s+(?:-(\S), )?--([A-Za-z0-9][\w-]*)(?: ([A-Za-z0-9]+))?\s{2,}(.*)$`)

func parseFlagLine(line string) (Flag, bool) {
	m := flagLineRE.FindStringSubmatch(line)
	if m == nil {
		return Flag{}, false
	}
	f := Flag{Short: m[1], Name: m[2], Type: m[3], Description: m[4]}
	if f.Type == "" {
		f.Type = "bool"
		f.TypeInferred = true
	}
	return f, true
}

// parseHelp parses "yba <path> --help" output. An error means the parse stopped early.
func parseHelp(out string) (helpInfo, []string, error) {
	var h helpInfo
	var bad []string
	section := ""
	sc := bufio.NewScanner(strings.NewReader(out))
	sc.Buffer(make([]byte, 1<<20), 1<<20)
	for sc.Scan() {
		line := sc.Text()
		if strings.TrimSpace(line) == "" {
			section = ""
			continue
		}
		if line[0] != ' ' && line[0] != '\t' {
			// Cobra command groups print headers such as
			// "Universe Operation Commands" with no colon.
			section = line
			if strings.Contains(line, "Commands") {
				section = "Available Commands:"
			}
			continue
		}
		switch section {
		case "Aliases:":
			for _, a := range strings.Split(line, ",") {
				h.aliases = append(h.aliases, strings.TrimSpace(a))
			}
		case "Available Commands:":
			if fs := strings.Fields(line); len(fs) > 0 {
				h.subcmds = append(h.subcmds, fs[0])
			}
		case "Flags:", "Global Flags:":
			list := &h.local
			if section == "Global Flags:" {
				list = &h.global
			}
			indent := len(line) - len(strings.TrimLeft(line, " "))
			if indent > 6 && len(*list) > 0 {
				// Continuation of a multi-line flag description.
				last := &(*list)[len(*list)-1]
				last.Description += " " + strings.TrimSpace(line)
				h.multiline++
				continue
			}
			f, ok := parseFlagLine(line)
			if !ok {
				bad = append(bad, line)
				continue
			}
			if section == "Flags:" {
				h.local = append(h.local, f)
			} else {
				h.global = append(h.global, f)
			}
		}
	}
	return h, bad, sc.Err()
}

func dummyValue(typ string) string {
	switch {
	case typ == "bool":
		return "true"
	case strings.HasPrefix(typ, "int"), strings.HasPrefix(typ, "uint"),
		strings.HasPrefix(typ, "float"):
		return "1"
	case typ == "duration":
		return "1s"
	case typ == "stringToString":
		return "a=b"
	}
	return "x"
}

var knownTypes = map[string]bool{
	"string": true, "bool": true, "int": true, "int64": true, "int32": true,
	"uint": true, "float64": true, "duration": true, "stringArray": true,
	"strings": true, "stringToString": true, "ints": true, "uint64": true,
	"float": true, "float64Slice": true,
}

func (s *scanner) visit(path []string, short string, wg *sync.WaitGroup) {
	defer wg.Done()
	p := Key(path)
	args := append(append([]string{"__complete"}, path...), "")
	out, err := s.run(args...)
	if err != nil {
		s.fail("%s: __complete failed: %v", p, err)
		return
	}
	var subs []entry
	for _, e := range parseComplete(out) {
		if !strings.HasPrefix(e.value, "-") {
			subs = append(subs, e)
		}
	}
	hout, err := s.run(append(append([]string{}, path...), "--help")...)
	if err != nil {
		s.fail("%s: --help failed: %v", p, err)
	}
	help, bad, err := parseHelp(hout)
	if err != nil {
		s.fail("%s: --help parse stopped: %v", p, err)
	}
	for _, b := range bad {
		s.issue("%s: unparsed help flag line: %q", p, strings.TrimSpace(b))
	}
	if help.multiline > 0 {
		s.issue("%s: %d multi-line flag description lines", p, help.multiline)
	}
	if len(path) == 0 {
		// On the root command the persistent flags are under "Flags:".
		g := help.global
		if len(g) == 0 {
			g = rootFlags(help.local)
		}
		s.mu.Lock()
		s.globals = g
		s.mu.Unlock()
	}
	// Cross-check: a __complete value that is not in "Available Commands"
	// is a dynamic argument completion, not a subcommand.
	inHelp := map[string]bool{}
	for _, c := range help.subcmds {
		inHelp[c] = true
	}
	var real []entry
	var dyn []string
	for _, e := range subs {
		if inHelp[e.value] {
			real = append(real, e)
		} else {
			dyn = append(dyn, e.value)
		}
	}
	if len(dyn) > 0 {
		s.issue("%s: %d __complete values are not subcommands in --help: %v",
			p, len(dyn), dyn)
	}
	if len(real) != len(help.subcmds) {
		s.issue("%s: __complete lists %d subcommands, --help lists %d",
			p, len(real), len(help.subcmds))
	}
	c := Command{Path: path, Short: short, Leaf: len(real) == 0}
	if len(help.aliases) > 1 {
		c.Aliases = help.aliases[1:]
	}
	if c.Leaf && len(path) > 0 {
		c.Flags = s.leafFlags(path, help)
	}
	s.mu.Lock()
	s.cmds = append(s.cmds, c)
	s.mu.Unlock()
	for _, e := range real {
		wg.Add(1)
		child := append(append([]string{}, path...), e.value)
		go s.visit(child, e.desc, wg)
	}
}

// leafFlags lists the flags of a leaf through __complete and adds types from --help. It keeps
// the leaf's own flags and the flags that a parent group passes down (for example --name on
// "provider aws describe"). It drops the root command's flags, but keeps a leaf flag that
// shadows one (for example the own --output of "universe describe").
func (s *scanner) leafFlags(path []string, help helpInfo) []Flag {
	p := Key(path)
	s.mu.Lock()
	globals := map[string]bool{}
	for _, f := range s.globals {
		globals[f.Name] = true
	}
	s.mu.Unlock()
	byName := map[string]Flag{}
	for _, f := range help.local {
		byName[f.Name] = f
	}
	for _, f := range help.global {
		if _, own := byName[f.Name]; !own && !globals[f.Name] {
			byName[f.Name] = f
		}
	}
	list := func(set []string) ([]entry, error) {
		args := append(append([]string{"__complete"}, path...), set...)
		out, err := s.run(append(args, "--")...)
		return parseComplete(out), err
	}
	es, err := list(nil)
	if err != nil {
		s.fail("%s: __complete -- failed: %v", p, err)
		return nil
	}
	required := map[string]bool{}
	hasHelp := func(es []entry) bool {
		for _, e := range es {
			if e.value == "--help" {
				return true
			}
		}
		return false
	}
	if !hasHelp(es) {
		// Cobra lists only unset required flags. Set them and ask again.
		var set []string
		for _, e := range es {
			n := strings.TrimPrefix(e.value, "--")
			required[n] = true
			set = append(set, "--"+n+"="+dummyValue(byName[n].Type))
		}
		if es, err = list(set); err != nil {
			s.fail("%s: __complete -- with required flags failed: %v", p, err)
		} else if !hasHelp(es) {
			s.issue("%s: flag list incomplete after setting required flags", p)
		}
		for n := range required {
			es = append(es, entry{value: "--" + n})
		}
	}
	seen := map[string]bool{}
	var flags []Flag
	for _, e := range es {
		n := strings.TrimPrefix(e.value, "--")
		if seen[n] || n == "help" {
			continue
		}
		seen[n] = true
		f, ok := byName[n]
		if !ok {
			if !globals[n] {
				s.issue("%s: flag --%s from __complete has no --help line", p, n)
			}
			continue
		}
		f.Required = required[n]
		if !knownTypes[f.Type] {
			s.issue("%s: flag --%s has unusual type token %q", p, n, f.Type)
		}
		flags = append(flags, f)
	}
	for n := range byName {
		if !seen[n] && n != "help" {
			s.issue("%s: flag --%s in --help but not in __complete", p, n)
		}
	}
	sort.Slice(flags, func(i, j int) bool { return flags[i].Name < flags[j].Name })
	return flags
}

// Scan walks the full CLI command tree.
func Scan(cli string, preview bool) (*Manifest, error) {
	// The CLI runs with the temp HOME as its directory, so a relative path would break.
	cli, err := filepath.Abs(cli)
	if err != nil {
		return nil, err
	}
	home, err := os.MkdirTemp("", "yba-mcp-scan-")
	if err != nil {
		return nil, err
	}
	defer os.RemoveAll(home)
	s := &scanner{cli: cli, home: home, preview: preview, sem: make(chan struct{}, 8)}
	var wg sync.WaitGroup
	wg.Add(1)
	s.visit([]string{}, "", &wg)
	wg.Wait()
	sort.Slice(s.cmds, func(i, j int) bool {
		return Key(s.cmds[i].Path) < Key(s.cmds[j].Path)
	})
	sort.Strings(s.issues)
	if len(s.failed) > 0 {
		sort.Strings(s.failed)
		return nil, fmt.Errorf("scan of %s: %d CLI runs failed: %s", cli, len(s.failed),
			strings.Join(s.failed, "; "))
	}
	if len(s.cmds) < 2 {
		return nil, fmt.Errorf("scan of %s found no commands: %v", cli, s.issues)
	}
	v, err := CLIVersion(cli)
	if err != nil {
		return nil, err
	}
	return &Manifest{CLIVersion: v, Preview: preview, GlobalFlags: s.globals,
		Commands: s.cmds, Issues: s.issues}, nil
}

// rootFlags drops --version from the root's flags. Cobra adds it to the root only, so it is
// not a global flag, and leaves such as "yb-db-version describe" have their own --version.
func rootFlags(local []Flag) []Flag {
	var out []Flag
	for _, f := range local {
		if f.Name != "version" {
			out = append(out, f)
		}
	}
	return out
}

// MarkPreview marks commands and flags of prev that are absent in clean.
func MarkPreview(clean, prev *Manifest) {
	cm := map[string]Command{}
	for _, c := range clean.Commands {
		cm[Key(c.Path)] = c
	}
	for i := range prev.Commands {
		c := &prev.Commands[i]
		base, ok := cm[Key(c.Path)]
		if !ok {
			c.Preview = true
			continue
		}
		bf := map[string]bool{}
		for _, f := range base.Flags {
			bf[f.Name] = true
		}
		for j := range c.Flags {
			c.Flags[j].Preview = !bf[c.Flags[j].Name]
		}
	}
}

// ScanBoth scans the tree without and with preview commands, and marks the preview ones.
func ScanBoth(cli string) (clean, prev *Manifest, err error) {
	if clean, err = Scan(cli, false); err != nil {
		return nil, nil, err
	}
	if prev, err = Scan(cli, true); err != nil {
		return nil, nil, err
	}
	MarkPreview(clean, prev)
	return clean, prev, nil
}

// CLIVersion returns the version that "yba --version" prints. It fails when the CLI does not
// run or prints no version.
func CLIVersion(cli string) (string, error) {
	ctx, cancel := context.WithTimeout(context.Background(), 30*time.Second)
	defer cancel()
	out, err := CLICommand(ctx, cli, "", false, nil, "--version").Output()
	if err != nil {
		return "", fmt.Errorf("%s --version: %w", cli, err)
	}
	v := strings.TrimSpace(string(out))
	if i := strings.LastIndex(v, "version: "); i >= 0 {
		v = v[i+len("version: "):]
	}
	if v == "" {
		return "", fmt.Errorf("%s --version printed no version", cli)
	}
	return v, nil
}
