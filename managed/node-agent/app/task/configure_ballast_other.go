// Copyright (c) YugabyteDB, Inc.

//go:build !linux

package task

import (
	"errors"
	"fmt"

	"golang.org/x/sys/unix"
)

// Node agent only ships for Linux. This lets the package build and its tests run elsewhere.
func fallocate(fd int, size int64) error {
	return errors.ErrUnsupported
}

func diskSpace(path string) (int64, int64, error) {
	stat := &unix.Statfs_t{}
	if err := unix.Statfs(path, stat); err != nil {
		return 0, 0, fmt.Errorf("cannot read the disk space of %s: %w", path, err)
	}
	return int64(stat.Blocks) * int64(stat.Bsize), int64(stat.Bavail) * int64(stat.Bsize), nil
}
