// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"errors"
	"math"
	pb "node-agent/generated/service"
	"node-agent/util"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"syscall"
	"testing"

	"golang.org/x/sys/unix"
)

const mib = int64(1024 * 1024)

// testAllocate is the real allocation on Linux. Elsewhere it writes the data out.
func testAllocate(fd int, size int64) error {
	if runtime.GOOS == "linux" {
		return fallocate(fd, size)
	}
	data := make([]byte, size)
	for i := range data {
		data[i] = 1
	}
	if _, err := unix.Pwrite(fd, data, 0); err != nil {
		return err
	}
	return unix.Fsync(fd)
}

func stubBallastAllocate(t *testing.T, stub func(fd int, size int64) error) {
	t.Helper()
	saved := ballastAllocate
	ballastAllocate = stub
	t.Cleanup(func() { ballastAllocate = saved })
}

// allocateThenFail takes some space for real and then fails, like a disk that fills up midway.
func allocateThenFail(allocated int64) func(int, int64) error {
	return func(fd int, _ int64) error {
		if err := testAllocate(fd, allocated); err != nil {
			return err
		}
		return unix.ENOSPC
	}
}

func ballastTarget(disk string, size int64) *pb.BallastTarget {
	return &pb.BallastTarget{MountPoint: disk, SizeBytes: size}
}

func runBallast(targets ...*pb.BallastTarget) (*pb.ConfigureBallastOutput, string, error) {
	handler := NewConfigureBallastHandler(&pb.ConfigureBallastInput{Targets: targets}, "")
	response, err := handler.Handle(context.Background())
	return response.GetConfigureBallastOutput(), handler.logOut.String(), err
}

func mustRunBallast(t *testing.T, wantLog string, targets ...*pb.BallastTarget) {
	t.Helper()
	_, log, err := runBallast(targets...)
	if err != nil {
		t.Fatal(err)
	}
	if !strings.Contains(log, wantLog) {
		t.Fatalf("log = %q, want it to contain %q", log, wantLog)
	}
}

func wantBallastError(t *testing.T, err error, parts ...string) {
	t.Helper()
	if err == nil {
		t.Fatal("expected an error")
	}
	for _, part := range parts {
		if !strings.Contains(err.Error(), part) {
			t.Errorf("error = %q, want it to contain %q", err, part)
		}
	}
}

func ballastPath(disk string) string {
	return filepath.Join(disk, ballastFileName)
}

func createSparse(t *testing.T, disk string, size int64) {
	t.Helper()
	if err := os.WriteFile(ballastPath(disk), nil, 0644); err != nil {
		t.Fatal(err)
	}
	if err := os.Truncate(ballastPath(disk), size); err != nil {
		t.Fatal(err)
	}
}

func allocatedBytes(t *testing.T, disk string) int64 {
	t.Helper()
	info, err := os.Stat(ballastPath(disk))
	if err != nil {
		t.Fatal(err)
	}
	return info.Sys().(*syscall.Stat_t).Blocks * statBlockSize
}

func assertBallast(t *testing.T, disk string, size int64) {
	t.Helper()
	info, err := os.Lstat(ballastPath(disk))
	if err != nil {
		t.Fatal(err)
	}
	if info.Size() != size || info.Mode() != ballastFileMode {
		t.Errorf("ballast has size %d and mode %s, want %d and 0600",
			info.Size(), info.Mode(), size)
	}
	if got := allocatedBytes(t, disk); got < size {
		t.Errorf("ballast reserves %d of %d bytes", got, size)
	}
}

func assertNoBallast(t *testing.T, disk string) {
	t.Helper()
	if _, err := os.Lstat(ballastPath(disk)); !errors.Is(err, os.ErrNotExist) {
		t.Errorf("ballast on %s should not exist, got error %v", disk, err)
	}
}

func TestBallastDescribeOnly(t *testing.T) {
	disk := t.TempDir()
	handler := NewConfigureBallastHandler(&pb.ConfigureBallastInput{
		Targets:      []*pb.BallastTarget{{MountPoint: disk}},
		DescribeOnly: true,
	}, "")
	response, err := handler.Handle(context.Background())
	if err != nil {
		t.Fatal(err)
	}
	disks := response.GetConfigureBallastOutput().GetDisks()
	if len(disks) != 1 || disks[0].GetMountPoint() != disk ||
		disks[0].GetAvailableBytes() <= 0 ||
		disks[0].GetTotalBytes() < disks[0].GetAvailableBytes() {
		t.Errorf("disks = %v", disks)
	}
	assertNoBallast(t, disk)
}

func TestBallastCreateGrowAndShrink(t *testing.T) {
	stubBallastAllocate(t, testAllocate)
	disk := t.TempDir()
	for _, tc := range []struct {
		size int64
		want string
	}{
		{4 * mib, "created"}, {6 * mib, "grown"}, {2 * mib, "shrunk"}, {2 * mib, "unchanged"},
	} {
		mustRunBallast(t, tc.want, ballastTarget(disk, tc.size))
		assertBallast(t, disk, tc.size)
	}
}

