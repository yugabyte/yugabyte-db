// Copyright (c) YugabyteDB, Inc.

package util

import (
	"errors"
	"os"
	"path/filepath"
	"syscall"
)

const serverLockFile = "node-agent.lock"

// ErrLockHeld is returned when another process holds the lock.
var ErrLockHeld = errors.New("lock is held by another process")

// ServerLockPath returns the lock file that allows only one node agent server per install.
func ServerLockPath() string {
	return filepath.Join(ConfigDir(), serverLockFile)
}

// TryLockFile takes a non-blocking exclusive flock on path. The kernel drops the lock when the
// process exits, so a crash never leaves it stale. The file is opened read-only, which is enough
// for flock, so the lock still works when another user, e.g. root, created the file. The caller
// must keep the returned file referenced: closing it (or letting it be garbage collected) releases
// the lock.
func TryLockFile(path string) (*os.File, error) {
	if err := os.MkdirAll(filepath.Dir(path), 0755); err != nil {
		return nil, err
	}
	file, err := os.OpenFile(path, os.O_RDONLY|os.O_CREATE, 0644)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(file.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		file.Close()
		if errors.Is(err, syscall.EWOULDBLOCK) {
			return nil, ErrLockHeld
		}
		return nil, err
	}
	return file, nil
}
