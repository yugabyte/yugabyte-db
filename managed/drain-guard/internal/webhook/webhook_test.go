// Copyright (c) YugabyteDB, Inc.

package webhook

import (
	"bytes"
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"regexp"
	"strings"
	"testing"
	"time"

	admissionv1 "k8s.io/api/admission/v1"
	authenticationv1 "k8s.io/api/authentication/v1"
	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/runtime/schema"
	"k8s.io/apimachinery/pkg/types"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/guard"
)

type fakeEval struct {
	decision guard.Decision
	targets  []guard.Target
}

func (f *fakeEval) Evaluate(_ context.Context, t guard.Target) guard.Decision {
	f.targets = append(f.targets, t)
	return f.decision
}

type fakePods map[string]*corev1.Pod

func (f fakePods) GetPod(_ context.Context, namespace, name string) (*corev1.Pod, error) {
	if p, ok := f[namespace+"/"+name]; ok {
		return p, nil
	}
	return nil, apierrors.NewNotFound(schema.GroupResource{Resource: "pods"}, name)
}

func ybPod(name, app string) *corev1.Pod {
	return &corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name: name, Namespace: "yb", UID: types.UID("uid-" + name),
			Labels: map[string]string{"app": app, "universe": "u1"},
		},
		Spec: corev1.PodSpec{Subdomain: app + "s"},
		Status: corev1.PodStatus{Conditions: []corev1.PodCondition{
			{Type: corev1.PodReady, Status: corev1.ConditionTrue},
		}},
	}
}

func newHandler(eval *fakeEval, pods fakePods) *Server {
	return NewHandler(ServerOpts{
		GuardedPodNameRegex: regexp.MustCompile(`^yb-(master|tserver)(-[0-9]+)?-[0-9]+$`),
		PodAddressTemplate:  "{pod_name}.{service_name}.{namespace}.svc.{cluster_domain}",
		ClusterDomain:       "cluster.local",
		RequestDeadline:     5 * time.Second,
	}, eval, pods)
}

func evictionRequest(resourceName string) *admissionv1.AdmissionRequest {
	return &admissionv1.AdmissionRequest{
		UID:         "req-1",
		Resource:    metav1.GroupVersionResource{Version: "v1", Resource: "pods"},
		SubResource: "eviction",
		Operation:   admissionv1.Create,
		Namespace:   "yb",
		Name:        resourceName,
		UserInfo: authenticationv1.UserInfo{
			Username: "system:serviceaccount:karpenter:karpenter",
		},
	}
}

func sendRequest(
	t *testing.T,
	h *Server,
	req *admissionv1.AdmissionRequest,
) *admissionv1.AdmissionResponse {
	t.Helper()
	body, err := json.Marshal(admissionv1.AdmissionReview{
		TypeMeta: metav1.TypeMeta{APIVersion: "admission.k8s.io/v1", Kind: "AdmissionReview"},
		Request:  req,
	})
	if err != nil {
		t.Fatal(err)
	}
	rec := httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodPost, "/validate", bytes.NewReader(body)))
	if rec.Code != http.StatusOK {
		t.Fatalf("status %d: %s", rec.Code, rec.Body.String())
	}
	var review admissionv1.AdmissionReview
	if err := json.Unmarshal(rec.Body.Bytes(), &review); err != nil {
		t.Fatal(err)
	}
	if review.Response == nil || review.Response.UID != req.UID {
		t.Fatalf("bad response: %+v", review.Response)
	}
	return review.Response
}

func TestTServerEvictionIsEvaluated(t *testing.T) {
	eval := &fakeEval{decision: guard.Decision{Message: guard.MsgInProgress}}
	h := newHandler(eval, fakePods{"yb/yb-tserver-0": ybPod("yb-tserver-0", "yb-tserver")})

	resp := sendRequest(t, h, evictionRequest("yb-tserver-0"))
	if resp.Allowed || resp.Result.Code != http.StatusTooManyRequests ||
		resp.Result.Message != guard.MsgInProgress {
		t.Fatalf("response = %+v", resp.Result)
	}
	if len(eval.targets) != 1 {
		t.Fatalf("targets = %+v", eval.targets)
	}
	got := eval.targets[0]
	want := guard.Target{
		Namespace: "yb",
		Name:      "yb-tserver-0",
		UID:       "uid-yb-tserver-0",
		Type:      guard.TServer,
		Host:      "yb-tserver-0.yb-tservers.yb.svc.cluster.local",
	}
	if got != want {
		t.Fatalf("target = %+v, want %+v", got, want)
	}
}

