/*
 * Copyright (c) YugabyteDB, Inc.
 */

package server

import (
	"strings"
	"testing"
)

func TestMaskSecrets(t *testing.T) {
	in := `[
 {"name": "hook", "params": {"channelType": "WebHook", "webhookUrl": "https://h/x?k=1",
  "httpAuth": {"type": "TOKEN", "tokenHeader": "Authorization", "TokenValue": "Bearer t1"}}},
 {"name": "slack", "params": {"webhookUrl": "https://hooks.slack.com/services/T/B/C"}},
 {"name": "otlp", "config": {"endpoint": "https://otel:4317", "timeoutSeconds": 12345678901234567,
  "headers": {"Authorization": "Bearer t2", "X-Org": "o1"}}},
 {"name": "dr", "webhookUrls": ["https://a/1", "https://b/2"]},
 {"name": "old", "config": {"bearerToken": {"token": "t3"}, "splunk": {"Token": "t4"}}},
 {"name": "k8s", "details": {"cloudInfo": {"kubernetes": {"kubeConfigContent": "apiVersion: k1",
  "kubernetesStorageClass": "standard"}}}, "regions": [{"details": {"cloudInfo": {"kubernetes":
  {"kubeConfigContent": "apiVersion: k2"}}}}]}
]`
	out, err := maskSecrets(in)
	if err != nil {
		t.Fatal(err)
	}
	for _, secret := range []string{"https://h/x", "Bearer t1", "hooks.slack.com", "Bearer t2",
		"o1", "https://a/1", "https://b/2", `"t3"`, `"t4"`,
		"apiVersion: k1", "apiVersion: k2"} {
		if strings.Contains(out, secret) {
			t.Errorf("%q is not masked:\n%s", secret, out)
		}
	}
	for _, keep := range []string{`"tokenHeader":"Authorization"`, `"https://otel:4317"`,
		"12345678901234567", `"Authorization":"********"`,
		`"kubernetesStorageClass":"standard"`} {
		if !strings.Contains(out, keep) {
			t.Errorf("want %s in:\n%s", keep, out)
		}
	}
}

func TestMaskSecretsKeepsOtherOutput(t *testing.T) {
	for _, in := range []string{
		`[{"name": "u1", "url": "https://h", "headers": {}, "webhookUrl": ""}]`,
		"universe list --name=u1 -o json",
		`{"a": 1} {"b": 2}`,
		`{"webhookUrl": "********"}`,
		`{"authTokenIssueDate": "2026-01-01", "tokenHeader": "Authorization"}`,
	} {
		if out, err := maskSecrets(in); err != nil || out != in {
			t.Errorf("changed %q to %q (%v)", in, out, err)
		}
	}
}

// A describe that matches several objects prints one JSON value for each.
func TestMaskSecretsEveryValue(t *testing.T) {
	in := `{"name": "Hook", "params": {"webhookUrl": "https://a/1"}}
{"name": "hook", "params": {"httpAuth": {"tokenValue": "Bearer t1"}}}`
	out, err := maskSecrets(in)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(out, "https://a/1") || strings.Contains(out, "Bearer t1") ||
		!strings.Contains(out, `"name":"Hook"`) || !strings.Contains(out, `"name":"hook"`) {
		t.Errorf("not masked in every value:\n%s", out)
	}
}

// YBA also returns a kubeconfig as KUBECONFIG_CONTENT in the provider and zone config maps.
func TestMaskSecretsUnderscoreNames(t *testing.T) {
	in := `[{"name": "k8s", "config": {"KUBECONFIG_CONTENT": "apiVersion: k1",
  "KUBECONFIG_PROVIDER": "gke"}, "regions": [{"zones": [{"config":
  {"KUBECONFIG_CONTENT": "apiVersion: k2"}}]}]}]`
	out, err := maskSecrets(in)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(out, "apiVersion: k1") || strings.Contains(out, "apiVersion: k2") ||
		!strings.Contains(out, `"KUBECONFIG_PROVIDER":"gke"`) {
		t.Errorf("KUBECONFIG_CONTENT is not masked:\n%s", out)
	}
}

func TestMaskSecretsFailsClosed(t *testing.T) {
	in := `{"name": "hook", "params": {"webhookUrl": "https://a/1"}} trailing text`
	out, err := maskSecrets(in)
	if err == nil || strings.Contains(out, "https://a/1") {
		t.Fatalf("want an error and no secret, got %q (%v)", out, err)
	}
	// fields is applied after masking, so it cannot clear this error.
	if !strings.Contains(err.Error(), "filter flags") || strings.Contains(err.Error(), "fields") {
		t.Errorf("the error must point only to filter flags: %v", err)
	}
}

func TestRunReadMasksSecrets(t *testing.T) {
	cs := session(t, `echo '[{"name":"s","params":{"webhookUrl":"https://hooks.slack.com/T"}}]'`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if isErr || strings.Contains(out, "hooks.slack.com") || !strings.Contains(out, masked) {
		t.Errorf("run_read: %q %t", out, isErr)
	}
}

// A number or boolean under a secret field is masked too.
func TestMaskSecretsEveryScalar(t *testing.T) {
	in := `{"token": 1234567, "headers": {"X-Key": 98765, "X-On": true, "X-None": null}}`
	out, err := maskSecrets(in)
	if err != nil {
		t.Fatal(err)
	}
	if strings.Contains(out, "1234567") || strings.Contains(out, "98765") ||
		strings.Contains(out, "true") || !strings.Contains(out, `"X-None":null`) {
		t.Errorf("not every scalar is masked:\n%s", out)
	}
}

// Masking makes a short secret longer, and the output cache counts on the read limit.
func TestMaskedOutputOverReadLimit(t *testing.T) {
	cs := session(t, `awk 'BEGIN { printf "["; for (i = 0; i < 87000; i++) `+
		`printf "{\"token\":1},"; print "{}]" }'`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if !isErr || !strings.Contains(out, "read limit") {
		t.Errorf("want the read limit error, got %t %.200q", isErr, out)
	}
}
