// Copyright (c) YugabyteDB, Inc.

package util

import (
	"os"
	"path/filepath"
	"syscall"
)

// serverLockFileName is the name of the lock file, in the config dir, that guards the server.
const serverLockFileName = "node-agent.lock"

// LockServer takes an exclusive, non-blocking lock so that only one server runs per install.
// The kernel releases the lock when the process exits. The caller must keep the returned file
// open for the life of the server.
func LockServer() (*os.File, error) {
	return lockFile(filepath.Join(ConfigDir(), serverLockFileName))
}

// lockFile opens the file read-only, so it still locks when another user, e.g. root, created it.
func lockFile(path string) (*os.File, error) {
	file, err := os.OpenFile(path, os.O_RDONLY|os.O_CREATE, 0644)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(file.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		file.Close()
		return nil, err
	}
	return file, nil
}
