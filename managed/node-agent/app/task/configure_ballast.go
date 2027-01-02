// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"errors"
	"fmt"
	"node-agent/app/task/module"
	pb "node-agent/generated/service"
	"node-agent/util"
	"path/filepath"

	"golang.org/x/sys/unix"
)

const (
	ballastFileName = "EMERGENCY_BALLAST.delete-only-per-runbook"
	ballastFileMode = 0600
	// Unit of st_blocks, whatever the block size of the filesystem.
	statBlockSize = 512
)

// ballastAllocate reserves space for the first size bytes of the file. Replaced in tests.
var ballastAllocate = fallocate

// ConfigureBallast makes the ballast file on each data disk exactly the requested size, fully
// allocated. A file that already is gets left alone, so a rerun only works on the disks that still
// need it.
type ConfigureBallast struct {
	param    *pb.ConfigureBallastInput
	username string
	logOut   util.Buffer
}

// NewConfigureBallastHandler returns a new instance of ConfigureBallast.
func NewConfigureBallastHandler(
	param *pb.ConfigureBallastInput,
	username string,
) *ConfigureBallast {
	return &ConfigureBallast{
		param:    param,
		username: username,
		logOut:   util.NewBuffer(module.MaxBufferCapacity),
	}
}

// CurrentTaskStatus implements the AsyncTask method.
func (h *ConfigureBallast) CurrentTaskStatus() *TaskStatus {
	return &TaskStatus{
		Info:       h.logOut,
		ExitStatus: &ExitStatus{},
	}
}

func (h *ConfigureBallast) String() string {
	return "Configure Ballast Task"
}

// Handle implements the AsyncTask method.
func (h *ConfigureBallast) Handle(ctx context.Context) (*pb.DescribeTaskResponse, error) {
	output, err := h.configure(ctx)
	if err != nil {
		util.FileLogger().Error(ctx, err.Error())
		return nil, err
	}
	return &pb.DescribeTaskResponse{
		Data: &pb.DescribeTaskResponse_ConfigureBallastOutput{
			ConfigureBallastOutput: output,
		},
	}, nil
}

func (h *ConfigureBallast) configure(ctx context.Context) (*pb.ConfigureBallastOutput, error) {
	if err := h.validate(); err != nil {
		return nil, err
	}
	if !h.param.GetDescribeOnly() {
		if err := h.ensureAll(ctx); err != nil {
			return nil, err
		}
	}
	output := &pb.ConfigureBallastOutput{}
	for _, target := range h.param.GetTargets() {
		total, available, err := diskSpace(target.GetMountPoint())
		if err != nil {
			return nil, err
		}
		output.Disks = append(output.Disks, &pb.BallastDisk{
			MountPoint:     target.GetMountPoint(),
			TotalBytes:     total,
			AvailableBytes: available,
		})
	}
	return output, nil
}

func (h *ConfigureBallast) validate() error {
	if len(h.param.GetTargets()) == 0 {
		return errors.New("at least one ballast target is required")
	}
	seen := map[string]bool{}
	for _, target := range h.param.GetTargets() {
		mountPoint := target.GetMountPoint()
		if !filepath.IsAbs(mountPoint) {
			return fmt.Errorf("mount point %q is not an absolute path", mountPoint)
		}
		if seen[filepath.Clean(mountPoint)] {
			return fmt.Errorf("mount point %s is given more than once", mountPoint)
		}
		seen[filepath.Clean(mountPoint)] = true
		if h.param.GetDescribeOnly() {
			continue
		}
		if target.GetSizeBytes() <= 0 || target.GetMinFreeBytes() < 0 {
			return fmt.Errorf(
				"invalid ballast size %d or minimum free space %d for %s",
				target.GetSizeBytes(), target.GetMinFreeBytes(), mountPoint)
		}
	}
	return nil
}

