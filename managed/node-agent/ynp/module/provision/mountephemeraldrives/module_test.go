// Copyright (c) YugabyteDB, Inc.

package mountephemeraldrives

import (
	"bytes"
	"context"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
)

// These helpers exercise production shell that requires GNU coreutils
// (readlink -e, realpath -m, chmod --reference). Skip on hosts that lack them
// (notably macOS), since the scripts only run on Linux DB nodes.
func requireGNUCoreutils(t *testing.T) {
	t.Helper()
	if runtime.GOOS != "linux" {
		t.Skipf(
			"mount_ephemeral_drives helpers require GNU coreutils on linux; got %s",
			runtime.GOOS,
		)
	}
}

func mountEphemeralDrivesModulePath(t *testing.T) string {
	t.Helper()
	requireGNUCoreutils(t)
	if projectDir := os.Getenv("PROJECT_DIR"); projectDir != "" {
		return filepath.Join(
			projectDir,
			"resources",
			"ynp",
			"modules",
			"provision",
			"mount_ephemeral_drives",
		)
	}
	path, err := filepath.Abs(
		filepath.Join(
			"..",
			"..",
			"..",
			"..",
			"resources",
			"ynp",
			"modules",
			"provision",
			"mount_ephemeral_drives",
		),
	)
	if err != nil {
		t.Fatalf("resolve module path: %v", err)
	}
	return path
}

func writeTestFile(t *testing.T, path string, content string) {
	t.Helper()
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		t.Fatalf("create directory for %s: %v", path, err)
	}
	if err := os.WriteFile(path, []byte(content), 0o644); err != nil {
		t.Fatalf("write %s: %v", path, err)
	}
}

// ociDisk is a disk and its lsblk -nr -o NAME,MOUNTPOINT output. signature is what blkid -p
// prints for it; a disk without one is blank. uuid is its filesystem UUID. blkidError makes blkid
// fail to open the disk, and lsblkFails makes lsblk fail on it.
type ociDisk struct {
	name       string
	tree       string
	signature  string
	uuid       string
	blkidError bool
	lsblkFails bool
}

// ociFstab returns a YBA-written fstab that mounts each given UUID at /mnt/d0, /mnt/d1, ...
// An empty UUID leaves that mount path out.
func ociFstab(uuids ...string) string {
	fstab := "UUID=root-uuid / xfs defaults 0 0\n"
	for i, uuid := range uuids {
		if uuid != "" {
			fstab += fmt.Sprintf("#/mnt/d%[1]d\nUUID=%[2]s /mnt/d%[1]d xfs defaults 0 2\n", i, uuid)
		}
	}
	return fstab
}

func ociDataDisk(name string) ociDisk {
	return ociDisk{name: name, tree: name + " \n"}
}

func ociBootDisk(name string) ociDisk {
	return ociDisk{
		name: name,
		tree: fmt.Sprintf("%[1]s \n%[1]s1 \n%[1]s2 /boot/efi\n%[1]s3 /boot\n%[1]s4 /\n", name),
	}
}

func writeTestExecutable(t *testing.T, path string, content string) {
	t.Helper()
	writeTestFile(t, path, content)
	if err := os.Chmod(path, 0o755); err != nil {
		t.Fatalf("make %s executable: %v", path, err)
	}
}

