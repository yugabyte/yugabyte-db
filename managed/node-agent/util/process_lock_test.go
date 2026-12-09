// Copyright (c) YugabyteDB, Inc.

package util

import (
	"errors"
	"os"
	"path/filepath"
	"testing"
)

func TestTryLockFileAllowsOneHolder(t *testing.T) {
	path := filepath.Join(t.TempDir(), "sub", "server.lock")
	first, err := TryLockFile(path)
	if err != nil {
		t.Fatalf("first lock failed: %v", err)
	}
	// flock locks belong to the open file description, so a second open in the same process
	// conflicts just like a second process would.
	if _, err = TryLockFile(path); !errors.Is(err, ErrLockHeld) {
		t.Fatalf("expected ErrLockHeld, got %v", err)
	}
	first.Close()
	second, err := TryLockFile(path)
	if err != nil {
		t.Fatalf("lock after release failed: %v", err)
	}
	second.Close()
}

// A lock file this user cannot write, e.g. one that a root process created, must still lock.
func TestTryLockFileOnReadOnlyFile(t *testing.T) {
	path := filepath.Join(t.TempDir(), "server.lock")
	if err := os.WriteFile(path, nil, 0444); err != nil {
		t.Fatal(err)
	}
	lock, err := TryLockFile(path)
	if err != nil {
		t.Fatalf("lock on a read-only file failed: %v", err)
	}
	lock.Close()
}
