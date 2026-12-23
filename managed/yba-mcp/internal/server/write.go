/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/hex"
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"
	"gopkg.in/yaml.v3"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/classes"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/shape"
	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/targets"
)

const (
	// confirmTTL is how long the user has to answer a confirmation.
	confirmTTL = 10 * time.Minute
	maxPending = 16
	confirmID  = "confirm"
)

// pendingWrite is a write that waits for the user's answer. digest names the exact argv on
// the exact target, so an answer applies only to the call that the user saw.
type pendingWrite struct {
	digest string
	at     time.Time
}

type writeIn struct {
	Target  string         `json:"target" jsonschema:"target from yba_list_targets; required"`
	Command []string       `json:"command" jsonschema:"command path, e.g. [\"backup\",\"create\"]"`
	Flags   map[string]any `json:"flags,omitempty" jsonschema:"flag name to a value or a list"`
}

func (s *Server) runWrite(ctx context.Context, req *mcp.CallToolRequest,
	in writeIn) (*mcp.CallToolResult, any, error) {
	// A write never picks the only target: a wrong YBA is the costly mistake.
	if strings.TrimSpace(in.Target) == "" {
		return errResult("a write needs 'target'; get the names from yba_list_targets. " +
			"Nothing ran."), nil, nil
	}
	p, errRes := s.prepare(in.Target, in.Command, in.Flags, classes.Write)
	if errRes != nil {
		return errRes, nil, nil
	}
	args, err := absFileArgs(p.key, p.args)
	if err != nil {
		return errResult("%v. Nothing ran.", err), nil, nil
	}
	if err := checkSecretEndpoints(p.key, args); err != nil {
		return errResult("%v. Nothing ran.", err), nil, nil
	}
	if err := checkTemplate(p.key, args); err != nil {
		return errResult("%v. Nothing ran.", err), nil, nil
	}
	// The CLI returns at once; the model follows a task with yba_get_task.
	args = append(args, "--wait=false")
	noteArgs(ctx, args)
	if !canConfirm(req) {
		return errResult("this AI client does not support elicitation, so yba-mcp cannot ask " +
			"the user to confirm the write. Nothing ran. Use a client with elicitation, or " +
			"run the command in a terminal."), nil, nil
	}
	digest := writeDigest(p.tg, args)
	if len(req.Params.InputResponses) == 0 && req.Params.RequestState == "" {
		// The write takes its rate-limit slot now, so the limit never refuses a confirmed write.
		if errRes := s.rateLimited(p.tg); errRes != nil {
			return errRes, nil, nil
		}
		nonce, err := s.addPending(digest)
		if err != nil {
			return errResult("%v", err), nil, nil
		}
		return &mcp.CallToolResult{
			InputRequests: mcp.InputRequestMap{confirmID: &mcp.ElicitParams{Mode: "form",
				Message: confirmText(p.key, p.tg, args, manifest.SecretVars(args),
					secretEndpointLines(p.key, args)),
				// No fields: accept, decline, or cancel is the whole answer.
				RequestedSchema: map[string]any{"type": "object",
					"properties": map[string]any{}}}},
			RequestState: nonce,
		}, nil, nil
	}
	if !s.takePending(req.Params.RequestState, digest) {
		return errResult("the confirmation does not match this call, or it expired or was " +
			"used. Nothing ran. Call yba_run_write again to ask the user."), nil, nil
	}
	ans, _ := req.Params.InputResponses[confirmID].(*mcp.ElicitResult)
	switch {
	case ans == nil:
		return errResult("no answer to the confirmation. Nothing ran."), nil, nil
	case ans.Action == "decline":
		return errResult("the user declined the write. Nothing ran. Do not try again " +
			"unless the user asks."), nil, nil
	case ans.Action != "accept":
		return errResult("the user cancelled the confirmation. Nothing ran."), nil, nil
	}
	// The user saw the template path, not its content, so check the file again now.
	if err := checkTemplate(p.key, args); err != nil {
		return errResult("%v. Nothing ran.", err), nil, nil
	}
	// Before protocol 2026-07-28 the answer comes inside this call, so a client timeout can
	// cancel ctx after the POST. The run keeps only the runner's own timeout.
	out, warn, errRes := s.execWarn(context.WithoutCancel(ctx), p.tg, args, true)
	if errRes != nil {
		return errRes, nil, nil
	}
	note := "the write ran. "
	if id := taskUUID(out); id != "" {
		note = fmt.Sprintf("the write started as task %s; follow it with yba_get_task. ", id)
	}
	if warn != "" {
		note += "the CLI also printed: " + warn + " "
	}
	return textResult(false, fitWrite(out, note, s.budget)), nil, nil
}

