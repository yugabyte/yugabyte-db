// Copyright (c) YugabyteDB, Inc.

//go:build !testpods

package config

import (
	"strings"
	"testing"
)

// A release build must not read pods from a file, so it has no --test-pods-file.
func TestReleaseBuildHasNoTestPodsFile(t *testing.T) {
	_, err := load(append(validArgs(), "--test-pods-file=/tmp/pods.json"), noEnv)
	if err == nil || !strings.Contains(err.Error(), "test-pods-file") {
		t.Errorf("--test-pods-file in a release build: error = %v", err)
	}
}
