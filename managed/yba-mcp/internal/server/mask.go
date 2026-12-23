/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"strings"
)

// masked replaces a secret value in the CLI output.
const masked = "********"

// secretFields are JSON field names, in lower case and with no underscores, whose values YBA
// returns unmasked (PLAT-23899): the webhook token, the Slack, webhook and DR webhook URLs, OTLP
// headers, and a kubeconfig sent without a name (yba provider kubernetes create
// --kubeconfig-file), which also comes back as KUBECONFIG_CONTENT in the provider and zone
// config maps. YBA before 2.29 also returns "token" (OTLP bearer, Splunk) unmasked (PLAT-20384).
// Every string under such a field is masked, so a headers map or a URL list is covered too.
var secretFields = map[string]bool{
	"token":             true,
	"tokenvalue":        true,
	"webhookurl":        true,
	"webhookurls":       true,
	"headers":           true,
	"kubeconfigcontent": true,
}

// fieldKey is the form of a JSON field name that secretFields uses.
func fieldKey(name string) string {
	return strings.ReplaceAll(strings.ToLower(name), "_", "")
}

// maskSecrets masks the values of secretFields in every JSON value of the output: a describe
// that matches several objects prints one JSON value for each. Output with nothing to mask is
// returned as it is. Output that may hold a secret field but does not decode is an error, so a
// secret never passes unmasked.
func maskSecrets(out string) (string, error) {
	if !hasSecretField(out) {
		return out, nil
	}
	var vals []any
	changed := false
	dec := json.NewDecoder(strings.NewReader(out))
	dec.UseNumber()
	for {
		var v any
		err := dec.Decode(&v)
		if err == io.EOF {
			break
		}
		if err != nil {
			return "", fmt.Errorf("the CLI output may hold a secret but is not JSON, so it " +
				"is not shown; narrow the command or use fields")
		}
		changed = walkMask(v, false) || changed
		vals = append(vals, v)
	}
	if !changed {
		return out, nil
	}
	var b bytes.Buffer
	enc := json.NewEncoder(&b)
	enc.SetEscapeHTML(false)
	enc.SetIndent("", "  ")
	for _, v := range vals {
		if err := enc.Encode(v); err != nil {
			return "", fmt.Errorf("masking the CLI output failed: %v", err)
		}
	}
	return b.String(), nil
}

// hasSecretField reports whether out may hold a secret field, so most output is not decoded.
func hasSecretField(out string) bool {
	low := fieldKey(out)
	for f := range secretFields {
		if strings.Contains(low, `"`+f+`"`) {
			return true
		}
	}
	return false
}

// walkMask masks the strings in v that are under a secret field, or all of them when secret is
// set. It reports whether it masked a value.
func walkMask(v any, secret bool) bool {
	changed := false
	switch t := v.(type) {
	case map[string]any:
		for k, e := range t {
			s := secret || secretFields[fieldKey(k)]
			if str, ok := e.(string); ok {
				if s && str != "" && str != masked {
					t[k] = masked
					changed = true
				}
				continue
			}
			changed = walkMask(e, s) || changed
		}
	case []any:
		for i, e := range t {
			if str, ok := e.(string); ok {
				if secret && str != "" && str != masked {
					t[i] = masked
					changed = true
				}
				continue
			}
			changed = walkMask(e, secret) || changed
		}
	}
	return changed
}