// ensureAll changes nothing unless every disk passes its checks. After that, a failure on one disk
// doesn't stop the others.
func (h *ConfigureBallast) ensureAll(ctx context.Context) error {
	user, err := util.UserInfo(h.username)
	if err != nil {
		return err
	}
	disks := []*ballastDisk{}
	defer func() {
		for _, disk := range disks {
			disk.close()
		}
	}()
	var errs []error
	for _, target := range h.param.GetTargets() {
		disk, err := openBallastDisk(target, user)
		if err != nil {
			errs = append(errs, fmt.Errorf("%s: %w", target.GetMountPoint(), err))
			continue
		}
		disks = append(disks, disk)
	}
	errs = append(errs, checkTotalSpace(disks)...)
	if len(errs) > 0 {
		return errors.Join(errs...)
	}
	for _, disk := range disks {
		if err := ctx.Err(); err != nil {
			return errors.Join(append(errs, err)...)
		}
		action, err := disk.ensure(ctx)
		if err != nil {
			errs = append(errs, fmt.Errorf("%s: %w", disk.target.GetMountPoint(), err))
			continue
		}
		h.logOut.WriteLine("Ballast on %s %s, size %d bytes",
			disk.target.GetMountPoint(), action, disk.target.GetSizeBytes())
	}
	return errors.Join(errs...)
}

// checkTotalSpace checks the disks together, because on-prem mount points can be directories on one
// filesystem and then draw on the same free space.
func checkTotalSpace(disks []*ballastDisk) []error {
	minFree, reserved := map[uint64]int64{}, map[uint64]int64{}
	for _, disk := range disks {
		minFree[disk.device] = max(minFree[disk.device], disk.target.GetMinFreeBytes())
	}
	var errs []error
	for _, disk := range disks {
		if err := disk.checkSpace(reserved[disk.device], minFree[disk.device]); err != nil {
			errs = append(errs, fmt.Errorf("%s: %w", disk.target.GetMountPoint(), err))
			continue
		}
		reserved[disk.device] += max(disk.missing(), 0)
	}
	return errs
}

// ballastDisk works on the ballast through descriptors. Node agent can run as root while the DB
// user owns the mount point, so a path could be swapped for a link between a check and its use.
type ballastDisk struct {
	target *pb.BallastTarget
	user   *util.UserDetail
	dirFd  int
	// Identifies the filesystem.
	device uint64
	// -1 if the file doesn't exist yet.
	fd        int
	size      int64
	allocated int64
}

func openBallastDisk(target *pb.BallastTarget, user *util.UserDetail) (*ballastDisk, error) {
	dirFd, err := unix.Open(
		target.GetMountPoint(), unix.O_RDONLY|unix.O_DIRECTORY|unix.O_CLOEXEC, 0)
	if err != nil {
		return nil, fmt.Errorf("cannot open the mount point: %w", err)
	}
	disk := &ballastDisk{target: target, user: user, dirFd: dirFd, fd: -1}
	dirStat := &unix.Stat_t{}
	if err := unix.Fstat(dirFd, dirStat); err != nil {
		disk.close()
		return nil, fmt.Errorf("cannot stat the mount point: %w", err)
	}
	disk.device = uint64(dirStat.Dev)
	// O_NONBLOCK keeps the open from hanging on a FIFO.
	fd, err := unix.Openat(dirFd, ballastFileName,
		unix.O_RDWR|unix.O_NOFOLLOW|unix.O_NONBLOCK|unix.O_CLOEXEC, 0)
	if errors.Is(err, unix.ENOENT) {
		return disk, nil
	}
	if err != nil {
		disk.close()
		return nil, fmt.Errorf("cannot open %s: %w", ballastFileName, err)
	}
	disk.fd = fd
	stat, err := disk.refresh()
	if err == nil {
		if uint32(stat.Mode)&unix.S_IFMT != unix.S_IFREG || uint64(stat.Nlink) != 1 {
			err = fmt.Errorf("%s is not a regular file with a single link", ballastFileName)
		} else if stat.Uid != user.UserID {
			err = fmt.Errorf(
				"%s is owned by uid %d, want %d", ballastFileName, stat.Uid, user.UserID)
		}
	}
	if err != nil {
		disk.close()
		return nil, err
	}
	return disk, nil
}

func (d *ballastDisk) close() {
	if d.fd >= 0 {
		unix.Close(d.fd)
	}
	unix.Close(d.dirFd)
}

// refresh reads the size and the allocated bytes of the file.
func (d *ballastDisk) refresh() (*unix.Stat_t, error) {
	stat := &unix.Stat_t{}
	if err := unix.Fstat(d.fd, stat); err != nil {
		return nil, fmt.Errorf("cannot stat the ballast: %w", err)
	}
	d.size = stat.Size
	d.allocated = stat.Blocks * statBlockSize
	return stat, nil
}

