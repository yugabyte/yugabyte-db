// Copyright (c) YugabyteDB, Inc.

package webhook

import (
	"context"
	"regexp"
	"time"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/guard"
	corev1 "k8s.io/api/core/v1"
)

// Server is the admission webhook endpoint.
// It uses evaluator to get the decision.
type Server struct {
	opts     ServerOpts
	eval     Evaluator
	resolver PodResolver
}

// ServerOpts select which pods are gated and how their server host is derived.
type ServerOpts struct {
	// GuardedPodNameRegex matches the names of the pods to gate. Kubernetes 1.28+ already
	// filters on it with matchConditions; older versions send every eviction here.
	GuardedPodNameRegex *regexp.Regexp
	PodAddressTemplate  string
	ClusterDomain       string
	// PodHost, when set, gives a pod's server host instead of PodAddressTemplate. Only the
	// test pod source (FilePods) sets it.
	PodHost func(pod *corev1.Pod) string
	// RequestDeadline bounds one request below the API server's webhook timeout, so the
	// webhook answers with an explicit denial instead of timing out.
	RequestDeadline time.Duration
}

// Evaluator decides whether a pod may be taken down.
type Evaluator interface {
	Evaluate(ctx context.Context, t guard.Target) guard.Decision
}

// PodResolver reads pods.
type PodResolver interface {
	GetPod(ctx context.Context, namespace, name string) (*corev1.Pod, error)
}
