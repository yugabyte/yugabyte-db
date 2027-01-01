// Copyright (c) YugabyteDB, Inc.

//go:build testpods

package webhook

import (
	"context"
	"encoding/json"
	"fmt"
	"os"

	corev1 "k8s.io/api/core/v1"
	apierrors "k8s.io/apimachinery/pkg/api/errors"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"
)

// testHostAnnotation carries a file pod's server host from GetPod to FilePods.Host.
const testHostAnnotation = "drain-guard.yugabyte.com/test-host"

// FilePods reads pods from a JSON file instead of the Kubernetes API, for tests that run
// drain-guard against a universe outside Kubernetes, such as YBA's local provider tests.
// The file is read on every call, so a test can mark a pod not Ready or terminating, or
// give it a new UID to stand for a replacement pod, by rewriting the file. It implements
// PodResolver and guard.PodLister.
type FilePods struct {
	Path string
}

type podsFile struct {
	Namespace string    `json:"namespace"`
	Pods      []filePod `json:"pods"`
}

type filePod struct {
	Name string `json:"name"`
	UID  string `json:"uid"`
	// Host is the host the masters list the pod's server by.
	Host        string `json:"host"`
	Ready       bool   `json:"ready"`
	Terminating bool   `json:"terminating"`
}

// GetPod implements PodResolver. A pod not in the file is NotFound, as from the API.
func (f FilePods) GetPod(_ context.Context, namespace, name string) (*corev1.Pod, error) {
	pf, err := f.read()
	if err != nil {
		return nil, err
	}
	if namespace == pf.Namespace {
		for _, p := range pf.Pods {
			if p.Name == name {
				pod := p.pod(pf.Namespace)
				return &pod, nil
			}
		}
	}
	return nil, apierrors.NewNotFound(corev1.Resource("pods"), name)
}

// ListPods implements guard.PodLister.
func (f FilePods) ListPods(_ context.Context, namespace string) ([]corev1.Pod, error) {
	pf, err := f.read()
	if err != nil {
		return nil, err
	}
	if namespace != pf.Namespace {
		return nil, nil
	}
	pods := make([]corev1.Pod, 0, len(pf.Pods))
	for _, p := range pf.Pods {
		pods = append(pods, p.pod(pf.Namespace))
	}
	return pods, nil
}

// Host returns the server host the file gives for pod, for ServerOpts.PodHost.
func (FilePods) Host(pod *corev1.Pod) string {
	return pod.Annotations[testHostAnnotation]
}

func (f FilePods) read() (*podsFile, error) {
	b, err := os.ReadFile(f.Path)
	if err != nil {
		return nil, fmt.Errorf("reading pods file: %w", err)
	}
	var pf podsFile
	if err := json.Unmarshal(b, &pf); err != nil {
		return nil, fmt.Errorf("parsing pods file %s: %w", f.Path, err)
	}
	return &pf, nil
}

func (p filePod) pod(namespace string) corev1.Pod {
	ready := corev1.ConditionFalse
	if p.Ready {
		ready = corev1.ConditionTrue
	}
	pod := corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{
			Name:        p.Name,
			Namespace:   namespace,
			UID:         types.UID(p.UID),
			Annotations: map[string]string{testHostAnnotation: p.Host},
		},
		Status: corev1.PodStatus{
			Conditions: []corev1.PodCondition{{Type: corev1.PodReady, Status: ready}},
		},
	}
	if p.Terminating {
		now := metav1.Now()
		pod.DeletionTimestamp = &now
	}
	return pod
}
