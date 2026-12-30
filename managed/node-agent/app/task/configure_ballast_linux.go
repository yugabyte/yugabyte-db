// Copyright (c) YugabyteDB, Inc.

package task

import (
	"fmt"

	"golang.org/x/sys/unix"
)

func fallocate(fd int, size int64) error {
	return unix.Fallocate(fd, 0, 0, size)
}

// diskSpace returns the total and available bytes from the statvfs fields the database itself uses:
// f_blocks and f_bavail, in units of f_frsize.
func diskSpace(path string) (int64, int64, error) {
	stat := &unix.Statfs_t{}
	if err := unix.Statfs(path, stat); err != nil {
		return 0, 0, fmt.Errorf("cannot read the disk space of %s: %w", path, err)
	}
	return int64(stat.Blocks) * int64(stat.Frsize), int64(stat.Bavail) * int64(stat.Frsize), nil
}
