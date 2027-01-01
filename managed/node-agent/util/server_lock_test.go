// Copyright (c) YugabyteDB, Inc.

package util

import (
	"os"
	"path/filepath"
	"testing"
)

func TestLockFileAllowsOneHolder(t *testing.T) {
	path := filepath.Join(t.TempDir(), serverLockFileName)
	first, err := lockFile(path)
	if err != nil {
		t.Fatalf("first lock failed: %v", err)
	}
	// flock locks belong to the open file description, so a second open in the same process
	// conflicts just like a second process would.
	if second, err := lockFile(path); err == nil {
		second.Close()
		t.Fatalf("second lock succeeded while the first is held")
	}
	first.Close()
	second, err := lockFile(path)
	if err != nil {
		t.Fatalf("lock after release failed: %v", err)
	}
	second.Close()
}

// A lock file this user cannot write, e.g. one that a root process created, must still lock.
func TestLockFileOnReadOnlyFile(t *testing.T) {
	path := filepath.Join(t.TempDir(), serverLockFileName)
	if err := os.WriteFile(path, nil, 0444); err != nil {
		t.Fatal(err)
	}
	lock, err := lockFile(path)
	if err != nil {
		t.Fatalf("lock on a read-only file failed: %v", err)
	}
	lock.Close()
}
