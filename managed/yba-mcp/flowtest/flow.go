/*
 * Copyright (c) YugabyteDB, Inc.
 */

package main

import (
	"crypto/rand"
	"encoding/hex"
	"fmt"
	"os"
	"regexp"
	"sort"
	"strings"
	"time"

	"gopkg.in/yaml.v3"
)

// Flow is one scripted flow file.
type Flow struct {
	Name string `yaml:"name"`
	// Preview starts the server with --preview, for preview-only commands such as ear oci.
	Preview bool `yaml:"preview"`
	// Defaults are values that are not account-specific; a values file or FLOW_<NAME> wins.
	Defaults map[string]string `yaml:"defaults"`
	Steps    []Step            `yaml:"steps"`
}

// Step is one tool call and what it must return.
type Step struct {
	Name string   `yaml:"name"`
	Tags []string `yaml:"tags"`
	Tool string   `yaml:"tool"`
	Args any      `yaml:"args"`
	// Confirm is the answer to the write confirmation: accept, decline, or cancel.
	Confirm string    `yaml:"confirm"`
	Expect  Expect    `yaml:"expect"`
	Task    *TaskWait `yaml:"task"`
	// Save maps a value name to a dot path in the JSON result, for later steps.
	Save map[string]string `yaml:"save"`
}

// Expect holds the checks of a step. With no Error, the result must not be an error.
type Expect struct {
	Error           string   `yaml:"error"`
	Contains        []string `yaml:"contains"`
	NotContains     []string `yaml:"not_contains"`
	ConfirmContains []string `yaml:"confirm_contains"`
}

// TaskWait polls yba_get_task for the task that a write started.
type TaskWait struct {
	Timeout  string `yaml:"timeout"`
	Interval string `yaml:"interval"`
	Status   string `yaml:"status"`
}

var tools = map[string]bool{"yba_list_targets": true, "yba_search_commands": true,
	"yba_get_command_help": true, "yba_run_read": true, "yba_get_task": true,
	"yba_run_write": true}

// LoadFlow reads and checks a flow file.
func LoadFlow(path string) (*Flow, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var f Flow
	dec := yaml.NewDecoder(strings.NewReader(string(b)))
	dec.KnownFields(true)
	if err := dec.Decode(&f); err != nil {
		return nil, fmt.Errorf("%s: %w", path, err)
	}
	if len(f.Steps) == 0 {
		return nil, fmt.Errorf("%s: no steps", path)
	}
	for i, s := range f.Steps {
		where := fmt.Sprintf("%s: step %d (%s)", path, i+1, s.Name)
		if !tools[s.Tool] {
			return nil, fmt.Errorf("%s: unknown tool %q", where, s.Tool)
		}
		switch s.Confirm {
		case "", "accept", "decline", "cancel":
		default:
			return nil, fmt.Errorf("%s: confirm must be accept, decline, or cancel", where)
		}
		if s.Confirm != "" && s.Tool != "yba_run_write" {
			return nil, fmt.Errorf("%s: confirm is only for yba_run_write", where)
		}
		if s.Tool == "yba_run_write" && s.Confirm == "" && s.Expect.Error == "" {
			return nil, fmt.Errorf("%s: a write needs confirm, or expect.error for a "+
				"write that the server refuses before it asks", where)
		}
		if s.Task != nil {
			if s.Confirm != "accept" {
				return nil, fmt.Errorf("%s: task needs confirm: accept", where)
			}
			for _, d := range []string{s.Task.Timeout, s.Task.Interval} {
				if _, err := parseDur(d, 0); err != nil {
					return nil, fmt.Errorf("%s: %v", where, err)
				}
			}
		}
	}
	return &f, nil
}

func parseDur(s string, def time.Duration) (time.Duration, error) {
	if s == "" {
		return def, nil
	}
	return time.ParseDuration(s)
}

// Selected returns the steps to run: steps with no tags, and steps with a tag in tags. No
// tags runs every step.
func (f *Flow) Selected(tags []string) []Step {
	if len(tags) == 0 {
		return f.Steps
	}
	want := map[string]bool{}
	for _, t := range tags {
		want[t] = true
	}
	var out []Step
	for _, s := range f.Steps {
		keep := len(s.Tags) == 0
		for _, t := range s.Tags {
			keep = keep || want[t]
		}
		if keep {
			out = append(out, s)
		}
	}
	return out
}

var placeholderRE = regexp.MustCompile(`\$\{([A-Za-z0-9_]+)\}`)

