/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package server exposes the yba CLI as MCP tools.
package server

import (
	"context"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"math"
	"os"
	"regexp"
	"sort"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/calllog"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/classes"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/runner"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/shape"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

// Server holds the state shared by all tool calls.
type Server struct {
	Version string
	// AllowWrites registers yba_run_write. Set it before MCP.
	AllowWrites bool

	ix       *manifest.Index
	root     map[string]bool // names of the root command's flags
	classes  *classes.File
	targets  targets.Registry
	run      *runner.Runner
	helpHome string
	budget   int

	// CallLog gets one line per tool call; nil turns the log off.
	CallLog *calllog.Logger
	// RateLimit is the max CLI runs per target per minute; 0 turns the limit off.
	RateLimit int
	// Now is the clock for the call log and the rate limit; nil means time.Now.
	Now func() time.Time

	mu      sync.Mutex
	cache   map[string]cached
	limiter rateLimiter
	logWarn sync.Once
	pending map[string]pendingWrite // by confirmation nonce
}

// cached is the full output of a recent read, kept so that a call with its output_id does not
// call YBA again.
type cached struct {
	out string
	at  time.Time
}

const (
	cacheTTL = 60 * time.Second
	// maxCached bounds the memory that cached outputs use (each is up to the read limit).
	maxCached = 4
)

// MinResult is the smallest result budget. An error result holds up to 4 KiB of CLI stderr.
const MinResult = 8000

// New builds a server. helpHome is an empty directory used as HOME for help calls. budget is
// the max size of a tool result, in bytes.
func New(version string, m *manifest.Manifest, cf *classes.File, reg targets.Registry,
	r *runner.Runner, helpHome string, budget int) *Server {
	root := map[string]bool{}
	for _, f := range m.GlobalFlags {
		root[f.Name] = true
	}
	return &Server{Version: version, ix: manifest.NewIndex(m), root: root, classes: cf,
		targets: reg, run: r, helpHome: helpHome, budget: budget, cache: map[string]cached{},
		pending: map[string]pendingWrite{}}
}

// MCP returns the MCP server with the read-only tools, and yba_run_write when AllowWrites is
// set.
func (s *Server) MCP() *mcp.Server {
	srv := mcp.NewServer(&mcp.Implementation{Name: "yba-mcp", Version: s.Version}, nil)
	srv.AddReceivingMiddleware(s.logCalls)
	ro := &mcp.ToolAnnotations{ReadOnlyHint: true, DestructiveHint: boolPtr(false),
		OpenWorldHint: boolPtr(true)}
	local := &mcp.ToolAnnotations{ReadOnlyHint: true, DestructiveHint: boolPtr(false),
		OpenWorldHint: boolPtr(false)}
	mcp.AddTool(srv, &mcp.Tool{Name: "yba_list_targets", Annotations: local,
		Description: "List the registered YugabyteDB Anywhere (YBA) targets: name, host, and " +
			"CLI config path. Call it first when the user did not name a YBA. Never returns " +
			"tokens."}, s.listTargets)
	mcp.AddTool(srv, &mcp.Tool{Name: "yba_search_commands", Annotations: local,
		Description: "Search the yba CLI commands by words in the path, alias, or summary. " +
			"Each hit has its class: read (yba_run_read runs it), write (yba_run_write runs " +
			"it, if the server allows writes), or denied. " +
			`Examples: {"query":"universe list"}, {"query":"backup schedule"}`}, s.search)
	mcp.AddTool(srv, &mcp.Tool{Name: "yba_get_command_help", Annotations: local,
		Description: "Show the help text and flags of one yba command. Use it before " +
			"yba_run_read to find the filter flags. " +
			`Example: {"command":["universe","describe"]}`}, s.getHelp)
	mcp.AddTool(srv, &mcp.Tool{Name: "yba_run_read", Annotations: ro,
		Description: "Run one read command of the yba CLI on a target and return its JSON " +
			"output. Pass filter flags to keep the output small, and 'fields' to keep only " +
			"the paths you need in each item. A list over the size budget comes back as a " +
			"page with total, truncated, next_offset and output_id; call again with that " +
			"offset and output_id for more. One object over the budget comes back as an " +
			"outline of its keys; call again with 'fields'. Leave out output_id for fresh " +
			"data. For backup list, backup restore list, and backup schedule list, always " +
			"pass a filter, because the server fetches every page. " +
			"Examples: " +
			`{"target":"prod","command":["universe","describe"],"flags":{"name":"u1"}}, ` +
			`{"target":"prod","command":["universe","list"],"fields":["name",` +
			`"universeUUID","universeDetails.clusters.userIntent.ybSoftwareVersion"]}`},
		s.runRead)
	mcp.AddTool(srv, &mcp.Tool{Name: "yba_get_task", Annotations: ro,
		Description: "Get the status of one YBA task by its UUID: status, percent, and " +
			"title, and for a failed or aborted task the error of each failed subtask. Use " +
			"it to follow a task that a write started. For a large result, pass 'fields', " +
			"for example [\"status\",\"percent\",\"title\"]. " +
			`Example: {"target":"prod","task_uuid":"0e5c3b4e-...."}`}, s.getTask)
	if s.AllowWrites {
		// A restore can overwrite existing tables, so a write counts as destructive.
		w := &mcp.ToolAnnotations{ReadOnlyHint: false, DestructiveHint: boolPtr(true),
			IdempotentHint: false, OpenWorldHint: boolPtr(true)}
		mcp.AddTool(srv, &mcp.Tool{Name: "yba_run_write", Annotations: w,
			Description: "Run one write command of the yba CLI on a target, after the user " +
				"confirms it in the client. Phase 1 writes are the day-0 creates of " +
				"providers, storage configs, certs, KMS configs, universes, backups, backup " +
				"schedules, and restores. The server adds --wait=false. A create that starts " +
				"a task returns it; follow it with yba_get_task. Secrets never go in flags: " +
				"the error names the variable or file to ask the user for. If the user " +
				"declines, do not call again unless the user asks. Example: " +
				`{"target":"prod","command":["backup","create"],"flags":{"universe-name":` +
				`"u1","storage-config-name":"s3-prod"}}`}, s.runWrite)
	}
	return srv
}

func boolPtr(b bool) *bool { return &b }

func textResult(isErr bool, text string) *mcp.CallToolResult {
	return &mcp.CallToolResult{IsError: isErr,
		Content: []mcp.Content{&mcp.TextContent{Text: text}}}
}

// errResult can quote the model's input, so it is cut to the smallest result budget. That
// still holds the 4 KiB stderr tail, where the CLI prints its error.
func errResult(format string, a ...any) *mcp.CallToolResult {
	return textResult(true, shape.CutText(fmt.Sprintf(format, a...), MinResult))
}

// jsonResult returns v as indented JSON, fitted to the result budget.
func (s *Server) jsonResult(v any) *mcp.CallToolResult {
	if out := indent(v); len(out) <= s.budget {
		return textResult(false, out)
	}
	b, _ := json.Marshal(v)
	return textResult(false, shape.Fit(string(b), shape.Request{Budget: s.budget}))
}

func indent(v any) string {
	b, _ := json.MarshalIndent(v, "", "  ")
	return string(b)
}

type listTargetsIn struct{}

func (s *Server) listTargets(ctx context.Context, _ *mcp.CallToolRequest,
	_ listTargetsIn) (*mcp.CallToolResult, any, error) {
	ts, err := s.targets.List()
	if err != nil {
		return errResult("%v", err), nil, nil
	}
	if len(ts) == 0 {
		return errResult("no targets are registered. The user runs " +
			"'yba-mcp targets add <name> <yba-cli config file>' in a terminal."), nil, nil
	}
	return s.jsonResult(ts), nil, nil
}

// resolve maps a model path to a visible command.
func (s *Server) resolve(path []string) (*manifest.Command, string, error) {
	c, err := s.ix.Resolve(path)
	if err != nil {
		return nil, "", fmt.Errorf("%v; use yba_search_commands", err)
	}
	key := manifest.Key(c.Path)
	if classes.IsExcluded(key) {
		return nil, "", fmt.Errorf("command %q is not available in yba-mcp", key)
	}
	return c, key, nil
}

type searchIn struct {
	Query string `json:"query" jsonschema:"words to match in the command path, alias, or summary"`
	Limit int    `json:"limit,omitempty" jsonschema:"max results, default 20, max 50"`
}

type searchHit struct {
	Command []string      `json:"command"`
	Aliases []string      `json:"aliases,omitempty"`
	Summary string        `json:"summary,omitempty"`
	Class   classes.Class `json:"class"`
	score   int
}

func (s *Server) search(ctx context.Context, _ *mcp.CallToolRequest,
	in searchIn) (*mcp.CallToolResult, any, error) {
	terms := strings.Fields(strings.ToLower(in.Query))
	if len(terms) == 0 {
		return errResult("query is empty"), nil, nil
	}
	limit := in.Limit
	if limit <= 0 {
		limit = 20
	} else if limit > 50 {
		limit = 50
	}
	hits := []searchHit{}
	for _, c := range s.ix.Leaves() {
		key := manifest.Key(c.Path)
		if classes.IsExcluded(key) {
			continue
		}
		lk := strings.ToLower(key)
		hay := strings.ToLower(key + " " + strings.Join(c.Aliases, " ") + " " + c.Short)
		score := 0
		for _, t := range terms {
			if strings.Contains(lk, t) {
				score += 3
			} else if strings.Contains(hay, t) {
				score++
			}
		}
		if score > 0 {
			hits = append(hits, searchHit{Command: c.Path, Aliases: c.Aliases, Summary: c.Short,
				Class: s.classes.Of(key), score: score})
		}
	}
	sort.Slice(hits, func(i, j int) bool {
		if hits[i].score != hits[j].score {
			return hits[i].score > hits[j].score
		}
		return manifest.Key(hits[i].Command) < manifest.Key(hits[j].Command)
	})
	if len(hits) > limit {
		hits = hits[:limit]
	}
	// Drop the lowest hits until the result fits; search has no offset to page with.
	for len(hits) > 1 && len(indent(hits)) > s.budget {
		hits = hits[:len(hits)-1]
	}
	return s.jsonResult(hits), nil, nil
}

type helpIn struct {
	Command []string `json:"command" jsonschema:"command path, e.g. [\"universe\",\"describe\"]"`
}

func (s *Server) getHelp(ctx context.Context, _ *mcp.CallToolRequest,
	in helpIn) (*mcp.CallToolResult, any, error) {
	c, key, err := s.resolve(in.Command)
	if err != nil {
		return errResult("%v", err), nil, nil
	}
	res, err := s.runCLI(ctx, s.helpHome, append(append([]string{}, c.Path...), "--help"),
		false)
	if err != nil {
		return errResult("help failed: %v", err), nil, nil
	}
	if res.ExitCode != 0 {
		return errResult("help failed with code %d:\n%s", res.ExitCode,
			strings.TrimSpace(res.Stderr)), nil, nil
	}
	class := fmt.Sprintf("class: %s", s.classes.Of(key))
	if !c.Leaf {
		class = "command group; pick one of its subcommands"
	}
	head := fmt.Sprintf("%s\n%s\n", class, flagSummary(c))
	body := dropRootFlags(runner.StripANSI(res.Stdout), s.root)
	return textResult(false, shape.CutText(head+body, s.budget)), nil, nil
}

// dropRootFlags removes the root flags (--host, --apiToken, ...) and the reserved flags from
// the "Global Flags" section of a help text. The model cannot set them, and they are most of
// the text. The flags that a parent group passes down stay, for leaves and groups alike.
func dropRootFlags(help string, root map[string]bool) string {
	var out []string
	in, keep := false, false
	for _, line := range strings.Split(help, "\n") {
		if line == "Global Flags:" {
			in = true
			out = append(out, "Flags from the parent command:")
			continue
		}
		if in {
			if strings.TrimSpace(line) == "" || (line[0] != ' ' && line[0] != '\t') {
				in = false
			} else {
				if m := flagNameRE.FindStringSubmatch(line); m != nil {
					keep = !root[m[1]] && !classes.ReservedFlags[m[1]]
				}
				if keep {
					out = append(out, line)
				}
				continue
			}
		}
		out = append(out, line)
	}
	text := strings.Join(out, "\n")
	text = strings.Replace(text, "Flags from the parent command:\n\n", "", 1)
	return strings.TrimSuffix(strings.TrimRight(text, "\n"), "Flags from the parent command:")
}

var flagNameRE = regexp.MustCompile(`^\s+(?:-\w, )?--([\w-]+)`)

// flagSummary names the required flags, and the listed and secret flags that the model cannot
// set. The help text below it describes every other flag.
func flagSummary(c *manifest.Command) string {
	var req, blocked, secret []string
	key := manifest.Key(c.Path)
	for _, f := range c.Flags {
		hint, isSecret := classes.SecretHint(key, f.Name)
		switch {
		case classes.ReservedFlags[f.Name]:
			blocked = append(blocked, "--"+f.Name)
		case isSecret:
			secret = append(secret, "--"+f.Name+" ("+hint+")")
		case f.Required:
			req = append(req, "--"+f.Name)
		}
	}
	out := ""
	if len(req) > 0 {
		out += "required flags: " + strings.Join(req, ", ") + "\n"
	}
	if len(blocked) > 0 {
		out += "flags the model cannot set: " + strings.Join(blocked, ", ") + "\n"
	}
	if len(secret) > 0 {
		out += "secret flags the model may not set; the user gives the secret by reference " +
			"instead: " + strings.Join(secret, "; ") + "\n"
	}
	return out
}

type runIn struct {
	Target  string         `json:"target,omitempty" jsonschema:"target from yba_list_targets"`
	Command []string       `json:"command" jsonschema:"command path, e.g. [\"universe\",\"list\"]"`
	Flags   map[string]any `json:"flags,omitempty" jsonschema:"flag name to a value or a list"`
	Fields  []string       `json:"fields,omitempty" jsonschema:"dot paths to keep in each item"`
	Offset  int            `json:"offset,omitempty" jsonschema:"first item, from next_offset"`
	// OutputID ties a call to the CLI output of an earlier call.
	OutputID string `json:"output_id,omitempty" jsonschema:"from an earlier result; omit: new run"`
	Limit    int    `json:"limit,omitempty" jsonschema:"max items to return"`
}

// BuildArgs checks flags against the manifest and builds the argv. The model never sets a
// reserved flag; the server adds --config and -o json.
func BuildArgs(c *manifest.Command, flags map[string]any, cfg string) ([]string, error) {
	key := manifest.Key(c.Path)
	known := map[string]manifest.Flag{}
	for _, f := range c.Flags {
		known[f.Name] = f
	}
	args := append([]string{}, c.Path...)
	names := make([]string, 0, len(flags))
	for n := range flags {
		names = append(names, n)
	}
	sort.Strings(names)
	for _, n := range names {
		name := strings.TrimLeft(n, "-")
		if hint, ok := classes.SecretHint(key, name); ok {
			if hint == classes.NoReference {
				return nil, fmt.Errorf("flag --%s takes a secret, and secrets never go "+
					"through the model. %q has no other way to get it, so the user must run "+
					"it in a terminal", name, key)
			}
			return nil, fmt.Errorf("flag --%s takes a secret, and secrets never go through "+
				"the model. Ask the user to %s, then call again without the flag", name, hint)
		}
		f, ok := known[name]
		if !ok || classes.ReservedFlags[name] {
			return nil, fmt.Errorf("flag --%s is not allowed on %q; see yba_get_command_help",
				name, key)
		}
		switch v := flags[n].(type) {
		case string:
			args = append(args, "--"+name+"="+v)
		case bool:
			args = append(args, fmt.Sprintf("--%s=%t", name, v))
		case float64:
			// 'f' keeps a large whole number out of exponent form, which pflag rejects.
			args = append(args, "--"+name+"="+strconv.FormatFloat(v, 'f', -1, 64))
		case []any:
			if f.Type != "stringArray" && f.Type != "strings" {
				return nil, fmt.Errorf("flag --%s takes one value, not a list", name)
			}
			for _, e := range v {
				es, ok := e.(string)
				if !ok {
					return nil, fmt.Errorf("flag --%s: list items must be strings", name)
				}
				args = append(args, "--"+name+"="+es)
			}
		default:
			return nil, fmt.Errorf("flag --%s has an unsupported value type", name)
		}
	}
	return append(args, "--config", cfg, "-o", "json"), nil
}

// prepared is a checked call of yba_run_read or yba_run_write.
type prepared struct {
	key  string
	tg   targets.Target
	args []string
}

// prepare runs the checks that reads and writes share, and builds the argv. want is the class
// the calling tool runs.
func (s *Server) prepare(target string, command []string, flags map[string]any,
	want classes.Class) (prepared, *mcp.CallToolResult) {
	c, key, err := s.resolve(command)
	if err != nil {
		return prepared{}, errResult("%v", err)
	}
	if !c.Leaf {
		return prepared{}, errResult("%q is a command group; pick one of its subcommands "+
			"with yba_search_commands", key)
	}
	if s.classes.OutOfScope(key) {
		return prepared{}, errResult("%q is outside the Phase 1 scope of yba-mcp. Phase 1 "+
			"reads list and describe of the day-0 resources, and task list and task "+
			"describe; yba_run_write (serve --allow-writes) runs the day-0 creates", key)
	}
	if cl := s.classes.Of(key); cl != want {
		return prepared{}, errResult("%q is class %s; yba_run_%s runs only %ss", key, cl,
			want, want)
	}
	tg, err := s.targets.Pick(target)
	if err != nil {
		return prepared{}, errResult("%v", err)
	}
	help := map[string]string{}
	for _, f := range c.Flags {
		help[f.Name] = f.Description
	}
	for n := range flags {
		name := strings.TrimLeft(n, "-")
		if classes.UnreviewedFileFlag(key, name, help[name]) {
			return prepared{}, errResult("flag --%s names a file and is not reviewed for "+
				"%ss", name, want)
		}
	}
	args, err := BuildArgs(c, flags, tg.Config)
	if err != nil {
		return prepared{}, errResult("%v", err)
	}
	return prepared{key: key, tg: tg, args: args}, nil
}

func (s *Server) runRead(ctx context.Context, _ *mcp.CallToolRequest,
	in runIn) (*mcp.CallToolResult, any, error) {
	p, errRes := s.prepare(in.Target, in.Command, in.Flags, classes.Read)
	if errRes != nil {
		return errRes, nil, nil
	}
	key, tg, args := p.key, p.tg, p.args
	noteArgs(ctx, args)
	if s.classes.PromptsPerPage(key) {
		// Skips the "List more entries" prompt; the CLI then fetches every page.
		args = append(args, "--force")
	}
	if in.Offset < 0 || in.Limit < 0 {
		return errResult("offset and limit must not be negative"), nil, nil
	}
	ck := cacheKey(tg, args)
	reuse := ""
	if in.OutputID != "" {
		reuse = ck + "\x00" + in.OutputID
	}
	out, warn, at, reused, errRes := s.cachedExec(ctx, tg, args, reuse)
	if errRes != nil {
		return errRes, nil, nil
	}
	note := ""
	if warn != "" {
		note = "the CLI also printed: " + warn + " "
	}
	if reused {
		note = fmt.Sprintf("this reuses the CLI output from %ds ago; leave out output_id "+
			"for fresh data. ", int(time.Since(at).Seconds()))
	} else if in.Offset > 0 || in.OutputID != "" {
		note += "the CLI ran again for this page, so items may have moved since the " +
			"earlier call. "
	}
	id := outputID(out)
	text, more := shape.FitPage(out, shape.Request{Fields: in.Fields, Offset: in.Offset,
		Limit: in.Limit, Budget: s.budget, Note: note, OutputID: id})
	// Only an output that the text asks to call again on is kept, so that the call reuses it.
	// The key holds the output id, so a newer run of the same call never replaces an output
	// in use.
	if more && !reused {
		s.store(ck+"\x00"+id, out)
	}
	return textResult(false, text), nil, nil
}

// cacheKey names a CLI call. The config file's time and size are in it, so a new login into
// the same file does not reuse the output of the old one.
func cacheKey(tg targets.Target, args []string) string {
	stamp := ""
	if fi, err := os.Stat(tg.Config); err == nil {
		stamp = fmt.Sprintf("%d/%d", fi.ModTime().UnixNano(), fi.Size())
	}
	return strings.Join(append([]string{tg.Name, tg.Host, stamp}, args...), "\x00")
}

// outputID names a CLI output by its content.
func outputID(out string) string {
	h := sha256.Sum256([]byte(out))
	return hex.EncodeToString(h[:6])
}

// cachedExec runs the CLI, or returns the cached output under key from the last minute when
// key is set, with the time it was stored. A call with no output_id has no key and always runs
// the CLI. A run that worked also returns the CLI warning on stderr, if any.
func (s *Server) cachedExec(ctx context.Context, tg targets.Target, args []string,
	key string) (string, string, time.Time, bool, *mcp.CallToolResult) {
	now := time.Now()
	s.mu.Lock()
	for k, c := range s.cache {
		if now.Sub(c.at) > cacheTTL {
			delete(s.cache, k)
		}
	}
	c, ok := s.cache[key]
	s.mu.Unlock()
	if key != "" && ok {
		return c.out, "", c.at, true, nil
	}
	out, warn, errRes := s.execWarn(ctx, tg, args, false)
	return out, warn, time.Time{}, false, errRes
}

// store keeps out for calls with its output_id. The minute starts when the CLI has returned.
func (s *Server) store(key, out string) {
	s.mu.Lock()
	defer s.mu.Unlock()
	// Storing a key again only replaces its value, so it must not evict another output.
	_, again := s.cache[key]
	for !again && len(s.cache) >= maxCached {
		oldest := ""
		for k, c := range s.cache {
			if oldest == "" || c.at.Before(s.cache[oldest].at) {
				oldest = k
			}
		}
		delete(s.cache, oldest)
	}
	s.cache[key] = cached{out: out, at: time.Now()}
}

var uuidRE = regexp.MustCompile(
	`^[0-9a-fA-F]{8}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{4}-[0-9a-fA-F]{12}$`)

type taskIn struct {
	Target   string   `json:"target,omitempty" jsonschema:"target name from yba_list_targets"`
	TaskUUID string   `json:"task_uuid" jsonschema:"UUID of the YBA task"`
	Fields   []string `json:"fields,omitempty" jsonschema:"dot paths to keep, for a large task"`
}

func (s *Server) getTask(ctx context.Context, _ *mcp.CallToolRequest,
	in taskIn) (*mcp.CallToolResult, any, error) {
	if !uuidRE.MatchString(in.TaskUUID) {
		return errResult("task_uuid %q is not a UUID", in.TaskUUID), nil, nil
	}
	tg, err := s.targets.Pick(in.Target)
	if err != nil {
		return errResult("%v", err), nil, nil
	}
	c, key, err := s.resolve([]string{"task", "describe"})
	if err != nil {
		return errResult("%v", err), nil, nil
	}
	if cl := s.classes.Of(key); cl != classes.Read {
		return errResult("%q is class %s", key, cl), nil, nil
	}
	// YBA prints task UUIDs in lower case; use the same form.
	id := strings.ToLower(in.TaskUUID)
	args, err := BuildArgs(c, map[string]any{"uuid": id}, tg.Config)
	if err != nil {
		return errResult("%v", err), nil, nil
	}
	out, warn, errRes := s.execWarn(ctx, tg, args, false)
	if errRes != nil {
		return errRes, nil, nil
	}
	// The CLI warns on stderr, and still exits 0, when it cannot read the failed subtasks.
	note := ""
	if warn != "" {
		note = "the CLI also printed: " + warn + " "
	}
	return textResult(false, shape.Fit(out, shape.Request{Fields: in.Fields, Note: note,
		Budget: s.budget})), nil, nil
}

// The CLI prints the HTTP status of a failed API call, for example "401 Unauthorized".
var authErrRE = regexp.MustCompile(`\b(401 Unauthorized|403 Forbidden)\b`)

const (
	readTimeoutHint = "\nHint: the YBA host may not answer, or the output is large. For a " +
		"list, pass filter flags (see yba_get_command_help)."
	writeTimeoutHint = "\nHint: the write may have reached YBA. Check with a list or " +
		"describe before you call yba_run_write again."
)

// exec runs a read. It returns the output, or an error result for a failed run.
func (s *Server) exec(ctx context.Context, tg targets.Target,
	args []string) (string, *mcp.CallToolResult) {
	out, _, errRes := s.execWarn(ctx, tg, args, false)
	return out, errRes
}

// rateLimited counts a CLI run on tg, or returns the error result when tg is over the limit.
func (s *Server) rateLimited(tg targets.Target) *mcp.CallToolResult {
	if s.RateLimit <= 0 {
		return nil
	}
	if wait, ok := s.limiter.allow(tg.Name, s.RateLimit, s.now()); !ok {
		return errResult("rate limit: target %s had %d calls in the last minute. Try again "+
			"in %ds. To follow a task, wait between calls.", tg.Name, s.RateLimit,
			int(math.Ceil(wait.Seconds())))
	}
	return nil
}

// execWarn is exec, and also returns what the CLI wrote to stderr on a run that worked, such
// as a warning. Only a confirmed write sets write, which passes its secrets. A write took its
// rate-limit slot before the user was asked, so it is not checked again here.
func (s *Server) execWarn(ctx context.Context, tg targets.Target, args []string,
	write bool) (string, string, *mcp.CallToolResult) {
	// Before the rate limit, so a refused call still logs what it would have run.
	noteArgs(ctx, args)
	if !write {
		if errRes := s.rateLimited(tg); errRes != nil {
			return "", "", errRes
		}
	}
	res, err := s.runCLI(ctx, "", args, write)
	if err != nil {
		hint := ""
		switch {
		case strings.Contains(err.Error(), "free CLI slot"):
			hint = "\nHint: other calls hold every CLI slot; try again shortly."
		case write && res.Started:
			// The timeout can stop the CLI after YBA got the request.
			hint = writeTimeoutHint
		case strings.Contains(err.Error(), "timed out"):
			hint = readTimeoutHint
		}
		return "", "", errResult("yba on target %s (%s): %v%s", tg.Name, tg.Host, err, hint)
	}
	if res.ExitCode != 0 {
		hint := ""
		if authErrRE.MatchString(res.Stderr) {
			hint = "\nHint: check the API token and the RBAC role of the user in the " +
				"target's config file. The user can run 'yba auth' again."
		}
		return "", "", errResult("yba exited with code %d on target %s (%s):\n%s%s",
			res.ExitCode, tg.Name, tg.Host, strings.TrimSpace(res.Stderr), hint)
	}
	if res.Over && write {
		return "", "", errResult("the write ran, but its output is over the %d-byte limit, "+
			"so it is not shown. Check the result with a list or describe; do not run the "+
			"write again.", s.run.OutputCap)
	}
	if res.Over {
		return "", "", s.overLimit()
	}
	if strings.TrimSpace(res.Stdout) == "" {
		// On no match, list commands log [] to stderr and print nothing to stdout. Text
		// before the [] is a message from the CLI, so it goes back as a warning.
		msg := strings.TrimSpace(res.Stderr)
		if msg == "" || msg == "[]" {
			return "[]", "", nil
		}
		if before, ok := strings.CutSuffix(msg, "[]"); ok {
			return "[]", strings.TrimSpace(before), nil
		}
		return "no output; the CLI said:\n" + msg, "", nil
	}
	out, err := maskSecrets(res.Stdout)
	if err != nil {
		return "", "", errResult("%v", err)
	}
	// A short secret grows when masked; the output cache counts on the read limit.
	if len(out) > s.run.OutputCap {
		return "", "", s.overLimit()
	}
	return out, strings.TrimSpace(res.Stderr), nil
}

func (s *Server) overLimit() *mcp.CallToolResult {
	return errResult("the output is over the %d-byte read limit. Narrow it with filter flags "+
		"(see yba_get_command_help).", s.run.OutputCap)
}

// NewHelpHome makes the empty HOME for help calls, so they never read a user config.
func NewHelpHome() (string, error) { return os.MkdirTemp("", "yba-mcp-help-") }
