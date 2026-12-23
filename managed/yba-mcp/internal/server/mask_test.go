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
	out := maskSecrets(in)
	for _, secret := range []string{"https://h/x", "Bearer t1", "hooks.slack.com", "Bearer t2",
		"o1", "https://a/1", "https://b/2", `"t3"`, `"t4"`,
		"apiVersion: k1", "apiVersion: k2"} {
		if strings.Contains(out, secret) {
			t.Errorf("%q is not masked:\n%s", secret, out)
		}
	}
	for _, keep := range []string{`"tokenHeader": "Authorization"`, `"https://otel:4317"`,
		"12345678901234567", `"Authorization": "********"`,
		`"kubernetesStorageClass": "standard"`} {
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
		if out := maskSecrets(in); out != in {
			t.Errorf("changed %q to %q", in, out)
		}
	}
}

func TestRunReadMasksSecrets(t *testing.T) {
	cs := session(t, `echo '[{"name":"s","params":{"webhookUrl":"https://hooks.slack.com/T"}}]'`)
	out, isErr := call(t, cs, "yba_run_read", map[string]any{"command": []any{"universe", "list"}})
	if isErr || strings.Contains(out, "hooks.slack.com") || !strings.Contains(out, masked) {
		t.Errorf("run_read: %q %t", out, isErr)
	}
}
