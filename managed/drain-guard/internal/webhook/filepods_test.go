// Copyright (c) YugabyteDB, Inc.

//go:build testpods

package webhook

import (
	"context"
	"os"
	"path/filepath"
	"testing"

	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/guard"
)

func writePods(t *testing.T, path, content string) {
	t.Helper()
	if err := os.WriteFile(path, []byte(content), 0o600); err != nil {
		t.Fatal(err)
	}
}

const testPodsJSON = `{
  "namespace": "dg-local",
  "pods": [
    {"name": "yb-tserver-0", "uid": "u0", "host": "127.0.0.1", "ready": true},
    {"name": "yb-tserver-1", "uid": "u1", "host": "127.0.0.2", "ready": false},
    {"name": "yb-master-0", "uid": "m0", "host": "127.0.0.1", "ready": true, "terminating": true}
  ]
}`

func podReadyStatus(p *corev1.Pod) corev1.ConditionStatus {
	for _, c := range p.Status.Conditions {
		if c.Type == corev1.PodReady {
			return c.Status
		}
	}
	return ""
}

func TestFilePodsGetPod(t *testing.T) {
	path := filepath.Join(t.TempDir(), "pods.json")
	writePods(t, path, testPodsJSON)
	f := FilePods{Path: path}
	ctx := context.Background()

	p, err := f.GetPod(ctx, "dg-local", "yb-tserver-0")
	if err != nil {
		t.Fatal(err)
	}
	if p.Name != "yb-tserver-0" || p.Namespace != "dg-local" || p.UID != "u0" ||
		f.Host(p) != "127.0.0.1" || podReadyStatus(p) != corev1.ConditionTrue ||
		p.DeletionTimestamp != nil {
		t.Fatalf("pod = %+v, host %q", p, f.Host(p))
	}

	p, err = f.GetPod(ctx, "dg-local", "yb-tserver-1")
	if err != nil {
		t.Fatal(err)
	}
	if podReadyStatus(p) != corev1.ConditionFalse || f.Host(p) != "127.0.0.2" {
		t.Fatalf("not-ready pod = %+v", p)
	}

	p, err = f.GetPod(ctx, "dg-local", "yb-master-0")
	if err != nil {
		t.Fatal(err)
	}
	if p.DeletionTimestamp == nil {
		t.Fatal("terminating pod has no DeletionTimestamp")
	}

	for _, tc := range []struct{ ns, name string }{
		{"dg-local", "yb-tserver-9"},
		{"other", "yb-tserver-0"},
	} {
		if _, err := f.GetPod(ctx, tc.ns, tc.name); !apierrors.IsNotFound(err) {
			t.Errorf("GetPod(%s, %s) error = %v, want NotFound", tc.ns, tc.name, err)
		}
	}
}

func TestFilePodsListPods(t *testing.T) {
	path := filepath.Join(t.TempDir(), "pods.json")
	writePods(t, path, testPodsJSON)
	f := FilePods{Path: path}

	pods, err := f.ListPods(context.Background(), "dg-local")
	if err != nil {
		t.Fatal(err)
	}
	if len(pods) != 3 {
		t.Fatalf("pods = %d, want 3", len(pods))
	}
	pods, err = f.ListPods(context.Background(), "other")
	if err != nil || len(pods) != 0 {
		t.Fatalf("other namespace: pods = %d, err = %v", len(pods), err)
	}
}

// The file is read on every call, so a test can change pods by rewriting it.
func TestFilePodsRereadsFile(t *testing.T) {
	path := filepath.Join(t.TempDir(), "pods.json")
	writePods(t, path, testPodsJSON)
	f := FilePods{Path: path}
	ctx := context.Background()

	writePods(t, path, `{"namespace": "dg-local", "pods": [
	  {"name": "yb-tserver-0", "uid": "u0-new", "host": "127.0.0.1", "ready": false}]}`)
	p, err := f.GetPod(ctx, "dg-local", "yb-tserver-0")
	if err != nil {
		t.Fatal(err)
	}
	if p.UID != "u0-new" || podReadyStatus(p) != corev1.ConditionFalse {
		t.Fatalf("pod after rewrite = %+v", p)
	}
	if _, err := f.GetPod(ctx, "dg-local", "yb-tserver-1"); !apierrors.IsNotFound(err) {
		t.Fatalf("removed pod: error = %v, want NotFound", err)
	}
}

func TestFilePodsBadFile(t *testing.T) {
	dir := t.TempDir()
	ctx := context.Background()

	missing := FilePods{Path: filepath.Join(dir, "missing.json")}
	if _, err := missing.GetPod(ctx, "dg-local", "yb-tserver-0"); err == nil ||
		apierrors.IsNotFound(err) {
		t.Errorf("missing file: error = %v, want a read error", err)
	}
	if _, err := missing.ListPods(ctx, "dg-local"); err == nil {
		t.Error("missing file: ListPods returned no error")
	}

	path := filepath.Join(dir, "bad.json")
	writePods(t, path, "{not json")
	bad := FilePods{Path: path}
	if _, err := bad.GetPod(ctx, "dg-local", "yb-tserver-0"); err == nil ||
		apierrors.IsNotFound(err) {
		t.Errorf("invalid JSON: error = %v, want a parse error", err)
	}
}

// With FilePods and PodHost, the target's host comes from the file, not the template.
func TestFilePodsHostOverridesTemplate(t *testing.T) {
	path := filepath.Join(t.TempDir(), "pods.json")
	writePods(t, path, `{"namespace": "yb", "pods": [
	  {"name": "yb-tserver-0", "uid": "u0", "host": "127.0.0.5", "ready": true}]}`)
	f := FilePods{Path: path}

	eval := &fakeEval{decision: guard.Decision{Allowed: true}}
	h := newHandler(eval, nil)
	h.resolver = f
	h.opts.PodHost = f.Host

	if resp := sendRequest(t, h, evictionRequest("yb-tserver-0")); !resp.Allowed {
		t.Fatalf("denied: %+v", resp.Result)
	}
	want := guard.Target{
		Namespace: "yb",
		Name:      "yb-tserver-0",
		UID:       "u0",
		Type:      guard.TServer,
		Host:      "127.0.0.5",
	}
	if len(eval.targets) != 1 || eval.targets[0] != want {
		t.Fatalf("targets = %+v, want %+v", eval.targets, want)
	}
}

// A file that cannot be read denies, like any other error reading the pod.
func TestFilePodsReadErrorDenies(t *testing.T) {
	f := FilePods{Path: filepath.Join(t.TempDir(), "missing.json")}
	eval := &fakeEval{decision: guard.Decision{Allowed: true}}
	h := newHandler(eval, nil)
	h.resolver = f
	h.opts.PodHost = f.Host

	if resp := sendRequest(t, h, evictionRequest("yb-tserver-0")); resp.Allowed {
		t.Fatal("allowed with an unreadable pods file")
	}
	if len(eval.targets) != 0 {
		t.Fatalf("evaluated: %+v", eval.targets)
	}
}
