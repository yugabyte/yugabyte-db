// Copyright (c) YugabyteDB, Inc.

//go:build !testpods

package server

import (
	corev1 "k8s.io/api/core/v1"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/config"
)

// testPods returns nil: a release build always reads pods from the Kubernetes API.
func testPods(*config.Config) (podSource, func(*corev1.Pod) string) {
	return nil, nil
}
