// Copyright (c) YugabyteDB, Inc.

// Package webhook serves the validating admission webhook for pod evictions. Pod deletes
// are not gated, so StatefulSet rolling updates and YBA's own pod restarts pass through.
package webhook

import (
	"context"
	"encoding/json"
	"fmt"
	"io"
	"net/http"
	"regexp"
	"strings"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/log"

	admissionv1 "k8s.io/api/admission/v1"
	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/guard"
)

const maxBodyBytes = 1 << 20

// serverTypeRE reads the server type from a YugabyteDB pod name, e.g. yb-tserver-0 or
// <release>-yb-master-1.
var serverTypeRE = regexp.MustCompile(`yb-(master|tserver)(-[0-9]+)?-[0-9]+$`)

// KubePods reads pods through the Kubernetes API.
// It implements PodResolver.
type KubePods struct {
	Client kubernetes.Interface
}

// GetPod implements PodResolver.
func (k KubePods) GetPod(ctx context.Context, namespace, name string) (*corev1.Pod, error) {
	return k.Client.CoreV1().Pods(namespace).Get(ctx, name, metav1.GetOptions{})
}

// ListPods implements guard.PodLister.
func (k KubePods) ListPods(ctx context.Context, namespace string) ([]corev1.Pod, error) {
	list, err := k.Client.CoreV1().Pods(namespace).List(ctx, metav1.ListOptions{})
	if err != nil {
		return nil, err
	}
	return list.Items, nil
}

// NewHandler returns a Handler.
func NewHandler(opts ServerOpts, eval Evaluator, pods PodResolver) *Server {
	return &Server{opts: opts, eval: eval, resolver: pods}
}

// ServeHTTP implements http.Handler.
// Entry point for the webhook validation.
func (h *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	if r.Method != http.MethodPost {
		http.Error(w, "Method not allowed", http.StatusMethodNotAllowed)
		return
	}
	body, err := io.ReadAll(io.LimitReader(r.Body, maxBodyBytes))
	if err != nil {
		http.Error(w, "Reading request body: "+err.Error(), http.StatusBadRequest)
		return
	}
	var review admissionv1.AdmissionReview
	if err := json.Unmarshal(body, &review); err != nil || review.Request == nil {
		http.Error(w, "Expected an AdmissionReview with a request", http.StatusBadRequest)
		return
	}
	ctx, cancel := context.WithTimeout(r.Context(), h.opts.RequestDeadline)
	defer cancel()
	resp := h.reviewRequest(ctx, review.Request)
	resp.UID = review.Request.UID

	out := admissionv1.AdmissionReview{TypeMeta: review.TypeMeta, Response: resp}
	if out.APIVersion == "" {
		out.APIVersion = "admission.k8s.io/v1"
		out.Kind = "AdmissionReview"
	}
	w.Header().Set("Content-Type", "application/json")
	if err := json.NewEncoder(w).Encode(out); err != nil {
		log.Logger().Error("Writing admission response", "error", err)
	}
}

// This reviews the incoming request.
func (h *Server) reviewRequest(
	ctx context.Context,
	req *admissionv1.AdmissionRequest,
) *admissionv1.AdmissionResponse {
	if req.Resource.Group != "" || req.Resource.Resource != "pods" {
		log.Logger().
			Info("Received request for an unhandled resource", "type", req.Resource.Resource)
		return allow("")
	}
	// Every eviction request is a CREATE.
	if req.SubResource != "eviction" || req.Operation != admissionv1.Create {
		return allow("")
	}
	// Check the guarded pod name regex.
	if !h.opts.GuardedPodNameRegex.MatchString(req.Name) {
		log.Logger().Info("Received request for an unhandled pod", "name", req.Name)
		return allow("")
	}

	pod, err := h.resolver.GetPod(ctx, req.Namespace, req.Name)
	if apierrors.IsNotFound(err) {
		log.Logger().Info("Non existing pod", "namespace", req.Namespace, "name", req.Name)
		return allow("")
	}
	if err != nil {
		log.Logger().Error("Reading pod", "pod", req.Namespace+"/"+req.Name, "error", err)
		return denied(
			fmt.Sprintf("Drain-guard could not read pod %s/%s: %v", req.Namespace, req.Name, err),
		)
	}
	// Already terminating: taking it down again changes nothing.
	if pod.DeletionTimestamp != nil {
		log.Logger().Info("Pod deletion in progress", "namespace", req.Namespace, "name", req.Name)
		return allow("")
	}

	if req.DryRun != nil && *req.DryRun {
		// The lock has side effects; dry runs are not gated.
		return allow("Drain-guard does not check dry-run requests")
	}
	// Create the target instance from the pod.
	target, ok := h.target(pod)
	if !ok {
		// The pod matched --guarded-pod-name-regex, so it is one of the universe's servers,
		// but its name has no yb-master or yb-tserver part to tell which. Allowing it would
		// skip every check, so deny: the regex accepts names it should not.
		log.Logger().Error("Guarded pod has no server type in its name",
			"pod", req.Namespace+"/"+req.Name, "regex", h.opts.GuardedPodNameRegex.String())
		return denied(fmt.Sprintf(
			"Drain-guard could not tell whether pod %s/%s runs a master or a tserver; "+
				"--guarded-pod-name-regex matches names without yb-master or yb-tserver",
			req.Namespace, req.Name))
	}
	decision := h.eval.Evaluate(ctx, target)
	log.Logger().Info("Admission decision", "pod", target.FullName(), "type", target.Type,
		"operation", req.Operation, "user", req.UserInfo.Username,
		"allowed", decision.Allowed, "message", decision.Message)
	if decision.Allowed {
		return allow("")
	}
	return denied(decision.Message)
}

func (h *Server) target(pod *corev1.Pod) (guard.Target, bool) {
	t := guard.Target{Namespace: pod.Namespace, Name: pod.Name, UID: string(pod.UID)}
	m := serverTypeRE.FindStringSubmatch(pod.Name)
	if m == nil {
		return guard.Target{}, false
	}
	t.Type = guard.ServerType(m[1])
	if h.opts.PodHost != nil {
		t.Host = h.opts.PodHost(pod)
	} else {
		t.Host = podAddress(h.opts.PodAddressTemplate, pod, h.opts.ClusterDomain)
	}
	return t, true
}

// podAddress fills a pod address template the way YBA's KubernetesUtil.formatPodAddress
// does. The pod's subdomain is its headless service, YBA's {service_name}.
func podAddress(template string, pod *corev1.Pod, clusterDomain string) string {
	return strings.NewReplacer(
		"{pod_name}", pod.Name,
		"{service_name}", pod.Spec.Subdomain,
		"{namespace}", pod.Namespace,
		"{cluster_domain}", clusterDomain,
	).Replace(template)
}

func allow(warning string) *admissionv1.AdmissionResponse {
	resp := &admissionv1.AdmissionResponse{Allowed: true}
	if warning != "" {
		resp.Warnings = []string{warning}
	}
	return resp
}

// denied answers 429 Too Many Requests: kubectl drain and node autoscalers retry an
// eviction rejected with 429, as they do for a PodDisruptionBudget, but give up on a 403.
func denied(message string) *admissionv1.AdmissionResponse {
	return &admissionv1.AdmissionResponse{
		Allowed: false,
		Result: &metav1.Status{
			Status:  metav1.StatusFailure,
			Code:    http.StatusTooManyRequests,
			Reason:  metav1.StatusReasonTooManyRequests,
			Message: message,
		},
	}
}