func TestBallastRetriesInterruptedAllocation(t *testing.T) {
	calls := 0
	stubBallastAllocate(t, func(fd int, size int64) error {
		if calls++; calls == 1 {
			return unix.EINTR
		}
		return testAllocate(fd, size)
	})
	disk := t.TempDir()
	mustRunBallast(t, "created", ballastTarget(disk, 4*mib))
	assertBallast(t, disk, 4*mib)
}

func TestBallastRejectsSparseAllocation(t *testing.T) {
	// Succeeds but reserves nothing, as on a filesystem that doesn't really preallocate.
	stubBallastAllocate(t, unix.Ftruncate)
	disk := t.TempDir()
	_, _, err := runBallast(ballastTarget(disk, 4*mib))
	wantBallastError(t, err, disk, "reserves 0 of 4194304 bytes")
	assertNoBallast(t, disk)
}

func TestBallastFillsExistingSparseFile(t *testing.T) {
	stubBallastAllocate(t, testAllocate)
	same, larger := t.TempDir(), t.TempDir()
	createSparse(t, same, 4*mib)
	createSparse(t, larger, 6*mib)
	mustRunBallast(t, "shrunk", ballastTarget(same, 4*mib), ballastTarget(larger, 4*mib))
	assertBallast(t, same, 4*mib)
	assertBallast(t, larger, 4*mib)
}

func TestBallastRerunAllocatesOnlyTheMissingDisk(t *testing.T) {
	disk0, disk1 := t.TempDir(), t.TempDir()
	targets := []*pb.BallastTarget{ballastTarget(disk0, 4*mib), ballastTarget(disk1, 4*mib)}
	calls := 0
	stubBallastAllocate(t, func(fd int, size int64) error {
		// The first disk fails, and the second is still tried.
		if calls++; calls == 1 {
			return unix.EIO
		}
		return testAllocate(fd, size)
	})
	_, log, err := runBallast(targets...)
	wantBallastError(t, err, disk0, unix.EIO.Error())
	if !strings.Contains(log, disk1+" created") {
		t.Errorf("log = %q", log)
	}
	assertNoBallast(t, disk0)
	assertBallast(t, disk1, 4*mib)

	mustRunBallast(t, disk1+" unchanged", targets...)
	if calls != 3 {
		t.Errorf("allocated %d times, want 3", calls)
	}
	assertBallast(t, disk0, 4*mib)
}

func TestBallastFailedAllocationGivesTheSpaceBack(t *testing.T) {
	stubBallastAllocate(t, testAllocate)
	existing, missing := t.TempDir(), t.TempDir()
	mustRunBallast(t, "created", ballastTarget(existing, 2*mib))
	before := allocatedBytes(t, existing)

	stubBallastAllocate(t, allocateThenFail(3*mib))
	_, _, err := runBallast(ballastTarget(existing, 4*mib), ballastTarget(missing, 4*mib))
	wantBallastError(t, err, existing, missing, unix.ENOSPC.Error())
	if strings.Contains(err.Error(), "removed") {
		t.Errorf("error = %q, but no working ballast was removed", err)
	}
	assertBallast(t, existing, 2*mib)
	if after := allocatedBytes(t, existing); after != before {
		t.Errorf("ballast reserves %d bytes, want %d as before", after, before)
	}
	assertNoBallast(t, missing)
}

func TestBallastFailedFillOfSparseFileSaysItWasRemoved(t *testing.T) {
	stubBallastAllocate(t, allocateThenFail(3*mib))
	for _, size := range []int64{4 * mib, 6 * mib} {
		disk := t.TempDir()
		createSparse(t, disk, size)
		_, _, err := runBallast(ballastTarget(disk, 4*mib))
		wantBallastError(t, err, unix.ENOSPC.Error(), "was removed, so the disk has none now")
		assertNoBallast(t, disk)
	}
}

func TestBallastFailedUndoIsReported(t *testing.T) {
	if os.Geteuid() == 0 {
		t.Skip("root can delete from a read-only directory")
	}
	disk := t.TempDir()
	stubBallastAllocate(t, func(fd int, size int64) error {
		if err := os.Chmod(disk, 0500); err != nil {
			return err
		}
		return unix.ENOSPC
	})
	defer os.Chmod(disk, 0700)
	_, _, err := runBallast(ballastTarget(disk, 4*mib))
	wantBallastError(t, err, unix.ENOSPC.Error(), "cannot undo: "+unix.EACCES.Error())
}

func TestBallastLowSpaceChangesNoDisk(t *testing.T) {
	stubBallastAllocate(t, testAllocate)
	for _, short := range []*pb.BallastTarget{
		{SizeBytes: math.MaxInt64},
		// The ballast fits, but the disk would drop below the floor.
		{SizeBytes: 4 * mib, MinFreeBytes: math.MaxInt64},
	} {
		disk := t.TempDir()
		short.MountPoint = t.TempDir()
		_, _, err := runBallast(ballastTarget(disk, 4*mib), short)
		wantBallastError(t, err, short.MountPoint, "are available")
		assertNoBallast(t, disk)
		assertNoBallast(t, short.MountPoint)
	}
}