// fitWrite fits the output of a write. A write takes no offset, output_id or fields, so an
// output over the budget is cut as text, never paged or outlined with a "call again" note.
func fitWrite(out, note string, budget int) string {
	// Fit re-indents JSON, so compact output under the budget can still be paged or outlined.
	if len(out)+len(note) < budget-200 {
		if s, again := shape.FitPage(out, shape.Request{Note: note, Budget: budget}); !again &&
			!truncated(s) {
			return s
		}
	}
	return shape.Fit(out, shape.Request{Note: note + "the output is cut; check the result " +
		"with a list or describe, and do not run the write again. ", Budget: budget,
		Text: true})
}

// truncated reports a fitted JSON result that leaves part of the output out.
func truncated(s string) bool {
	var r struct {
		Truncated bool `json:"truncated"`
	}
	return json.Unmarshal([]byte(s), &r) == nil && r.Truncated
}

// templateFileKeys are the keys of a universe create template that make the CLI read a local
// file that the confirmation does not show.
var templateFileKeys = []string{"kubernetes-universe-overrides-file-path",
	"kubernetes-az-overrides-file-path"}

// checkTemplate refuses a universe create whose --config-template names more local files.
// The CLI reads them and sends their content to YBA, so they must be flags the user sees.
func checkTemplate(key string, args []string) error {
	if key != "universe create" {
		return nil
	}
	path := ""
	for _, a := range args {
		if name, val, ok := flagArg(a); ok && name == "config-template" {
			path = val
		}
	}
	if path == "" {
		return nil
	}
	switch strings.ToLower(filepath.Ext(path)) {
	case ".yaml", ".yml", ".json":
	default:
		return fmt.Errorf("the config template must be a .yaml, .yml or .json file")
	}
	b, err := os.ReadFile(path)
	if err != nil {
		return fmt.Errorf("cannot read the config template: %v", err)
	}
	var top map[string]any
	if err := yaml.Unmarshal(b, &top); err != nil {
		return fmt.Errorf("cannot parse the config template: %v", err)
	}
	for k := range top {
		for _, f := range templateFileKeys {
			// Viper matches keys in any case.
			if strings.EqualFold(k, f) {
				return fmt.Errorf("the config template sets %s; pass it as the --%s flag, "+
					"so the confirmation shows the file", k, f)
			}
		}
	}
	return nil
}

// canConfirm reports whether the client can show a form elicitation. A client that lists only
// URL mode cannot.
func canConfirm(req *mcp.CallToolRequest) bool {
	caps := req.ClientCapabilities()
	if caps == nil || caps.Elicitation == nil {
		return false
	}
	return caps.Elicitation.Form != nil || caps.Elicitation.URL == nil
}

func writeDigest(tg targets.Target, args []string) string {
	h := sha256.Sum256([]byte(strings.Join(append([]string{tg.Name, tg.Host}, args...),
		"\x00")))
	return hex.EncodeToString(h[:])
}