// runOCIDiskResolver runs get_oci_drives with a fake lsblk that lists the given disks in order,
// a fake blkid, and the given fstab. It returns the resolved drives, the full stdout and stderr.
func runOCIDiskResolver(
	t *testing.T,
	disks []ociDisk,
	requested string,
	mountPaths string,
	fstab string,
) (string, string, string, error) {
	t.Helper()
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"oci_disk_utils.sh.j2",
	)
	root := t.TempDir()
	fixtures := filepath.Join(root, "lsblk")
	diskList := "sr0 rom\n"
	for _, disk := range disks {
		diskList += disk.name + " disk\n"
		writeTestFile(t, filepath.Join(fixtures, "tree", disk.name), disk.tree)
		if disk.lsblkFails {
			writeTestFile(t, filepath.Join(fixtures, "lsblk-fails", disk.name), "")
		}
		if disk.signature != "" {
			writeTestFile(t, filepath.Join(fixtures, "blkid", disk.name), disk.signature+"\n")
		}
		if disk.blkidError {
			writeTestFile(t, filepath.Join(fixtures, "blkid-error", disk.name), "")
		}
		if disk.uuid != "" {
			writeTestFile(t, filepath.Join(fixtures, "uuid", disk.name), disk.uuid)
		}
	}
	fstabPath := filepath.Join(root, "fstab")
	writeTestFile(t, fstabPath, fstab)
	writeTestFile(t, filepath.Join(fixtures, "disks"), diskList)
	binDir := filepath.Join(root, "bin")
	writeTestExecutable(
		t,
		filepath.Join(binDir, "lsblk"),
		"#!/bin/bash\n"+
			"if [[ $1 == -dnr ]]; then cat \"$LSBLK_FIXTURES/disks\"; exit; fi\n"+
			"device=${!#}\n"+
			"name=${device##*/}\n"+
			"if [[ -e $LSBLK_FIXTURES/lsblk-fails/$name ]]; then\n"+
			"  echo >&2 \"lsblk: $device: failed\"; exit 1\n"+
			"fi\n"+
			"cat \"$LSBLK_FIXTURES/tree/$name\" 2>/dev/null || exit 32\n",
	)
	writeTestExecutable(
		t,
		filepath.Join(binDir, "blkid"),
		"#!/bin/bash\n"+
			"if [[ $1 == -c && $3 == -t ]]; then\n"+
			"  if compgen -G \"$LSBLK_FIXTURES/blkid-error/*\" >/dev/null; then\n"+
			"    echo >&2 \"error: blkid failed\"; exit 2\n"+
			"  fi\n"+
			"  matches=$(grep -lx \"${4#UUID=}\" \"$LSBLK_FIXTURES\"/uuid/* 2>/dev/null || true)\n"+
			"  if [[ -z \"$matches\" ]]; then\n"+
			"    exit 2\n"+
			"  fi\n"+
			"  printf '%s\\n' \"$matches\" | sed 's|.*/|/dev/|'\n"+
			"  exit 0\n"+
			"fi\n"+
			"[[ $1 == -p ]] || exit 4\n"+
			"name=${2##*/}\n"+
			"if [[ -e $LSBLK_FIXTURES/blkid-error/$name ]]; then\n"+
			"  echo >&2 \"error: $2: Permission denied\"; exit 2\n"+
			"fi\n"+
			"cat \"$LSBLK_FIXTURES/blkid/$name\" 2>/dev/null || exit 2\n",
	)
	script := `
set -euo pipefail
DEV_ROOT=/dev
DEFAULT_SSD_DRIVES=$2
read -r -a mounts <<< "$3"
FSTAB_PATH=$4
source "$1"
get_oci_drives
printf '%s\n' "$get_oci_drives_rv"
`
	cmd := exec.Command(
		"bash", "-c", script, "oci-disk-test", helperPath, requested, mountPaths, fstabPath)
	cmd.Env = append(
		os.Environ(),
		"PATH="+binDir+string(os.PathListSeparator)+os.Getenv("PATH"),
		"LSBLK_FIXTURES="+fixtures,
	)
	var stdout bytes.Buffer
	var stderr bytes.Buffer
	cmd.Stdout = &stdout
	cmd.Stderr = &stderr
	err := cmd.Run()
	lines := strings.Split(strings.TrimSpace(stdout.String()), "\n")
	return lines[len(lines)-1], stdout.String(), strings.TrimSpace(stderr.String()), err
}

