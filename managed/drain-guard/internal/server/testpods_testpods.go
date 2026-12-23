// Copyright (c) YugabyteDB, Inc.

//go:build testpods

package server

import (
	corev1 "k8s.io/api/core/v1"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/config"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/log"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/webhook"
)

// testPods returns the pod source of --test-pods-file, or nil to use the Kubernetes API.
func testPods(cfg *config.Config) (podSource, func(*corev1.Pod) string) {
	if cfg.TestPodsFile == "" {
		return nil, nil
	}
	log.Logger().Warn("Reading pods from a test file, not the Kubernetes API",
		"file", cfg.TestPodsFile)
	filePods := webhook.FilePods{Path: cfg.TestPodsFile}
	return filePods, filePods.Host
}
