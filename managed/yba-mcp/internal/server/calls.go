/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"context"
	"encoding/json"
	"fmt"
	"os"
	"regexp"
	"strings"
	"sync"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/calllog"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/classes"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/runner"
)

// callRecord collects what a tool call ran, for the call log.
type callRecord struct {
	mu       sync.Mutex
	command  []string
	flags    map[string]any
	exitCode *int
	status   string
}

type recordKey struct{}

// logCalls wraps every tool handler, so a new tool is logged with no code of its own.
func (s *Server) logCalls(next mcp.MethodHandler) mcp.MethodHandler {
	return func(ctx context.Context, method string, req mcp.Request) (mcp.Result, error) {
		creq, ok := req.(*mcp.CallToolRequest)
		if method != "tools/call" || !ok || s.CallLog == nil {
			return next(ctx, method, req)
		}
		rec := &callRecord{}
		start := s.now()
		res, err := next(context.WithValue(ctx, recordKey{}, rec), method, req)
		e := modelArgs(creq.Params.Arguments)
		e.Time, e.Tool, e.Client = start.UTC(), creq.Params.Name, clientName(creq.Session)
		e.Duration = s.now().Sub(start).Milliseconds()
		cr, _ := res.(*mcp.CallToolResult)
		e.Error = err != nil || cr == nil || cr.IsError
		rec.mu.Lock()
		if rec.command != nil {
			e.Command, e.Flags = rec.command, rec.flags
		}
		e.ExitCode, e.Status = rec.exitCode, rec.status
		if e.Status == "" {
			e.Status = calllog.StatusNotRun
		}
		rec.mu.Unlock()
		if werr := s.CallLog.Write(e); werr != nil {
			// stdout is the MCP stream, so the failure goes to stderr, once.
			s.logWarn.Do(func() {
				fmt.Fprintf(os.Stderr, "yba-mcp: call log %s: %v; calls still run\n",
					s.CallLog.Path, werr)
			})
		}
		return res, err
	}
}

func clientName(ss *mcp.ServerSession) string {
	if ss == nil {
		return ""
	}
	if p := ss.InitializeParams(); p != nil && p.ClientInfo != nil {
		return p.ClientInfo.Name
	}
	return ""
}

// modelArgs reads the target, command, and flag names that the model passed. A refused call
// can hold a secret under any name, in a flag name or in a command word, so values come only
// from a built argv (noteArgs), and a flag name or command word that is not a plain name is not
// logged.
func modelArgs(raw json.RawMessage) calllog.Entry {
	var a struct {
		Target  string         `json:"target"`
		Command []string       `json:"command"`
		Flags   map[string]any `json:"flags"`
	}
	_ = json.Unmarshal(raw, &a)
	var flags map[string]any
	if len(a.Flags) > 0 {
		flags = make(map[string]any, len(a.Flags))
		odd := 0
		for n := range a.Flags {
			if !flagWordRE.MatchString(n) {
				// Keys must stay apart, so each odd name gets its own number.
				odd++
				n = fmt.Sprintf("<name not logged %d>", odd)
			}
			flags[n] = notLogged
		}
	}
	for i, w := range a.Command {
		if !commandWordRE.MatchString(w) {
			a.Command[i] = notLogged
		}
	}
	return calllog.Entry{Target: a.Target, Command: a.Command, Flags: flags}
}

// commandWordRE matches a CLI command name, such as storage-config.
var commandWordRE = regexp.MustCompile(`^[a-z][a-z0-9-]*$`)

// flagWordRE matches a flag name as the model may write it, such as --backup-location.
var flagWordRE = regexp.MustCompile(`^-{0,2}[A-Za-z][A-Za-z0-9_-]*$`)

// secretNameRE catches secret-like flag names that SecretFlags does not list.
var secretNameRE = regexp.MustCompile(`(?i)password|secret|token|api-?key`)

const (
	redacted  = "<redacted>"
	notLogged = "<not logged>"
)

