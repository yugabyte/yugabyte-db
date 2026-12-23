// Copyright (c) YugabyteDB, Inc.

//go:build testpods

package config

import "github.com/spf13/pflag"

// bindTestFlags registers the flags that only a test build (make test-build) has.
func (f *Flags) bindTestFlags(fs *pflag.FlagSet, getenv func(string) string) {
	fs.StringVar(
		&f.cfg.TestPodsFile,
		"test-pods-file",
		env(getenv, "TEST_PODS_FILE", ""),
		"For tests only: read pods from this JSON file instead of the Kubernetes API",
	)
	_ = fs.MarkHidden("test-pods-file")
}
