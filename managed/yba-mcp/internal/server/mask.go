/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"bytes"
	"encoding/json"
	"strings"
)

// masked replaces a secret value in the CLI output.
const masked = "********"

// secretFields are JSON field names, in lower case, whose values YBA returns unmasked
// (PLAT-23899): the webhook token, the Slack, webhook and DR webhook URLs, OTLP headers, and a
// kubeconfig sent without a name (yba provider kubernetes create --kubeconfig-file).
// YBA before 2.29 also returns "token" (OTLP bearer, Splunk) unmasked (PLAT-20384).
// Every string under such a field is masked, so a headers map or a URL list is covered too.
var secretFields = map[string]bool{
	"token":       true,
	"tokenvalue":  true,
	"webhookurl":  true,
	"webhookurls": true,
	"headers":     true,
	// Set at the provider, region or zone level.
	"kubeconfigcontent": true,
}

// maskSecrets masks the values of secretFields anywhere in JSON output. Output that is not one
// JSON value is returned as it is, and so is JSON with nothing to mask.
func maskSecrets(out string) string {
	if !hasSecretField(out) {
		return out
	}
	var v any
	dec := json.NewDecoder(strings.NewReader(out))
	dec.UseNumber()
	if err := dec.Decode(&v); err != nil || dec.More() {
		return out
	}
	if !walkMask(v, false) {
		return out
	}
	var b bytes.Buffer
	enc := json.NewEncoder(&b)
	enc.SetEscapeHTML(false)
	enc.SetIndent("", "  ")
	if err := enc.Encode(v); err != nil {
		return out
	}
	return b.String()
}

// hasSecretField reports whether out may hold a secret field, so most output is not decoded.
func hasSecretField(out string) bool {
	low := strings.ToLower(out)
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
			s := secret || secretFields[strings.ToLower(k)]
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
