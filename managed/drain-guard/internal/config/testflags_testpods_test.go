// Copyright (c) YugabyteDB, Inc.

//go:build testpods

package config

import (
	"strings"
	"testing"
)

func TestLoadTestPodsFile(t *testing.T) {
	cfg, err := load(append(validArgs(), "--test-pods-file=/tmp/pods.json"), noEnv)
	if err != nil {
		t.Fatal(err)
	}
	if cfg.TestPodsFile != "/tmp/pods.json" {
		t.Errorf("TestPodsFile = %q", cfg.TestPodsFile)
	}
	cfg, err = load(validArgs(), func(name string) string {
		if name == "DG_TEST_PODS_FILE" {
			return "/tmp/env-pods.json"
		}
		return ""
	})
	if err != nil {
		t.Fatal(err)
	}
	if cfg.TestPodsFile != "/tmp/env-pods.json" {
		t.Errorf("TestPodsFile from env = %q", cfg.TestPodsFile)
	}
}

// DBAuthLocal execs into pods through the Kubernetes API, which TestPodsFile replaces.
func TestTestPodsFileRejectsLocalDBAuth(t *testing.T) {
	_, err := load([]string{
		"--universe-id=u1", "--cluster=aws-london", testRegex,
		"--master-rpc-addresses=m0:7100", "--master-http-addresses=m0:7000",
		"--db-auth=local", "--db-local-socket=/tmp/.yb.*:5433/.s.PGSQL.5433",
		"--db-exec-namespace=yb", "--test-pods-file=/tmp/pods.json",
	}, noEnv)
	if err == nil || !strings.Contains(err.Error(), "--test-pods-file cannot be used with --db-auth=local") {
		t.Fatalf("--test-pods-file with --db-auth=local: err = %v", err)
	}
}