// addPending keeps a write for its answer and returns the nonce that the client echoes back
// as the request state.
func (s *Server) addPending(digest string) (string, error) {
	b := make([]byte, 16)
	if _, err := rand.Read(b); err != nil {
		return "", fmt.Errorf("make a confirmation id: %v", err)
	}
	nonce := hex.EncodeToString(b)
	now := time.Now()
	s.mu.Lock()
	defer s.mu.Unlock()
	for k, w := range s.pending {
		if now.Sub(w.at) > confirmTTL {
			delete(s.pending, k)
		}
	}
	for len(s.pending) >= maxPending {
		oldest := ""
		for k, w := range s.pending {
			if oldest == "" || w.at.Before(s.pending[oldest].at) {
				oldest = k
			}
		}
		delete(s.pending, oldest)
	}
	s.pending[nonce] = pendingWrite{digest: digest, at: now}
	return nonce, nil
}

// takePending removes the nonce, so that one answer runs at most one write, and reports
// whether it was issued for this digest in the last confirmTTL.
func (s *Server) takePending(nonce, digest string) bool {
	s.mu.Lock()
	defer s.mu.Unlock()
	w, ok := s.pending[nonce]
	delete(s.pending, nonce)
	return ok && w.digest == digest && time.Since(w.at) <= confirmTTL
}

// confirmText is what the user sees before a write runs. secrets are the names of the
// YBA_MCP_ variables that the write gets; their values never show. endpoints say where a
// secret goes (secretEndpointLines).
func confirmText(key string, tg targets.Target, args, secrets, endpoints []string) string {
	var files, skips []string
	for _, a := range args {
		name, val, ok := flagArg(a)
		if !ok {
			continue
		}
		if why, ok := classes.FileFlagReason(key + " --" + name); ok {
			files = append(files, fmt.Sprintf("  --%s %s (%s)", name, quoteArg(val), why))
		}
		if classes.SkipsSafetyCheck(key, name) {
			skips = append(skips, "  --"+name+"="+quoteArg(val))
		}
	}
	quoted := make([]string, len(args))
	for i, a := range args {
		quoted[i] = quoteArg(a)
	}
	text := fmt.Sprintf("Run this write on target %s (%s)?\n\nyba %s\n", tg.Name, tg.Host,
		strings.Join(quoted, " "))
	if len(files) > 0 {
		text += "\nPaths in this command (the CLI reads a local file only where the reason " +
			"says so):\n" + strings.Join(files, "\n") + "\n"
	}
	if len(skips) > 0 {
		text += "\nFlags that skip a safety check:\n" + strings.Join(skips, "\n") + "\n"
	}
	if len(secrets) > 0 {
		text += "\nSecret variables the CLI gets, each passed without its YBA_MCP_ prefix: " +
			strings.Join(secrets, ", ") + "\n"
	}
	if len(endpoints) > 0 {
		text += "\nWhere a secret goes:\n" + strings.Join(endpoints, "\n") + "\n"
	}
	return text
}

// flagArg splits a "--name=value" arg.
func flagArg(a string) (name, val string, ok bool) {
	rest, ok := strings.CutPrefix(a, "--")
	if !ok {
		return "", "", false
	}
	return strings.Cut(rest, "=")
}

// absFileArgs makes each local path of a write absolute, so the confirmation shows the file
// that the CLI reads; a relative path resolves against the server's working dir.
func absFileArgs(key string, args []string) ([]string, error) {
	out := append([]string{}, args...)
	for i, a := range out {
		name, val, ok := flagArg(a)
		if !ok || val == "" {
			continue
		}
		why, _ := classes.FileFlagReason(key + " --" + name)
		switch why {
		case classes.ReadsLocalFile:
			abs, err := filepath.Abs(val)
			if err != nil {
				return nil, fmt.Errorf("--%s: %v", name, err)
			}
			out[i] = "--" + name + "=" + abs
		case classes.ReadsLocalFields:
			// The CLI splits the value on "::" and each field on "=", with no trimming.
			fields := strings.Split(val, "::")
			for j, f := range fields {
				k, v, ok := strings.Cut(f, "=")
				if !ok || v == "" || (k != "config-file-path" && k != "overrides-file-path") {
					continue
				}
				abs, err := filepath.Abs(v)
				if err != nil {
					return nil, fmt.Errorf("--%s %s: %v", name, k, err)
				}
				fields[j] = k + "=" + abs
			}
			out[i] = "--" + name + "=" + strings.Join(fields, "::")
		}
	}
	return out, nil
}