// missing returns the bytes still to allocate, negative if the file has more than it needs.
func (d *ballastDisk) missing() int64 {
	return d.target.GetSizeBytes() - d.allocated
}

// checkSpace fails if allocating the rest of the ballast would leave less than minFree. The reserved
// bytes are the ones other ballasts on the same filesystem are about to take.
func (d *ballastDisk) checkSpace(reserved, minFree int64) error {
	missing := d.missing()
	if missing <= 0 {
		return nil
	}
	_, available, err := diskSpace(d.target.GetMountPoint())
	if err != nil {
		return err
	}
	available -= reserved
	if missing > available-minFree {
		return fmt.Errorf(
			"the ballast needs %d more bytes and must leave %d free, but only %d are available"+
				" (%d set aside for other ballasts on the same filesystem)",
			missing, minFree, available, reserved)
	}
	return nil
}

func (d *ballastDisk) ensure(ctx context.Context) (string, error) {
	target := d.target.GetSizeBytes()
	action := "unchanged"
	if d.size > target {
		if err := unix.Ftruncate(d.fd, target); err != nil {
			return "", fmt.Errorf("cannot shrink the ballast: %w", err)
		}
		action = "shrunk"
		if _, err := d.refresh(); err != nil {
			return "", err
		}
	}
	// The second condition catches a sparse file: it has the size but doesn't reserve the space.
	if d.size < target || d.allocated < target {
		// The free space can have changed since the first check, and shrinking a file with holes can
		// leave more to allocate.
		if err := d.checkSpace(0, d.target.GetMinFreeBytes()); err != nil {
			return "", err
		}
		existed := d.fd >= 0
		if err := d.allocate(ctx); err != nil {
			return "", err
		}
		if !existed {
			action = "created"
		} else if action == "unchanged" {
			action = "grown"
		}
	}
	if err := unix.Fchmod(d.fd, ballastFileMode); err != nil {
		return "", fmt.Errorf("cannot set the mode of the ballast: %w", err)
	}
	return action, nil
}

// allocate fills the file up to the target size, or gives back the space it took. A failed
// allocation keeps what it got before failing, which could leave the disk full.
func (d *ballastDisk) allocate(ctx context.Context) error {
	existed, oldSize, hadHoles := d.fd >= 0, d.size, d.allocated < d.size
	if !existed {
		fd, err := unix.Openat(d.dirFd, ballastFileName,
			unix.O_RDWR|unix.O_CREAT|unix.O_EXCL|unix.O_NOFOLLOW|unix.O_CLOEXEC, ballastFileMode)
		if err != nil {
			return fmt.Errorf("cannot create the ballast: %w", err)
		}
		d.fd = fd
	}
	err := d.fill(ctx, existed)
	if err == nil {
		return nil
	}
	err = fmt.Errorf("cannot allocate the ballast: %w", err)
	if existed && !hadHoles {
		if undoErr := unix.Ftruncate(d.fd, oldSize); undoErr != nil {
			return fmt.Errorf("%w; the file may still hold the space, cannot undo: %w", err, undoErr)
		}
		return err
	}
	// Truncating frees only what is past the old size, so a file that had holes before it has to go.
	if undoErr := unix.Unlinkat(d.dirFd, ballastFileName, 0); undoErr != nil {
		return fmt.Errorf("%w; the file may still hold the space, cannot undo: %w", err, undoErr)
	}
	if existed {
		return fmt.Errorf(
			"%w; the existing ballast had holes and was removed, so the disk has none now", err)
	}
	return err
}

func (d *ballastDisk) fill(ctx context.Context, existed bool) error {
	if !existed && !d.user.IsCurrent {
		if err := unix.Fchown(d.fd, int(d.user.UserID), int(d.user.GroupID)); err != nil {
			return fmt.Errorf("cannot set the owner: %w", err)
		}
	}
	target := d.target.GetSizeBytes()
	for {
		err := ballastAllocate(d.fd, target)
		if err == nil {
			break
		}
		// The Go runtime preempts goroutines with signals, which can interrupt a long allocation.
		if !errors.Is(err, unix.EINTR) {
			return err
		}
		if ctx.Err() != nil {
			return ctx.Err()
		}
	}
	if _, err := d.refresh(); err != nil {
		return err
	}
	if d.size != target || d.allocated < target {
		return fmt.Errorf(
			"the file reserves %d of %d bytes (file size %d)", d.allocated, target, d.size)
	}
	return nil
}
