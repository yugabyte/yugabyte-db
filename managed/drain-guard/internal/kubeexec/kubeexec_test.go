// Copyright (c) YugabyteDB, Inc.

package kubeexec

import (
	"context"
	"errors"
	"strings"
	"testing"
	"time"

	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
)

func pod(name string, isReady bool) corev1.Pod {
	status := corev1.ConditionFalse
	if isReady {
		status = corev1.ConditionTrue
	}
	return corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "yb"},
		Status: corev1.PodStatus{
			Phase:      corev1.PodRunning,
			Conditions: []corev1.PodCondition{{Type: corev1.PodReady, Status: status}},
		},
	}
}

// newRunner returns a Runner over ready tservers yb-tserver-0 and -2; yb-tserver-1 is not
// ready, and yb-master-0 is filtered out.
func newRunner() *Runner {
	terminating := pod("yb-tserver-3", true)
	terminating.DeletionTimestamp = &metav1.Time{Time: time.Now()}
	return &Runner{
		Namespace: "yb",
		Container: "yb-tserver",
		PodFilter: func(name string) bool { return strings.Contains(name, "yb-tserver") },
		listPods: listOf(
			pod("yb-tserver-0", true), pod("yb-tserver-1", false), pod("yb-tserver-2", true),
			terminating, pod("yb-master-0", true),
		),
	}
}

func listOf(pods ...corev1.Pod) func(context.Context) ([]corev1.Pod, error) {
	return func(context.Context) ([]corev1.Pod, error) { return pods, nil }
}

// A stream that has started is never retried in another pod, since the statement may
// already have run there; the next call starts from the next ready pod.
func TestRunDoesNotRetryStartedCommand(t *testing.T) {
	r := newRunner()
	var tried []string
	r.execPod = func(_ context.Context, pod string, _ []string, _ []byte) ([]byte, []byte, bool, error) {
		tried = append(tried, pod)
		return nil, nil, true, errors.New("stream reset")
	}
	for i := 0; i < 3; i++ {
		if _, _, err := r.Run(context.Background(), []string{"true"}, nil); err == nil ||
			!strings.Contains(err.Error(), "stream reset") {
			t.Fatalf("run %d: err = %v", i, err)
		}
	}
	if got := strings.Join(tried, ","); got != "yb-tserver-0,yb-tserver-2,yb-tserver-0" {
		t.Fatalf("tried %s, want one pod per call, rotating over the ready tservers", got)
	}
}

// An exec that could not be set up sent nothing, so the next ready pod is tried.
func TestRunTriesNextPodWhenNotStarted(t *testing.T) {
	r := newRunner()
	var tried []string
	r.execPod = func(_ context.Context, pod string, _ []string, _ []byte) ([]byte, []byte, bool, error) {
		tried = append(tried, pod)
		if pod == "yb-tserver-0" {
			return nil, nil, false, errors.New("bad exec URL")
		}
		return []byte("ok"), nil, true, nil
	}
	out, _, err := r.Run(context.Background(), []string{"true"}, nil)
	if err != nil || string(out) != "ok" {
		t.Fatalf("out=%q err=%v", out, err)
	}
	if got := strings.Join(tried, ","); got != "yb-tserver-0,yb-tserver-2" {
		t.Fatalf("tried %s", got)
	}

	r.execPod = func(_ context.Context, pod string, _ []string, _ []byte) ([]byte, []byte, bool, error) {
		return nil, nil, false, errors.New("bad exec URL")
	}
	if _, _, err := r.Run(context.Background(), []string{"true"}, nil); err == nil ||
		!strings.Contains(
			err.Error(),
			"yb-tserver-0",
		) || !strings.Contains(err.Error(), "yb-tserver-2") {
		t.Fatalf("all failed: err = %v", err)
	}
}

func TestRunNoReadyPod(t *testing.T) {
	r := &Runner{
		listPods:  listOf(pod("yb-tserver-1", false)),
		Namespace: "yb",
		Container: "yb-tserver",
		PodFilter: func(string) bool { return true },
	}
	if _, _, err := r.Run(context.Background(), []string{"true"}, nil); err == nil ||
		!strings.Contains(err.Error(), "no ready yb-tserver pod in yb") {
		t.Fatalf("err = %v", err)
	}
}
