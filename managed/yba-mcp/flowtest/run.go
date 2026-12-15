/*
 * Copyright (c) YugabyteDB, Inc.
 */

package main

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"time"

	"github.com/modelcontextprotocol/go-sdk/mcp"
)

// Confirmer answers the server's write confirmations with the action of the current step.
type Confirmer struct {
	mu     sync.Mutex
	action string
	msgs   []string
}

// Options returns client options whose elicitation handler is c.
func (c *Confirmer) Options() *mcp.ClientOptions {
	return &mcp.ClientOptions{ElicitationHandler: c.handle}
}

func (c *Confirmer) handle(_ context.Context, r *mcp.ElicitRequest) (*mcp.ElicitResult,
	error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.msgs = append(c.msgs, r.Params.Message)
	// A confirmation that the step did not expect is declined, so nothing runs.
	action := c.action
	if action == "" {
		action = "decline"
	}
	return &mcp.ElicitResult{Action: action}, nil
}

// arm sets the answer for the next call and clears the kept messages.
func (c *Confirmer) arm(action string) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.action, c.msgs = action, nil
}

func (c *Confirmer) messages() []string {
	c.mu.Lock()
	defer c.mu.Unlock()
	return append([]string{}, c.msgs...)
}

// Runner runs the steps of a flow on one client session.
type Runner struct {
	Session    *mcp.ClientSession
	Confirm    *Confirmer
	Values     map[string]string
	Log        io.Writer // progress for the user
	Transcript io.Writer // one JSON line per tool call
	// CallTimeout bounds one tool call; it must cover the time a write waits for its answer.
	CallTimeout time.Duration
}

// record is one transcript line.
type record struct {
	Time    time.Time `json:"time"`
	Step    string    `json:"step"`
	Tool    string    `json:"tool"`
	Args    any       `json:"args"`
	IsError bool      `json:"is_error"`
	Text    string    `json:"text"`
	Confirm []string  `json:"confirmations,omitempty"`
}

// Run runs steps in order and stops at the first failure.
func (r *Runner) Run(ctx context.Context, steps []Step) error {
	for i, s := range steps {
		fmt.Fprintf(r.Log, "step %d/%d: %s\n", i+1, len(steps), s.Name)
		if err := r.step(ctx, s); err != nil {
			fmt.Fprintf(r.Log, "  FAIL: %v\n", err)
			return fmt.Errorf("step %d (%s): %w", i+1, s.Name, err)
		}
		fmt.Fprintf(r.Log, "  ok\n")
	}
	return nil
}

func (r *Runner) step(ctx context.Context, s Step) error {
	args := subst(s.Args, r.Values)
	r.Confirm.arm(s.Confirm)
	text, isErr, err := r.call(ctx, s.Name, s.Tool, args)
	if err != nil {
		return err
	}
	msgs := r.Confirm.messages()
	if err := checkResult(s, r.Values, text, isErr, msgs); err != nil {
		return err
	}
	if s.Task != nil {
		if err := r.waitTask(ctx, s, args, text); err != nil {
			return err
		}
	}
	for name, path := range s.Save {
		v, err := jsonPath(text, path)
		if err != nil {
			return fmt.Errorf("save %s: %v", name, err)
		}
		r.Values[name] = v
		fmt.Fprintf(r.Log, "  saved %s=%s\n", name, v)
	}
	return nil
}

// checkResult applies the step's expectations to one tool result.
func checkResult(s Step, vals map[string]string, text string, isErr bool,
	msgs []string) error {
	e := s.Expect
	if want := subst(e.Error, vals).(string); want != "" {
		if !isErr || !strings.Contains(text, want) {
			return fmt.Errorf("want an error with %q, got (error=%t):\n%s", want, isErr,
				clip(text))
		}
	} else if isErr {
		return fmt.Errorf("tool returned an error:\n%s", clip(text))
	}
	for _, c := range substAll(e.Contains, vals) {
		if !strings.Contains(text, c) {
			return fmt.Errorf("result lacks %q:\n%s", c, clip(text))
		}
	}
	for _, c := range substAll(e.NotContains, vals) {
		if strings.Contains(text, c) {
			return fmt.Errorf("result has %q:\n%s", c, clip(text))
		}
	}
	if s.Confirm == "" && len(msgs) > 0 {
		return fmt.Errorf("the server asked for a confirmation that the step did not " +
			"expect; the harness declined it")
	}
	if s.Confirm != "" && e.Error == "" && len(msgs) != 1 {
		return fmt.Errorf("want 1 confirmation, got %d", len(msgs))
	}
	all := strings.Join(msgs, "\n")
	for _, c := range substAll(e.ConfirmContains, vals) {
		if !strings.Contains(all, c) {
			return fmt.Errorf("confirmation lacks %q:\n%s", c, clip(all))
		}
	}
	return nil
}