func TestMasterEvictionIsEvaluated(t *testing.T) {
	eval := &fakeEval{decision: guard.Decision{Allowed: true}}
	h := newHandler(eval, fakePods{"yb/yb-master-1": ybPod("yb-master-1", "yb-master")})

	if resp := sendRequest(t, h, evictionRequest("yb-master-1")); !resp.Allowed {
		t.Fatalf("denied: %+v", resp.Result)
	}
	if len(eval.targets) != 1 || eval.targets[0].Type != guard.Master ||
		eval.targets[0].Host != "yb-master-1.yb-masters.yb.svc.cluster.local" {
		t.Fatalf("targets = %+v", eval.targets)
	}
}

func TestNotGated(t *testing.T) {
	other := ybPod("web-0", "web")
	otherUniverse := ybPod("u2-yb-tserver-0", "yb-tserver")
	terminating := ybPod("yb-tserver-2", "yb-tserver")
	terminating.DeletionTimestamp = &metav1.Time{Time: time.Now()}
	pods := fakePods{
		"yb/web-0":           other,
		"yb/u2-yb-tserver-0": otherUniverse,
		"yb/yb-tserver-0":    ybPod("yb-tserver-0", "yb-tserver"),
		"yb/yb-tserver-2":    terminating,
	}

	dryRun := true
	cases := map[string]*admissionv1.AdmissionRequest{
		"other pod":            evictionRequest("web-0"),
		"other universe's pod": evictionRequest("u2-yb-tserver-0"),
		"missing pod":          evictionRequest("gone"),
		"terminating":          evictionRequest("yb-tserver-2"),
	}
	del := evictionRequest("yb-tserver-0")
	del.SubResource, del.Operation = "", admissionv1.Delete
	cases["pod delete"] = del
	dry := evictionRequest("yb-tserver-0")
	dry.DryRun = &dryRun
	cases["dry run"] = dry
	update := evictionRequest("yb-tserver-0")
	update.SubResource, update.Operation = "", admissionv1.Update
	cases["pod update"] = update

	for name, req := range cases {
		t.Run(name, func(t *testing.T) {
			eval := &fakeEval{decision: guard.Decision{Message: "should not be called"}}
			if resp := sendRequest(t, newHandler(eval, pods), req); !resp.Allowed {
				t.Fatalf("denied: %+v", resp.Result)
			}
			if len(eval.targets) != 0 {
				t.Fatalf("evaluated: %+v", eval.targets)
			}
		})
	}
}

// A pod the guarded regex accepts but whose name has no server type is denied, not let
// through unchecked.
func TestGuardedPodWithoutServerTypeIsDenied(t *testing.T) {
	eval := &fakeEval{decision: guard.Decision{Allowed: true}}
	h := NewHandler(ServerOpts{
		GuardedPodNameRegex: regexp.MustCompile(`^yb-.*$`),
		PodAddressTemplate:  "{pod_name}.{service_name}.{namespace}.svc.{cluster_domain}",
		ClusterDomain:       "cluster.local",
		RequestDeadline:     5 * time.Second,
	}, eval, fakePods{"yb/yb-tserver-x": ybPod("yb-tserver-x", "yb-tserver")})

	resp := sendRequest(t, h, evictionRequest("yb-tserver-x"))
	if resp.Allowed || resp.Result.Code != http.StatusTooManyRequests ||
		!strings.Contains(resp.Result.Message, "master or a tserver") {
		t.Fatalf("response = %+v", resp.Result)
	}
	if len(eval.targets) != 0 {
		t.Fatalf("evaluated: %+v", eval.targets)
	}
}

func TestRejectsBadRequests(t *testing.T) {
	h := newHandler(&fakeEval{}, fakePods{})
	rec := httptest.NewRecorder()
	h.ServeHTTP(
		rec,
		httptest.NewRequest(http.MethodPost, "/validate", bytes.NewReader([]byte(`{}`))),
	)
	if rec.Code != http.StatusBadRequest {
		t.Fatalf("status = %d", rec.Code)
	}
	rec = httptest.NewRecorder()
	h.ServeHTTP(rec, httptest.NewRequest(http.MethodGet, "/validate", nil))
	if rec.Code != http.StatusMethodNotAllowed {
		t.Fatalf("status = %d", rec.Code)
	}
}

func TestPodAddressMCSTemplate(t *testing.T) {
	got := podAddress("{pod_name}.yb-asia-south1.{service_name}.{namespace}.svc.{cluster_domain}",
		ybPod("yb-tserver-0", "yb-tserver"), "clusterset.local")
	if want := "yb-tserver-0.yb-asia-south1.yb-tservers.yb.svc.clusterset.local"; got != want {
		t.Fatalf("podAddress = %s, want %s", got, want)
	}
}
