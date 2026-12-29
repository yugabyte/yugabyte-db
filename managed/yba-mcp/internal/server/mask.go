/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"bytes"
	"encoding/json"
	"fmt"
	"strings"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/shape"
)

// masked replaces a secret value in the CLI output.
const masked = "********"

// secretFields are JSON field names, in lower case and with no underscores, whose values YBA
// returns unmasked (PLAT-23899): the webhook token, the Slack, webhook and DR webhook URLs, OTLP
// headers, and a kubeconfig sent without a name (yba provider kubernetes create
// --kubeconfig-file), which also comes back as KUBECONFIG_CONTENT in the provider and zone
// config maps. YBA before 2.29 also returns "token" (OTLP bearer, Splunk) unmasked (PLAT-20384).
// Every scalar under such a field is masked, so a headers map or a URL list is covered too.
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
	vals, err := shape.DecodeAll(out)
	if err != nil {
		return "", fmt.Errorf("the CLI output may hold a secret but is not JSON, so it " +
			"is not shown. Narrow it with filter flags (see yba_get_command_help).")
	}
	changed := false
	for _, v := range vals {
		changed = walkMask(v, false) || changed
	}
	if !changed {
		return out, nil
	}
	var b bytes.Buffer
	enc := json.NewEncoder(&b)
	enc.SetEscapeHTML(false)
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

// walkMask masks the scalars in v that are under a secret field, or all of them when secret is
// set. It reports whether it masked a value.
func walkMask(v any, secret bool) bool {
	changed := false
	switch t := v.(type) {
	case map[string]any:
		for k, e := range t {
			s := secret || secretFields[fieldKey(k)]
			if m, ok := maskScalar(e, s); ok {
				t[k] = m
				changed = true
				continue
			}
			changed = walkMask(e, s) || changed
		}
	case []any:
		for i, e := range t {
			if m, ok := maskScalar(e, secret); ok {
				t[i] = m
				changed = true
				continue
			}
			changed = walkMask(e, secret) || changed
		}
	}
	return changed
}

// maskScalar returns masked for a string, number or boolean under a secret field. An empty
// string, null and a value that is already masked are kept.
func maskScalar(e any, secret bool) (string, bool) {
	if !secret {
		return "", false
	}
	switch t := e.(type) {
	case string:
		return masked, t != "" && t != masked
	case json.Number, bool:
		return masked, true
	}
	return "", false
}