// redact copies flags with the values of secret flags removed. Names are matched in lower
// case with '_' as '-', so Access_Key_Id matches access-key-id.
func redact(flags map[string]any) map[string]any {
	if len(flags) == 0 {
		return nil
	}
	out := make(map[string]any, len(flags))
	for n, v := range flags {
		name := strings.ReplaceAll(strings.ToLower(strings.TrimLeft(n, "-_")), "_", "-")
		if _, ok := classes.SecretFlags[name]; ok || secretNameRE.MatchString(name) {
			v = redacted
		}
		out[n] = v
	}
	return out
}

// noteArgs notes in the call record the argv that BuildArgs built, so a call that passed
// BuildArgs logs its flag values even when no CLI runs, for example over the rate limit.
func noteArgs(ctx context.Context, args []string) {
	if rec, ok := ctx.Value(recordKey{}).(*callRecord); ok {
		path, flags := argvFlags(args)
		rec.mu.Lock()
		rec.command, rec.flags = path, flags
		rec.mu.Unlock()
	}
}

// argvFlags splits the argv that ran into its command path and its flags, without the flags
// that the server adds. The model can never pass a reserved flag, so the server added each one.
func argvFlags(args []string) ([]string, map[string]any) {
	var path []string
	flags := map[string]any{}
	for i := 0; i < len(args); i++ {
		a := args[i]
		if !strings.HasPrefix(a, "-") {
			if len(flags) == 0 {
				path = append(path, a)
			}
			continue
		}
		name, val, hasVal := strings.Cut(strings.TrimLeft(a, "-"), "=")
		if name == "o" || classes.ReservedFlags[name] {
			// Only --config and -o take their value as the next arg.
			if !hasVal && (name == "config" || name == "o" || name == "output") {
				i++
			}
			continue
		}
		if !hasVal {
			val = "true"
		}
		if prev, ok := flags[name]; ok {
			if l, ok := prev.([]string); ok {
				flags[name] = append(l, val)
			} else {
				flags[name] = []string{prev.(string), val}
			}
		} else {
			flags[name] = val
		}
	}
	return path, redact(flags)
}

// runCLI runs the CLI and notes the argv, status, and exit code in the call record. Every CLI
// run of a tool goes through it. Only a confirmed write sets write, which passes its secrets.
func (s *Server) runCLI(ctx context.Context, home string, args []string,
	write bool) (runner.Result, error) {
	run := s.run.Run
	if write {
		run = s.run.RunWrite
	}
	res, err := run(ctx, home, args)
	noteArgs(ctx, args)
	if rec, ok := ctx.Value(recordKey{}).(*callRecord); ok {
		rec.mu.Lock()
		switch {
		case err == nil:
			code := res.ExitCode
			rec.exitCode, rec.status = &code, calllog.StatusRan
		case res.Started:
			rec.exitCode, rec.status = nil, calllog.StatusKilled
		default:
			rec.exitCode, rec.status = nil, calllog.StatusNotRun
		}
		rec.mu.Unlock()
	}
	return res, err
}

// rateLimiter allows Limit CLI runs per target in any one-minute window.
type rateLimiter struct {
	mu    sync.Mutex
	calls map[string][]time.Time
}

// allow counts a call to target at now, or returns how long to wait for a free slot.
func (r *rateLimiter) allow(target string, limit int, now time.Time) (time.Duration, bool) {
	r.mu.Lock()
	defer r.mu.Unlock()
	if r.calls == nil {
		r.calls = map[string][]time.Time{}
	}
	ts := r.calls[target]
	for len(ts) > 0 && now.Sub(ts[0]) >= time.Minute {
		ts = ts[1:]
	}
	if len(ts) >= limit {
		r.calls[target] = ts
		return ts[0].Add(time.Minute).Sub(now), false
	}
	r.calls[target] = append(ts, now)
	return 0, true
}

func (s *Server) now() time.Time {
	if s.Now != nil {
		return s.Now()
	}
	return time.Now()
}
