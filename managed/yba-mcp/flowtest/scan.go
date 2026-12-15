/*
 * Copyright (c) YugabyteDB, Inc.
 */

package main

import (
	"encoding/json"
	"fmt"
	"os"
	"sort"
	"strings"
)

// notSecret are YBA_MCP_ variables whose values a flow passes in flags on purpose: an
// address or a region. The scan skips them.
var notSecret = map[string]bool{
	"YBA_MCP_VAULT_ADDR": true, "YBA_MCP_AWS_REGION": true, "YBA_MCP_OCI_REGION": true,
}

// keyFiles are YBA_MCP_ variables that name a key file. The path is not secret, but the CLI
// sends the file content, so the scan looks for each body line of the PEM key in it (in the
// private_key field of a GCP JSON key). One line finds a key that is cut, rewrapped or escaped.
var keyFiles = map[string]bool{
	"YBA_MCP_GOOGLE_APPLICATION_CREDENTIALS": true, "YBA_MCP_OCI_PRIVATE_KEY_FILE": true,
}

// minSecretLen skips values too short to find without false hits.
const minSecretLen = 6

// SecretValues returns each set YBA_MCP_ variable by name, except notSecret and the short
// ones, which it names in short. A key file that cannot be read is named in short too.
func SecretValues(environ []string) (map[string]string, []string) {
	vals := map[string]string{}
	var short []string
	for _, kv := range environ {
		k, v, _ := strings.Cut(kv, "=")
		if !strings.HasPrefix(k, "YBA_MCP_") || v == "" || notSecret[k] {
			continue
		}
		if len(v) < minSecretLen {
			short = append(short, k)
			continue
		}
		if !keyFiles[k] {
			vals[k] = v
			continue
		}
		lines, err := keyLines(v)
		if err != nil || len(lines) == 0 {
			short = append(short, k+" (key file)")
		}
		for i, l := range lines {
			vals[fmt.Sprintf("%s (key line %d)", k, i+1)] = l
		}
	}
	sort.Strings(short)
	return vals, short
}

// keyLines returns the body lines of the PEM key in path, a PEM file or a GCP JSON key.
func keyLines(path string) ([]string, error) {
	b, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	text := string(b)
	var gcp struct {
		PrivateKey string `json:"private_key"`
	}
	if json.Unmarshal(b, &gcp) == nil && gcp.PrivateKey != "" {
		text = gcp.PrivateKey
	}
	var lines []string
	for _, l := range strings.Split(text, "\n") {
		l = strings.TrimSpace(l)
		if len(l) >= minSecretLen && !strings.HasPrefix(l, "-----") {
			lines = append(lines, l)
		}
	}
	return lines, nil
}

// Leak is a secret variable whose value is in a file. It never holds the value.
type Leak struct {
	File, Var string
}

func (l Leak) String() string { return fmt.Sprintf("%s: value of %s", l.File, l.Var) }

// ScanFiles looks for each secret value, as is and JSON-escaped, in each file. A file that
// does not exist is skipped, because the call log is off or did not rotate.
func ScanFiles(files []string, secrets map[string]string) ([]Leak, error) {
	names := make([]string, 0, len(secrets))
	for n := range secrets {
		names = append(names, n)
	}
	sort.Strings(names)
	var leaks []Leak
	for _, f := range files {
		b, err := os.ReadFile(f)
		if os.IsNotExist(err) {
			continue
		}
		if err != nil {
			return nil, err
		}
		text := string(b)
		for _, n := range names {
			if containsSecret(text, secrets[n]) {
				leaks = append(leaks, Leak{File: f, Var: n})
			}
		}
	}
	return leaks, nil
}

func containsSecret(text, v string) bool {
	if strings.Contains(text, v) {
		return true
	}
	q, _ := json.Marshal(v)
	return strings.Contains(text, string(q[1:len(q)-1]))
}