// On-prem mount points can be directories on one filesystem.
func TestBallastSharedFilesystemIsCheckedAsAWhole(t *testing.T) {
	stubBallastAllocate(t, func(int, int64) error {
		t.Error("nothing should be allocated")
		return unix.ENOSPC
	})
	_, available, err := diskSpace(t.TempDir())
	if err != nil {
		t.Fatal(err)
	}
	for name, tc := range map[string]struct{ size, firstFloor int64 }{
		"sizes":                  {available / 3 * 2, 0},
		"floor of another mount": {available / 3, available / 2},
	} {
		t.Run(name, func(t *testing.T) {
			disk0, disk1 := t.TempDir(), t.TempDir()
			_, _, err := runBallast(
				&pb.BallastTarget{MountPoint: disk0, SizeBytes: tc.size, MinFreeBytes: tc.firstFloor},
				ballastTarget(disk1, tc.size))
			wantBallastError(t, err, disk1, "set aside for other ballasts")
			assertNoBallast(t, disk0)
			assertNoBallast(t, disk1)
		})
	}
}

func TestBallastFloorDoesNotBlockFinishedDisk(t *testing.T) {
	stubBallastAllocate(t, testAllocate)
	disk := t.TempDir()
	mustRunBallast(t, "created", ballastTarget(disk, 4*mib))
	mustRunBallast(t, "unchanged",
		&pb.BallastTarget{MountPoint: disk, SizeBytes: 4 * mib, MinFreeBytes: math.MaxInt64})
}

func TestBallastRefusesAnythingButItsOwnFile(t *testing.T) {
	stubBallastAllocate(t, testAllocate)
	other := filepath.Join(t.TempDir(), "other")
	if err := os.WriteFile(other, nil, 0644); err != nil {
		t.Fatal(err)
	}
	for name, create := range map[string]func(path string) error{
		"symlink":   func(path string) error { return os.Symlink(other, path) },
		"dangling":  func(path string) error { return os.Symlink(other+"-missing", path) },
		"hard link": func(path string) error { return os.Link(other, path) },
		"directory": func(path string) error { return os.Mkdir(path, 0700) },
		"fifo":      func(path string) error { return unix.Mkfifo(path, 0600) },
	} {
		t.Run(name, func(t *testing.T) {
			disk := t.TempDir()
			if err := create(ballastPath(disk)); err != nil {
				t.Fatal(err)
			}
			_, _, err := runBallast(ballastTarget(disk, 4*mib))
			wantBallastError(t, err, disk, ballastFileName)
			if info, err := os.Stat(other); err != nil || info.Size() != 0 {
				t.Errorf("the linked file changed: %v, %v", info, err)
			}
		})
	}
}

func TestBallastInvalidInput(t *testing.T) {
	disk := t.TempDir()
	for name, targets := range map[string][]*pb.BallastTarget{
		"no targets":     nil,
		"relative path":  {ballastTarget("mnt/d0", mib)},
		"duplicate":      {ballastTarget(disk, mib), ballastTarget(disk+"/", mib)},
		"no size":        {ballastTarget(disk, 0)},
		"negative floor": {{MountPoint: disk, SizeBytes: mib, MinFreeBytes: -1}},
		"missing mount":  {ballastTarget(disk+"/missing", mib)},
	} {
		if _, _, err := runBallast(targets...); err == nil {
			t.Errorf("%s: expected an error", name)
		}
	}
	assertNoBallast(t, disk)
}

// Node agent can run as root for a different DB user, who must own the file.
func TestBallastBelongsToTheRequestedUser(t *testing.T) {
	if os.Geteuid() != 0 {
		t.Skip("only root can change the owner")
	}
	stubBallastAllocate(t, testAllocate)
	nobody, err := util.UserInfo("nobody")
	if err != nil {
		t.Fatal(err)
	}
	disk := t.TempDir()
	param := &pb.ConfigureBallastInput{Targets: []*pb.BallastTarget{ballastTarget(disk, 4*mib)}}
	for _, want := range []string{"created", "unchanged"} {
		handler := NewConfigureBallastHandler(param, "nobody")
		if _, err := handler.Handle(context.Background()); err != nil {
			t.Fatal(err)
		}
		if log := handler.logOut.String(); !strings.Contains(log, want) {
			t.Errorf("log = %q, want %s", log, want)
		}
	}
	info, err := os.Stat(ballastPath(disk))
	if err != nil {
		t.Fatal(err)
	}
	if uid := info.Sys().(*syscall.Stat_t).Uid; uid != nobody.UserID {
		t.Errorf("ballast is owned by uid %d, want %d", uid, nobody.UserID)
	}
	// The same file is refused when another user is asked for.
	_, _, err = runBallast(ballastTarget(disk, 4*mib))
	wantBallastError(t, err, "is owned by uid")
}