// secretEndpoint is a flag whose URL gets a secret as is, not only a request signed with it.
// When the user set YBA_MCP_<pin>, the flag must equal it.
type secretEndpoint struct {
	secret, flag, pin string
}

// secretEndpoints is from managed/yba-cli/cmd and the YBA client of each create.
var secretEndpoints = map[string][]secretEndpoint{
	"ear hashicorp-vault create":  {{"VAULT_TOKEN", "vault-address", "VAULT_ADDR"}},
	"eit hashicorp-vault create":  {{"VAULT_TOKEN", "vault-address", "VAULT_ADDR"}},
	"storage-config azure create": {{"AZURE_STORAGE_SAS_TOKEN", "backup-location", ""}},
}

// flagValues returns each value of --name in args.
func flagValues(args []string, name string) []string {
	var vals []string
	for _, a := range args {
		if v, ok := strings.CutPrefix(a, "--"+name+"="); ok {
			vals = append(vals, v)
		}
	}
	return vals
}

// checkSecretEndpoints refuses an endpoint flag that differs from the address the user pinned
// with YBA_MCP_<pin>, so the model cannot send the user's secret to another host.
func checkSecretEndpoints(key string, args []string) error {
	for _, e := range secretEndpoints[key] {
		if e.pin == "" {
			continue
		}
		pin, ok := os.LookupEnv(manifest.SecretEnvPrefix + e.pin)
		if !ok {
			continue
		}
		for _, v := range flagValues(args, e.flag) {
			if strings.TrimRight(v, "/") != strings.TrimRight(pin, "/") {
				return fmt.Errorf("--%s %s differs from %s%s, which the user set; %s goes "+
					"only there. Leave out --%s", e.flag, quoteArg(v),
					manifest.SecretEnvPrefix, e.pin, e.secret, e.flag)
			}
		}
	}
	return nil
}

// secretEndpointLines names, for each YBA_MCP_ secret the write gets, the endpoint flag that
// receives it, so the user sees the host before the secret goes there.
func secretEndpointLines(key string, args []string) []string {
	var lines []string
	for _, e := range secretEndpoints[key] {
		if _, ok := os.LookupEnv(manifest.SecretEnvPrefix + e.secret); !ok {
			continue
		}
		vals := flagValues(args, e.flag)
		for _, v := range vals {
			lines = append(lines, fmt.Sprintf("  %s goes to --%s %s", e.secret, e.flag,
				quoteArg(v)))
		}
		if _, ok := os.LookupEnv(manifest.SecretEnvPrefix + e.pin); len(vals) == 0 &&
			e.pin != "" && ok {
			lines = append(lines, fmt.Sprintf("  %s goes to the address in %s%s", e.secret,
				manifest.SecretEnvPrefix, e.pin))
		}
	}
	return lines
}

var plainArgRE = regexp.MustCompile(`^[A-Za-z0-9_./:=@,+%~-]*$`)

// quoteArg quotes an argument with a space, a quote, or a control character, so that a value
// from the model cannot add lines to the confirmation.
func quoteArg(a string) string {
	if a != "" && plainArgRE.MatchString(a) {
		return a
	}
	return strconv.QuoteToASCII(a)
}

// taskUUID returns the task UUID in the CLI output of a write, which is a task or a list of
// one task.
func taskUUID(out string) string {
	type taskRef struct {
		TaskUUID string `json:"taskUUID"`
	}
	var one taskRef
	if json.Unmarshal([]byte(out), &one) == nil && uuidRE.MatchString(one.TaskUUID) {
		return one.TaskUUID
	}
	var list []taskRef
	if json.Unmarshal([]byte(out), &list) == nil && len(list) == 1 &&
		uuidRE.MatchString(list[0].TaskUUID) {
		return list[0].TaskUUID
	}
	return ""
}
