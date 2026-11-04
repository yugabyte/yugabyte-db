// Copyright (c) YugabyteDB, Inc.

// Package kubeexec runs commands in the universe's tserver pods through the Kubernetes
// pods/exec API.
package kubeexec

import (
	"bytes"
	"context"
	"errors"
	"fmt"

	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/kubernetes/scheme"
	"k8s.io/client-go/rest"
	"k8s.io/client-go/tools/remotecommand"
	utilexec "k8s.io/client-go/util/exec"
)

// Runner runs commands in a ready pod of Namespace that PodFilter accepts. It implements
// lock.CmdRunner.
type Runner struct {
	Client    kubernetes.Interface
	Config    *rest.Config
	Namespace string
	Container string
	PodFilter func(name string) bool
}

// Run tries the ready pods in turn until the command runs in one. A command that ran and
// exited non-zero is returned as is, without trying other pods.
func (r *Runner) Run(ctx context.Context, cmd []string, stdin []byte) ([]byte, []byte, error) {
	pods, err := r.Client.CoreV1().Pods(r.Namespace).List(ctx, metav1.ListOptions{})
	if err != nil {
		return nil, nil, fmt.Errorf("listing pods in %s: %w", r.Namespace, err)
	}
	var errs []error
	for i := range pods.Items {
		pod := &pods.Items[i]
		if !r.PodFilter(pod.Name) || !ready(pod) {
			continue
		}
		// Exec into the pod and run the command.
		stdout, stderr, err := r.exec(ctx, pod.Name, cmd, stdin)
		var exit utilexec.ExitError
		if err == nil || errors.As(err, &exit) {
			return stdout, stderr, err
		}
		errs = append(errs, fmt.Errorf("%s: %w", pod.Name, err))
	}
	if len(errs) == 0 {
		return nil, nil, fmt.Errorf("no ready %s pod in %s", r.Container, r.Namespace)
	}
	return nil, nil, errors.Join(errs...)
}

func (r *Runner) exec(
	ctx context.Context,
	pod string,
	cmd []string,
	stdin []byte,
) ([]byte, []byte, error) {
	req := r.Client.CoreV1().RESTClient().Post().
		Resource("pods").Namespace(r.Namespace).Name(pod).SubResource("exec").
		VersionedParams(&corev1.PodExecOptions{
			Container: r.Container,
			Command:   cmd,
			Stdin:     true,
			Stdout:    true,
			Stderr:    true,
		}, scheme.ParameterCodec)
	executor, err := remotecommand.NewSPDYExecutor(r.Config, "POST", req.URL())
	if err != nil {
		return nil, nil, err
	}
	var stdout, stderr bytes.Buffer
	err = executor.StreamWithContext(ctx, remotecommand.StreamOptions{
		Stdin:  bytes.NewReader(stdin),
		Stdout: &stdout,
		Stderr: &stderr,
	})
	return stdout.Bytes(), stderr.Bytes(), err
}

// ready reports whether pod is running, not being deleted, and Ready.
func ready(pod *corev1.Pod) bool {
	if pod.Status.Phase != corev1.PodRunning || pod.DeletionTimestamp != nil {
		return false
	}
	for _, c := range pod.Status.Conditions {
		if c.Type == corev1.PodReady {
			return c.Status == corev1.ConditionTrue
		}
	}
	return false
}