// placeholders adds the value names used in v to into.
func placeholders(v any, into map[string]bool) {
	switch t := v.(type) {
	case string:
		for _, m := range placeholderRE.FindAllStringSubmatch(t, -1) {
			into[m[1]] = true
		}
	case []any:
		for _, e := range t {
			placeholders(e, into)
		}
	case []string:
		for _, e := range t {
			placeholders(e, into)
		}
	case map[string]any:
		for _, e := range t {
			placeholders(e, into)
		}
	case map[string]string:
		for _, e := range t {
			placeholders(e, into)
		}
	}
}

func stepPlaceholders(s Step, into map[string]bool) {
	placeholders(s.Args, into)
	placeholders(s.Expect.Error, into)
	placeholders(s.Expect.Contains, into)
	placeholders(s.Expect.NotContains, into)
	placeholders(s.Expect.ConfirmContains, into)
}

// Missing returns the value names that steps use but that vals does not set and no earlier
// step saves.
func Missing(steps []Step, vals map[string]string) []string {
	saved := map[string]bool{}
	miss := map[string]bool{}
	for _, s := range steps {
		used := map[string]bool{}
		stepPlaceholders(s, used)
		for n := range used {
			if _, ok := vals[n]; !ok && !saved[n] {
				miss[n] = true
			}
		}
		for n := range s.Save {
			saved[n] = true
		}
	}
	return sortedKeys(miss)
}

// Needed returns the value names that steps use and do not save, by tag ("" is untagged).
func Needed(steps []Step) map[string][]string {
	saved := map[string]bool{}
	for _, s := range steps {
		for n := range s.Save {
			saved[n] = true
		}
	}
	byTag := map[string]map[string]bool{}
	for _, s := range steps {
		used := map[string]bool{}
		stepPlaceholders(s, used)
		tags := s.Tags
		if len(tags) == 0 {
			tags = []string{""}
		}
		for _, t := range tags {
			if byTag[t] == nil {
				byTag[t] = map[string]bool{}
			}
			for n := range used {
				if !saved[n] && !builtins[n] {
					byTag[t][n] = true
				}
			}
		}
	}
	out := map[string][]string{}
	for t, m := range byTag {
		out[t] = sortedKeys(m)
	}
	return out
}

// builtins are set by the harness, not by the user.
var builtins = map[string]bool{"TARGET": true, "RUN_ID": true}

func sortedKeys(m map[string]bool) []string {
	out := make([]string, 0, len(m))
	for k := range m {
		out = append(out, k)
	}
	sort.Strings(out)
	return out
}

// subst replaces each ${NAME} in the strings of v. A name with no value stays as is, and
// Missing reports it before the run.
func subst(v any, vals map[string]string) any {
	switch t := v.(type) {
	case string:
		return placeholderRE.ReplaceAllStringFunc(t, func(m string) string {
			if val, ok := vals[m[2:len(m)-1]]; ok {
				return val
			}
			return m
		})
	case []any:
		out := make([]any, len(t))
		for i, e := range t {
			out[i] = subst(e, vals)
		}
		return out
	case map[string]any:
		out := make(map[string]any, len(t))
		for k, e := range t {
			out[k] = subst(e, vals)
		}
		return out
	}
	return v
}

func substAll(ss []string, vals map[string]string) []string {
	out := make([]string, len(ss))
	for i, s := range ss {
		out[i] = subst(s, vals).(string)
	}
	return out
}

// Values merges, from lowest to highest: flow defaults, the values file, FLOW_<NAME> in the
// environment, and the builtins.
func Values(f *Flow, file, target string, environ []string) (map[string]string, error) {
	vals := map[string]string{}
	for k, v := range f.Defaults {
		vals[k] = v
	}
	if file != "" {
		b, err := os.ReadFile(file)
		if err != nil {
			return nil, err
		}
		var m map[string]string
		if err := yaml.Unmarshal(b, &m); err != nil {
			return nil, fmt.Errorf("%s: %w", file, err)
		}
		for k, v := range m {
			vals[k] = v
		}
	}
	for _, kv := range environ {
		k, v, _ := strings.Cut(kv, "=")
		if n, ok := strings.CutPrefix(k, "FLOW_"); ok && n != "" {
			vals[n] = v
		}
	}
	vals["TARGET"] = target
	vals["RUN_ID"] = runID()
	return vals, nil
}

// runID is short, lower case, and starts with a letter, so names with it fit GCP and k8s.
func runID() string {
	b := make([]byte, 3)
	_, _ = rand.Read(b)
	return "f" + hex.EncodeToString(b)
}
