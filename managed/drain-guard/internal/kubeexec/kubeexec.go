// Copyright (c) YugabyteDB, Inc.

// Package kubeexec runs commands in the universe's tserver pods through the Kubernetes
// pods/exec API.
package kubeexec

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"sync/atomic"

	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/client-go/kubernetes"
	"k8s.io/client-go/kubernetes/scheme"
	"k8s.io/client-go/rest"
	"k8s.io/client-go/tools/remotecommand"
)

// Runner runs commands in a ready pod of Namespace that PodFilter accepts. It implements
// db.CmdRunner.
type Runner struct {
	Client    kubernetes.Interface
	Config    *rest.Config
	Namespace string
	Container string
	PodFilter func(name string) bool

	// next rotates the first pod tried, so a caller's retry of a failed command goes to
	// another pod.
	next atomic.Uint32
	// listPods lists the pods of Namespace; nil means through Client.
	listPods func(ctx context.Context) ([]corev1.Pod, error)
	// execPod runs the command in one pod; nil means exec. started is false only when
	// nothing was sent to the pod.
	execPod func(ctx context.Context, pod string, cmd []string, stdin []byte) (
		stdout, stderr []byte, started bool, err error)
}

// Run runs the command once, in one ready pod. The ready pods are tried in turn, starting
// from a different one on each call, but only while setting up the exec fails before
// anything is sent. Once the exec stream has started, its error is returned without trying
// another pod: the stream can fail after the command has run, and the lock statements are
// not safe to run twice. A caller that gets the error denies the eviction, and the retry
// that follows starts from the next pod.
func (r *Runner) Run(ctx context.Context, cmd []string, stdin []byte) ([]byte, []byte, error) {
	pods, err := r.readyPods(ctx)
	if err != nil {
		return nil, nil, err
	}
	if len(pods) == 0 {
		return nil, nil, fmt.Errorf("no ready %s pod in %s", r.Container, r.Namespace)
	}
	execPod := r.execPod
	if execPod == nil {
		execPod = r.exec
	}
	first := int(r.next.Add(1)-1) % len(pods)
	var errs []error
	for i := range pods {
		pod := pods[(first+i)%len(pods)]
		stdout, stderr, started, err := execPod(ctx, pod, cmd, stdin)
		if err == nil || started {
			return stdout, stderr, err
		}
		errs = append(errs, fmt.Errorf("%s: %w", pod, err))
	}
	return nil, nil, errors.Join(errs...)
}

// readyPods returns the names of the ready pods that PodFilter accepts, in list order.
func (r *Runner) readyPods(ctx context.Context) ([]string, error) {
	listPods := r.listPods
	if listPods == nil {
		listPods = func(ctx context.Context) ([]corev1.Pod, error) {
			list, err := r.Client.CoreV1().Pods(r.Namespace).List(ctx, metav1.ListOptions{})
			if err != nil {
				return nil, err
			}
			return list.Items, nil
		}
	}
	pods, err := listPods(ctx)
	if err != nil {
		return nil, fmt.Errorf("listing pods in %s: %w", r.Namespace, err)
	}
	var names []string
	for i := range pods {
		pod := &pods[i]
		if r.PodFilter(pod.Name) && ready(pod) {
			names = append(names, pod.Name)
		}
	}
	return names, nil
}

func (r *Runner) exec(
	ctx context.Context,
	pod string,
	cmd []string,
	stdin []byte,
) ([]byte, []byte, bool, error) {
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
		return nil, nil, false, err
	}
	var stdout, stderr bytes.Buffer
	err = executor.StreamWithContext(ctx, remotecommand.StreamOptions{
		Stdin:  bytes.NewReader(stdin),
		Stdout: &stdout,
		Stderr: &stderr,
	})
	return stdout.Bytes(), stderr.Bytes(), true, err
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