func TestResolveOCIDrives(t *testing.T) {
	tests := []struct {
		name       string
		disks      []ociDisk
		requested  string
		mountPaths string
		fstab      string
		want       string
	}{
		{
			name:       "boot volume is sda",
			disks:      []ociDisk{ociBootDisk("sda"), ociDataDisk("sdb")},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
		},
		{
			name:       "boot volume is sdb",
			disks:      []ociDisk{ociDataDisk("sda"), ociBootDisk("sdb")},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sda",
		},
		{
			name:       "boot volume between data volumes",
			disks:      []ociDisk{ociDataDisk("sda"), ociBootDisk("sdb"), ociDataDisk("sdc")},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sda sdc",
		},
		{
			name:       "boot volume is the last requested name",
			disks:      []ociDisk{ociDataDisk("sda"), ociDataDisk("sdb"), ociBootDisk("sdc")},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sdb sda",
		},
		{
			name: "LVM boot volume is sdb",
			disks: []ociDisk{
				ociDataDisk("sda"),
				{name: "sdb", tree: "sdb \nsdb1 /boot/efi\nsdb2 /boot\nsdb3 \nocivolume-root /\n"},
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sda",
		},
		{
			name:       "data volume already mounted at a YBA mount path",
			disks:      []ociDisk{{name: "sda", tree: "sda /mnt/d0\n"}, ociBootDisk("sdb")},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sda",
		},
		{
			// The probe loop then rejects the boot volume.
			name:       "disk mounted outside YBA is not used",
			disks:      []ociDisk{{name: "sda", tree: "sda /backup\n"}, ociBootDisk("sdb")},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
		},
		{
			name: "unrequested disk does not replace requested data volumes",
			disks: []ociDisk{
				ociBootDisk("sda"),
				ociDataDisk("sdb"),
				ociDataDisk("sdc"),
				ociDataDisk("sdd"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sdb sdc",
		},
		{
			name:       "local NVMe drives",
			disks:      []ociDisk{ociBootDisk("sda"), ociDataDisk("sdb"), ociDataDisk("nvme0n1")},
			requested:  "nvme0n1",
			mountPaths: "/mnt/d0",
			want:       "nvme0n1",
		},
		{
			// The probe loop then skips the missing disk, and the mount fails.
			name:       "missing requested disk is kept",
			disks:      []ociDisk{ociBootDisk("sda"), ociDataDisk("sdc")},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
		},
		{
			name: "disk with data is not used",
			disks: []ociDisk{
				{name: "sda", tree: "sda \n", signature: `/dev/sda: TYPE="ext4"`},
				ociBootDisk("sdb"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
		},
		{
			name: "blank disk is used over a disk with data",
			disks: []ociDisk{
				{name: "sda", tree: "sda \n", signature: `/dev/sda: TYPE="xfs"`},
				ociBootDisk("sdb"),
				ociDataDisk("sdc"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdc",
		},
		{
			name: "disk blkid cannot open is not used",
			disks: []ociDisk{
				{name: "sda", tree: "sda \n", blkidError: true},
				ociBootDisk("sdb"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
		},
		{
			name: "disk lsblk fails on is not used",
			disks: []ociDisk{
				{name: "sda", tree: "sda \n", lsblkFails: true},
				ociBootDisk("sdb"),
				ociDataDisk("sdc"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdc",
		},
		{
			name: "disk mounted at another YBA mount path is not used",
			disks: []ociDisk{
				{name: "sda", tree: "sda /mnt/d1\n"},
				ociBootDisk("sdb"),
				ociDataDisk("sdc"),
				ociDataDisk("sdd"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sdd sdc",
		},
		{
			// fstab mounts data volumes with nofail, so they can be left unmounted.
			name: "unmounted data volumes with names swapped",
			disks: []ociDisk{
				ociBootDisk("sda"),
				{name: "sdb", tree: "sdb \n", uuid: "uuid-1"},
				{name: "sdc", tree: "sdc \n", uuid: "uuid-0"},
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      ociFstab("uuid-0", "uuid-1"),
			want:       "sdc sdb",
		},
		{
			name: "boot volume is sdb and the second data volume sda",
			disks: []ociDisk{
				{name: "sda", tree: "sda /mnt/d1\n", uuid: "uuid-1"},
				ociBootDisk("sdb"),
				{name: "sdc", tree: "sdc /mnt/d0\n", uuid: "uuid-0"},
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      ociFstab("uuid-0", "uuid-1"),
			want:       "sdc sda",
		},
		{
			name: "boot volume is the last requested name with data volumes in fstab",
			disks: []ociDisk{
				{name: "sda", tree: "sda /mnt/d0\n", uuid: "uuid-0"},
				{name: "sdb", tree: "sdb /mnt/d1\n", uuid: "uuid-1"},
				ociBootDisk("sdc"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      ociFstab("uuid-0", "uuid-1"),
			want:       "sda sdb",
		},
		{
			name:       "fstab entry for a detached volume",
			disks:      []ociDisk{ociBootDisk("sda"), ociDataDisk("sdb"), ociDataDisk("sdc")},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      ociFstab("detached-uuid"),
			want:       "sdb sdc",
		},
		{
			name: "fstab entry YBA did not write",
			disks: []ociDisk{
				ociBootDisk("sda"),
				{name: "sdb", tree: "sdb \n", uuid: "uuid-0"},
				{name: "sdc", tree: "sdc \n", uuid: "uuid-1"},
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      "UUID=uuid-1 /mnt/d0 xfs defaults 0 2\n",
			want:       "sdb sdc",
		},
		{
			name: "disk an earlier run mounted is used over a blank disk",
			disks: []ociDisk{
				ociDataDisk("sda"),
				ociBootDisk("sdb"),
				{name: "sdc", tree: "sdc /mnt/d0\n"},
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdc",
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			got, stdout, stderr, err := runOCIDiskResolver(
				t,
				test.disks,
				test.requested,
				test.mountPaths,
				test.fstab,
			)
			if err != nil {
				t.Fatalf("resolve OCI drives: %v\nstdout: %s\nstderr: %s", err, stdout, stderr)
			}
			if got != test.want {
				t.Fatalf("resolved drives = %q, want %q\nstdout: %s", got, test.want, stdout)
			}
		})
	}
}

func TestResolveOCIDrivesRefusesRequestedDisk(t *testing.T) {
	tests := []struct {
		name      string
		disks     []ociDisk
		requested string
		fstab     string
		wantError string
	}{
		{
			name: "lsblk fails on the requested disk",
			disks: []ociDisk{
				ociBootDisk("sda"),
				{name: "sdb", tree: "sdb \n", lsblkFails: true},
			},
			requested: "sdb",
			wantError: "Cannot tell whether requested disk sdb is the boot volume",
		},
		{
			// mount_drives would format it, partition table and all.
			name: "requested disk has partitions",
			disks: []ociDisk{
				ociBootDisk("sda"),
				ociDataDisk("sdb"),
				{name: "sdc", tree: "sdc \nsdc1 \n"},
				ociDataDisk("sdd"),
			},
			requested: "sdb sdc",
			wantError: "Requested disk sdc has partitions or holders. Refusing to format it.",
		},
		{
			name: "requested disk holds another mount path's filesystem",
			disks: []ociDisk{
				ociBootDisk("sda"),
				{name: "sdb", tree: "sdb \n", uuid: "uuid-1"},
				{name: "sdc", tree: "sdc \n", uuid: "uuid-x"},
			},
			requested: "sdb sdc",
			fstab:     ociFstab("", "uuid-1"),
			wantError: "Requested disk sdb holds the filesystem",
		},
		{
			name: "multiple disks hold the same fstab UUID",
			disks: []ociDisk{
				ociBootDisk("sda"),
				{name: "sdb", tree: "sdb \n", uuid: "uuid-0"},
				{name: "sdc", tree: "sdc \n", uuid: "uuid-0"},
			},
			requested: "sdb sdc",
			fstab:     ociFstab("uuid-0", ""),
			wantError: "Multiple devices hold filesystem UUID uuid-0 for /mnt/d0",
		},
		{
			name: "blkid fails looking up an fstab UUID",
			disks: []ociDisk{
				ociBootDisk("sda"),
				{name: "sdb", tree: "sdb \n", blkidError: true},
			},
			requested: "sdb",
			fstab:     ociFstab("uuid-0"),
			wantError: "blkid failed looking up filesystem UUID uuid-0 for /mnt/d0",
		},
		{
			name: "fstab UUID is on a non-sd device",
			disks: []ociDisk{
				ociBootDisk("sda"),
				ociDataDisk("sdb"),
				{name: "sdb1", tree: "sdb1 \n", uuid: "uuid-0"},
			},
			requested: "sdb",
			fstab:     ociFstab("uuid-0"),
			wantError: "Filesystem UUID uuid-0 for /mnt/d0 is on unexpected device /dev/sdb1",
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			_, stdout, stderr, err := runOCIDiskResolver(
				t,
				test.disks,
				test.requested,
				"/mnt/d0 /mnt/d1",
				test.fstab,
			)
			if err == nil {
				t.Fatalf("resolved OCI drives, want an error\nstdout: %s", stdout)
			}
			if !strings.Contains(stderr, test.wantError) {
				t.Fatalf("stderr does not contain %q: %s", test.wantError, stderr)
			}
		})
	}
}

func TestRenderedScriptResolvesOCIDrives(t *testing.T) {
	modulePath := mountEphemeralDrivesModulePath(t)
	module := NewMountEphemeralDrive(filepath.Dir(modulePath))
	values := map[string]any{
		"cloud_type":     "oci",
		"device_paths":   "sdb",
		"mount_paths":    "/mnt/d0",
		"imdsv2required": "False",
	}

	rendered, err := module.RenderTemplates(context.Background(), values)
	if err != nil {
		t.Fatalf("render mount script: %v", err)
	}
	script := rendered.RenderedContent("run")
	for _, expected := range []string{
		`get_oci_drives() {`,
		`elif [[ $CLOUD_TYPE == "oci" ]]; then`,
		`get_ephemeral_drives_rv=$get_oci_drives_rv`,
		`if [[ $CLOUD_TYPE == "oci" ]]; then`,
	} {
		if !strings.Contains(script, expected) {
			t.Fatalf("rendered script does not contain %q", expected)
		}
	}

	// Skipping a device mounted outside YBA must extend the probe loop only where the next
	// iteration probes another device, or the loop probes the same device forever.
	extension := "max_iterations=$((max_iterations+1))"
	guard := `if [[ $CLOUD_TYPE == "aws" && "$DRIVE_SCHEME" == "nvme" ]]; then`
	if count := strings.Count(script, extension); count != 1 {
		t.Fatalf("rendered script extends the probe loop %d times, want 1", count)
	}
	extensionOffset := strings.Index(script, extension)
	guardOffset := strings.LastIndex(script[:extensionOffset], guard)
	if guardOffset < 0 ||
		strings.TrimSpace(script[guardOffset+len(guard):extensionOffset]) != "" {
		t.Fatal("rendered script extends the probe loop outside the AWS NVMe path")
	}

	scriptPath := filepath.Join(t.TempDir(), "mount_ephemeral_drives.sh")
	if err := os.WriteFile(scriptPath, []byte(script), 0o700); err != nil {
		t.Fatalf("write rendered script: %v", err)
	}
	if output, err := exec.Command("bash", "-n", scriptPath).CombinedOutput(); err != nil {
		t.Fatalf("rendered script has invalid shell syntax: %v\n%s", err, output)
	}
}