func (r *Runner) call(ctx context.Context, step, tool string, args any) (string, bool,
	error) {
	cctx, cancel := context.WithTimeout(ctx, r.CallTimeout)
	defer cancel()
	res, err := r.Session.CallTool(cctx, &mcp.CallToolParams{Name: tool, Arguments: args})
	rec := record{Time: time.Now().UTC(), Step: step, Tool: tool, Args: args}
	if tool == "yba_run_write" {
		rec.Confirm = r.Confirm.messages()
	}
	if err != nil {
		rec.IsError, rec.Text = true, "protocol error: "+err.Error()
		if werr := r.write(rec); werr != nil {
			return "", false, werr
		}
		return "", false, fmt.Errorf("%s: %v", tool, err)
	}
	var sb strings.Builder
	for _, c := range res.Content {
		if tc, ok := c.(*mcp.TextContent); ok {
			sb.WriteString(tc.Text)
		}
	}
	rec.IsError, rec.Text = res.IsError, sb.String()
	if err := r.write(rec); err != nil {
		return "", false, err
	}
	return rec.Text, res.IsError, nil
}

// write fails the step on a lost record: the secret scan reads the transcript.
func (r *Runner) write(rec record) error {
	if r.Transcript == nil {
		return nil
	}
	b, err := json.Marshal(rec)
	if err == nil {
		_, err = r.Transcript.Write(append(b, '\n'))
	}
	if err != nil {
		return fmt.Errorf("transcript: %v", err)
	}
	return nil
}

var startedTaskRE = regexp.MustCompile(`started as task ([0-9a-fA-F-]{36})`)

// Terminal task states of YBA.
var terminal = map[string]bool{"Success": true, "Failure": true, "Aborted": true}

// waitTask polls yba_get_task for the task in a write result until it ends or times out.
func (r *Runner) waitTask(ctx context.Context, s Step, args any, text string) error {
	m := startedTaskRE.FindStringSubmatch(text)
	if m == nil {
		return fmt.Errorf("the write started no task:\n%s", clip(text))
	}
	id := m[1]
	timeout, _ := parseDur(s.Task.Timeout, 30*time.Minute)
	every, _ := parseDur(s.Task.Interval, 15*time.Second)
	want := s.Task.Status
	if want == "" {
		want = "Success"
	}
	target := ""
	if a, ok := args.(map[string]any); ok {
		target, _ = a["target"].(string)
	}
	fmt.Fprintf(r.Log, "  task %s: waiting up to %s\n", id, timeout)
	deadline := time.Now().Add(timeout)
	last := ""
	for {
		out, isErr, err := r.call(ctx, s.Name+" (task)", "yba_get_task", map[string]any{
			"target": target, "task_uuid": id,
			"fields": []any{"status", "percent", "title"}})
		if err != nil {
			return err
		}
		if isErr {
			return fmt.Errorf("yba_get_task: %s", clip(out))
		}
		status, _ := jsonPath(out, "status")
		if status != last {
			fmt.Fprintf(r.Log, "  task %s: %s\n", id, status)
			last = status
		}
		if terminal[status] {
			if status != want {
				return fmt.Errorf("task %s ended %s, want %s:\n%s", id, status, want,
					clip(out))
			}
			return nil
		}
		if time.Now().Add(every).After(deadline) {
			return fmt.Errorf("task %s still %q after %s", id, status, timeout)
		}
		select {
		case <-ctx.Done():
			return ctx.Err()
		case <-time.After(every):
		}
	}
}

// jsonPath reads a dot path from a JSON tool result. A number segment indexes an array. A
// result that the server wrapped in a page ("items") or a note ("result") is unwrapped first.
func jsonPath(text, path string) (string, error) {
	var v any
	dec := json.NewDecoder(strings.NewReader(text))
	dec.UseNumber()
	if err := dec.Decode(&v); err != nil {
		return "", fmt.Errorf("result is not JSON")
	}
	if m, ok := v.(map[string]any); ok {
		if items, ok := m["items"]; ok {
			v = items
		} else if res, ok := m["result"]; ok {
			v = res
		}
	}
	for _, seg := range strings.Split(path, ".") {
		switch t := v.(type) {
		case map[string]any:
			next, ok := t[seg]
			if !ok {
				return "", fmt.Errorf("no key %q in path %q", seg, path)
			}
			v = next
		case []any:
			i, err := strconv.Atoi(seg)
			if err != nil || i < 0 || i >= len(t) {
				return "", fmt.Errorf("bad index %q in path %q (%d items)", seg, path, len(t))
			}
			v = t[i]
		default:
			return "", fmt.Errorf("path %q goes past a scalar at %q", path, seg)
		}
	}
	switch t := v.(type) {
	case string:
		return t, nil
	case json.Number:
		return t.String(), nil
	case bool:
		return strconv.FormatBool(t), nil
	}
	return "", fmt.Errorf("path %q is not a scalar", path)
}

func clip(s string) string {
	const max = 2000
	if len(s) <= max {
		return s
	}
	return s[:max] + "..."
}
