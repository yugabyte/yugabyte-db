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
	"sort"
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

// azure_disk_utils.sh.j2 uses GNU realpath -m, readlink -e, and chmod --reference.
// Skip helper-driven tests on platforms that only ship BSD/macOS userland.
func requireGNUUserland(t *testing.T) {
	t.Helper()
	if err := exec.Command("realpath", "-m", "/").Run(); err != nil {
		t.Skip("requires GNU realpath -m (Linux); skipping on this host")
	}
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

func addNVMeController(
	t *testing.T,
	sysClassNVMe string,
	controller string,
	model string,
) {
	t.Helper()
	writeTestFile(t, filepath.Join(sysClassNVMe, controller, "model"), model+"\n")
	writeTestFile(
		t,
		filepath.Join(sysClassNVMe, controller, "device", "vendor"),
		"0x1414\n",
	)
}

func addNVMeNamespace(
	t *testing.T,
	devRoot string,
	sysClassNVMe string,
	controller string,
	device string,
	namespaceID string,
) string {
	t.Helper()
	devicePath := filepath.Join(devRoot, device)
	writeTestFile(t, devicePath, "")
	writeTestFile(
		t,
		filepath.Join(sysClassNVMe, controller, device, "nsid"),
		namespaceID+"\n",
	)
	return devicePath
}

func runAzureDiskResolver(
	t *testing.T,
	devRoot string,
	sysClassNVMe string,
	sysClassBlock string,
	helperPath string,
	lun string,
	nvmeIDCommand ...string,
) (string, string, error) {
	t.Helper()
	requireGNUUserland(t)
	command := "disabled"
	if len(nvmeIDCommand) > 0 {
		command = nvmeIDCommand[0]
	}
	script := `
set -euo pipefail
DEV_ROOT=$1
AZURE_DISK_ROOT=$DEV_ROOT/disk/azure
SYS_CLASS_NVME=$2
SYS_CLASS_BLOCK=$3
AZURE_NVME_ID_COMMAND=$6
source "$4"
resolve_azure_data_disk "$5"
printf '%s\n' "$AZURE_DATA_DISK"
`
	cmd := exec.Command(
		"bash",
		"-c",
		script,
		"azure-disk-test",
		devRoot,
		sysClassNVMe,
		sysClassBlock,
		helperPath,
		lun,
		command,
	)
	var stdout bytes.Buffer
	var stderr bytes.Buffer
	cmd.Stdout = &stdout
	cmd.Stderr = &stderr
	err := cmd.Run()
	return strings.TrimSpace(stdout.String()), strings.TrimSpace(stderr.String()), err
}

func TestResolveLegacyAzureSCSIDiskByLUN(t *testing.T) {
	root := t.TempDir()
	devRoot := filepath.Join(root, "dev")
	sysClassNVMe := filepath.Join(root, "sys", "class", "nvme")
	sysClassBlock := filepath.Join(root, "sys", "class", "block")
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)

	devicePath := filepath.Join(devRoot, "sdc")
	writeTestFile(t, devicePath, "")
	lunPath := filepath.Join(devRoot, "disk", "azure", "scsi1", "lun0")
	if err := os.MkdirAll(filepath.Dir(lunPath), 0o755); err != nil {
		t.Fatalf("create legacy Azure link directory: %v", err)
	}
	if err := os.Symlink(devicePath, lunPath); err != nil {
		t.Fatalf("create legacy Azure LUN link: %v", err)
	}

	output, stderr, err := runAzureDiskResolver(
		t,
		devRoot,
		sysClassNVMe,
		sysClassBlock,
		helperPath,
		"0",
	)
	if err != nil {
		t.Fatalf(
			"resolve legacy Azure SCSI disk: %v\nstdout: %s\nstderr: %s",
			err,
			output,
			stderr,
		)
	}
	if output != devicePath {
		t.Fatalf("resolved device = %q, want %q", output, devicePath)
	}
}

func TestResolveAzureNVMeDataDiskExcludesLocalDisk(t *testing.T) {
	root := t.TempDir()
	devRoot := filepath.Join(root, "dev")
	sysClassNVMe := filepath.Join(root, "sys", "class", "nvme")
	sysClassBlock := filepath.Join(root, "sys", "class", "block")
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)

	addNVMeController(t, sysClassNVMe, "nvme0", "MSFT NVMe Accelerator v1.0")
	osDisk := addNVMeNamespace(t, devRoot, sysClassNVMe, "nvme0", "nvme0n1", "1")
	dataDisk := addNVMeNamespace(t, devRoot, sysClassNVMe, "nvme0", "nvme0n2", "2")

	addNVMeController(t, sysClassNVMe, "nvme1", "Microsoft NVMe Direct Disk v2")
	localDisk := addNVMeNamespace(t, devRoot, sysClassNVMe, "nvme1", "nvme1n1", "1")

	for link, target := range map[string]string{
		filepath.Join(devRoot, "disk", "azure", "os"):                     osDisk,
		filepath.Join(devRoot, "disk", "azure", "local", "by-index", "1"): localDisk,
	} {
		if err := os.MkdirAll(filepath.Dir(link), 0o755); err != nil {
			t.Fatalf("create Azure link directory: %v", err)
		}
		if err := os.Symlink(target, link); err != nil {
			t.Fatalf("create Azure link %s: %v", link, err)
		}
	}

	output, stderr, err := runAzureDiskResolver(
		t,
		devRoot,
		sysClassNVMe,
		sysClassBlock,
		helperPath,
		"0",
	)
	if err != nil {
		t.Fatalf(
			"resolve Azure NVMe data disk: %v\nstdout: %s\nstderr: %s",
			err,
			output,
			stderr,
		)
	}
	if output != dataDisk {
		t.Fatalf(
			"resolved device = %q, want data disk %q (local disk is %q)",
			output,
			dataDisk,
			localDisk,
		)
	}
}

func TestAzureNVMeResolverFailsWithOnlyLocalDisk(t *testing.T) {
	root := t.TempDir()
	devRoot := filepath.Join(root, "dev")
	sysClassNVMe := filepath.Join(root, "sys", "class", "nvme")
	sysClassBlock := filepath.Join(root, "sys", "class", "block")
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)

	addNVMeController(t, sysClassNVMe, "nvme1", "Microsoft NVMe Direct Disk v2")
	localDisk := addNVMeNamespace(t, devRoot, sysClassNVMe, "nvme1", "nvme1n1", "1")
	// Even a stale or incorrect by-LUN link must not override the NVMe
	// controller's positive identification of this device as local storage.
	bogusDataLink := filepath.Join(devRoot, "disk", "azure", "data", "by-lun", "0")
	if err := os.MkdirAll(filepath.Dir(bogusDataLink), 0o755); err != nil {
		t.Fatalf("create Azure data link directory: %v", err)
	}
	if err := os.Symlink(localDisk, bogusDataLink); err != nil {
		t.Fatalf("create bogus Azure data link: %v", err)
	}
	fakeNVMeID := filepath.Join(root, "fake-azure-nvme-id")
	writeTestFile(
		t,
		fakeNVMeID,
		"#!/bin/bash\n"+
			"echo AZURE_DISK_TYPE=data\n"+
			"echo AZURE_DISK_LUN=0\n",
	)
	if err := os.Chmod(fakeNVMeID, 0o755); err != nil {
		t.Fatalf("make fake azure-nvme-id executable: %v", err)
	}

	output, stderr, err := runAzureDiskResolver(
		t,
		devRoot,
		sysClassNVMe,
		sysClassBlock,
		helperPath,
		"0",
		fakeNVMeID,
	)
	if err == nil {
		t.Fatalf(
			"resolver unexpectedly selected a local Azure disk: stdout: %s, stderr: %s",
			output,
			stderr,
		)
	}
	if !strings.Contains(stderr, "Unable to identify an Azure data disk for LUN 0") {
		t.Fatalf(
			"unexpected resolver failure: %v\nstdout: %s\nstderr: %s",
			err,
			output,
			stderr,
		)
	}
}

func TestRenderedScriptKeepsAzureDiskIdentity(t *testing.T) {
	modulePath := mountEphemeralDrivesModulePath(t)
	module := NewMountEphemeralDrive(filepath.Dir(modulePath))
	values := map[string]any{
		"cloud_type":       "azu",
		"device_paths":     "sdc",
		"mount_paths":      "/mnt/d0",
		"disk_lun_indexes": "0",
		"imdsv2required":   "False",
	}

	rendered, err := module.RenderTemplates(context.Background(), values)
	if err != nil {
		t.Fatalf("render mount script: %v", err)
	}
	script := rendered.RenderedContent("run")
	for _, expected := range []string{
		`readonly MOUNT_PATHS_B64="L21udC9kMA=="`,
		`device_path=$e`,
		`elif [[ $CLOUD_TYPE == "aws" && "$DRIVE_SCHEME" == "nvme" ]]; then`,
		`validate_azure_data_disk "$canonical_device_path"`,
		`replace_fstab_mount_entry`,
		`mount "$mount_path"`,
		`MSFT NVMe Accelerator v1.0`,
	} {
		if !strings.Contains(script, expected) {
			t.Fatalf("rendered script does not contain %q", expected)
		}
	}
	if strings.Contains(script, `readonly MOUNT_PATHS="/mnt/d0"`) {
		t.Fatal("rendered script contains an unencoded mount-path assignment")
	}
	formatOffset := strings.Index(script, "/sbin/mkfs.xfs $device_path -f")
	if formatOffset < 0 {
		t.Fatal("rendered script does not contain the XFS formatting command")
	}
	if guardOffset := strings.LastIndex(
		script[:formatOffset],
		`validate_azure_data_disk "$canonical_device_path"`,
	); guardOffset < 0 {
		t.Fatal("rendered script does not revalidate the Azure LUN before formatting")
	}

	scriptPath := filepath.Join(t.TempDir(), "mount_ephemeral_drives.sh")
	if err := os.WriteFile(scriptPath, []byte(script), 0o700); err != nil {
		t.Fatalf("write rendered script: %v", err)
	}
	if output, err := exec.Command("bash", "-n", scriptPath).CombinedOutput(); err != nil {
		t.Fatalf("rendered script has invalid shell syntax: %v\n%s", err, output)
	}
}

func TestReplaceFstabMountEntryUpdatesStaleUUID(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	fstabPath := filepath.Join(t.TempDir(), "fstab")
	writeTestFile(
		t,
		fstabPath,
		"# unrelated entry\n"+
			"UUID=root / xfs defaults 0 1\n"+
			"#/mnt/d0\n"+
			"UUID=stale /mnt/d0 xfs defaults,nofail 0 2\n"+
			"/dev/nvme9n9 /mnt/d0 xfs defaults 0 2\n",
	)

	script := `
set -euo pipefail
source "$1"
replace_fstab_mount_entry "$2" /mnt/d0 current-uuid xfs defaults,noatime,nofail
`
	if output, err := exec.Command(
		"bash",
		"-c",
		script,
		"fstab-test",
		helperPath,
		fstabPath,
	).CombinedOutput(); err != nil {
		t.Fatalf("replace fstab entry: %v\n%s", err, output)
	}

	contentBytes, err := os.ReadFile(fstabPath)
	if err != nil {
		t.Fatalf("read updated fstab: %v", err)
	}
	content := string(contentBytes)
	expectedEntry := "UUID=current-uuid /mnt/d0 xfs defaults,noatime,nofail 0 2"
	if strings.Count(content, "#/mnt/d0") != 1 ||
		strings.Count(content, expectedEntry) != 1 {
		t.Fatalf("updated fstab does not contain exactly one current entry:\n%s", content)
	}
	if strings.Contains(content, "UUID=stale") || strings.Contains(content, "/dev/nvme9n9") {
		t.Fatalf("updated fstab retained a stale mount entry:\n%s", content)
	}
	if !strings.Contains(content, "UUID=root / xfs defaults 0 1") {
		t.Fatalf("updated fstab removed an unrelated entry:\n%s", content)
	}
}

// cloud-init's ephemeral0 line ("/dev/xvdb /mnt") names the data volume by device path under
// /mnt. Only that entry goes: the same device under any other path, or another device under
// /mnt, is a user's entry and must stay.
func TestReplaceFstabMountEntryRemovesCloudInitEntryOnly(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	tempDir := t.TempDir()
	devRoot := filepath.Join(tempDir, "dev")
	dataDisk := filepath.Join(devRoot, "xvdb")
	otherDisk := filepath.Join(devRoot, "xvdc")
	writeTestFile(t, dataDisk, "")
	writeTestFile(t, otherDisk, "")
	for link, target := range map[string]string{
		filepath.Join(devRoot, "disk", "by-uuid", "current-uuid"): "../../xvdb",
		filepath.Join(devRoot, "disk", "by-id", "data-disk-id"):   "../../xvdb",
		filepath.Join(devRoot, "disk", "by-label", "scratch"):     "../../xvdb",
		filepath.Join(devRoot, "disk", "by-uuid", "other-uuid"):   "../../xvdc",
	} {
		if err := os.MkdirAll(filepath.Dir(link), 0o755); err != nil {
			t.Fatalf("create directory for %s: %v", link, err)
		}
		if err := os.Symlink(target, link); err != nil {
			t.Fatalf("create symlink %s: %v", link, err)
		}
	}
	byIDLink := filepath.Join(devRoot, "disk", "by-id", "data-disk-id")
	fstabPath := filepath.Join(tempDir, "fstab")
	writeTestFile(
		t,
		fstabPath,
		"UUID=root / xfs defaults 0 1\n"+
			dataDisk+" /mnt auto defaults,nofail,comment=cloudconfig 0 2\n"+
			otherDisk+" /mnt xfs defaults 0 2\n"+
			byIDLink+" /mnt/by-id xfs defaults 0 2\n"+
			"LABEL=scratch /mnt/by-label xfs defaults 0 2\n"+
			"UUID=CURRENT-UUID /mnt/by-uuid xfs defaults 0 2\n"+
			"UUID=other-uuid /mnt/other xfs defaults 0 2\n"+
			otherDisk+" /mnt/other-path xfs defaults 0 2\n",
	)

	script := `
set -euo pipefail
source "$1"
DEV_ROOT=$2
replace_fstab_mount_entry "$3" /mnt/d0 current-uuid xfs defaults,noatime,nofail "$4" /mnt
`
	output, err := exec.Command(
		"bash",
		"-c",
		script,
		"fstab-device-test",
		helperPath,
		devRoot,
		fstabPath,
		dataDisk,
	).CombinedOutput()
	if err != nil {
		t.Fatalf("replace fstab entry: %v\n%s", err, output)
	}

	contentBytes, err := os.ReadFile(fstabPath)
	if err != nil {
		t.Fatalf("read updated fstab: %v", err)
	}
	content := string(contentBytes)
	expectedEntry := "UUID=current-uuid /mnt/d0 xfs defaults,noatime,nofail 0 2"
	if strings.Count(content, "#/mnt/d0") != 1 ||
		strings.Count(content, expectedEntry) != 1 {
		t.Fatalf("updated fstab does not contain exactly one current entry:\n%s", content)
	}
	if strings.Contains(content, dataDisk+" /mnt ") {
		t.Fatalf("updated fstab retained the cloud-init entry:\n%s", content)
	}
	for _, kept := range []string{
		"UUID=root / xfs defaults 0 1",
		otherDisk + " /mnt xfs defaults 0 2",
		byIDLink + " /mnt/by-id xfs defaults 0 2",
		"LABEL=scratch /mnt/by-label xfs defaults 0 2",
		"UUID=CURRENT-UUID /mnt/by-uuid xfs defaults 0 2",
		"UUID=other-uuid /mnt/other xfs defaults 0 2",
		otherDisk + " /mnt/other-path xfs defaults 0 2",
	} {
		if !strings.Contains(content, kept) {
			t.Fatalf("updated fstab removed a user entry (%q):\n%s", kept, content)
		}
	}
	if !strings.Contains(string(output), "Removing fstab entry '"+dataDisk+" /mnt'") {
		t.Fatalf("removal of the cloud-init entry was not logged:\n%s", output)
	}
}

// Only an entry cloud-init wrote (comment=cloudconfig) is a reason to change cloud-init's
// configuration. The same line without that option is removed too, but someone else wrote it.
func TestReplaceFstabMountEntryReportsCloudInitEntry(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	script := `
set -euo pipefail
source "$1"
DEV_ROOT=$2
replace_fstab_mount_entry "$3" /mnt/d0 current-uuid xfs defaults,noatime,nofail "$4" /mnt
echo "removed_cloud_init_entry=$replace_fstab_mount_entry_removed_cloud_init_entry"
`
	for _, tc := range []struct {
		name     string
		entry    string
		expected string
	}{
		{
			name:     "cloud-init entry",
			entry:    " /mnt auto defaults,nofail,_netdev,comment=cloudconfig 0 2\n",
			expected: "removed_cloud_init_entry=true",
		},
		{
			name:     "cloud-init entry separated by tabs",
			entry:    "\t/mnt\tauto\tdefaults,nofail,comment=cloudconfig\t0\t2\n",
			expected: "removed_cloud_init_entry=true",
		},
		{
			name:     "entry without the cloud-init comment",
			entry:    " /mnt auto defaults,nofail 0 2\n",
			expected: "removed_cloud_init_entry=false",
		},
		{
			name:     "no entry for the device",
			entry:    "",
			expected: "removed_cloud_init_entry=false",
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			tempDir := t.TempDir()
			devRoot := filepath.Join(tempDir, "dev")
			dataDisk := filepath.Join(devRoot, "xvdb")
			writeTestFile(t, dataDisk, "")
			fstabPath := filepath.Join(tempDir, "fstab")
			fstab := "UUID=root / xfs defaults 0 1\n"
			if tc.entry != "" {
				fstab += dataDisk + tc.entry
			}
			writeTestFile(t, fstabPath, fstab)
			output, err := exec.Command(
				"bash",
				"-c",
				script,
				"fstab-cloud-init-test",
				helperPath,
				devRoot,
				fstabPath,
				dataDisk,
			).CombinedOutput()
			if err != nil {
				t.Fatalf("replace fstab entry: %v\n%s", err, output)
			}
			if !strings.Contains(string(output), tc.expected) {
				t.Fatalf("output does not contain %q:\n%s", tc.expected, output)
			}
			content, err := os.ReadFile(fstabPath)
			if err != nil {
				t.Fatalf("read updated fstab: %v", err)
			}
			if strings.Contains(string(content), dataDisk) {
				t.Fatalf("updated fstab retained the entry for the device:\n%s", content)
			}
		})
	}
}

// The drop-in stops cloud-init from writing its ephemeral0 fstab entry again. It must not
// replace a mounts configuration that is already there.
func TestDisableCloudInitEphemeralMount(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	script := `
set -euo pipefail
source "$1"
disable_cloud_init_ephemeral_mount "$2"
`
	const dropinName = "99-yb-no-ephemeral-mount.cfg"
	// Module lists in cloud.cfg name the mounts module; that is not a mounts configuration.
	const cloudCfg = "cloud_init_modules:\n  - mounts\n  - ssh\n"
	for _, tc := range []struct {
		name       string
		files      map[string]string
		wantDropin string
		wantOutput string
	}{
		{
			name: "writes the drop-in",
			files: map[string]string{
				"cloud.cfg":                  cloudCfg,
				"cloud.cfg.d/05_logging.cfg": "x: 1\n",
			},
			wantDropin: "mounts:\n  - [ ephemeral0, null ]\n",
			wantOutput: "so that cloud-init does not mount ephemeral0 again",
		},
		{
			name:       "cloud-init is not installed",
			files:      map[string]string{},
			wantDropin: "",
		},
		{
			name: "mounts configured in cloud.cfg",
			files: map[string]string{
				"cloud.cfg":                  cloudCfg + "mounts:\n  - [ ephemeral0, /scratch ]\n",
				"cloud.cfg.d/05_logging.cfg": "x: 1\n",
			},
			wantDropin: "",
			wantOutput: "cloud.cfg configures mounts",
		},
		{
			name: "mounts configured in a drop-in",
			files: map[string]string{
				"cloud.cfg":               cloudCfg,
				"cloud.cfg.d/50-user.cfg": "mounts:\n  - [ xvdf, /data ]\n",
			},
			wantDropin: "",
			wantOutput: "50-user.cfg configures mounts",
		},
		{
			name: "drop-in already written",
			files: map[string]string{
				"cloud.cfg":                 cloudCfg,
				"cloud.cfg.d/" + dropinName: "mounts:\n  - [ ephemeral0, null ]\n# kept\n",
			},
			wantDropin: "# kept\n",
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			cloudDir := filepath.Join(t.TempDir(), "cloud")
			for name, content := range tc.files {
				writeTestFile(t, filepath.Join(cloudDir, name), content)
			}
			output, err := exec.Command(
				"bash",
				"-c",
				script,
				"cloud-init-dropin-test",
				helperPath,
				cloudDir,
			).CombinedOutput()
			if err != nil {
				t.Fatalf("disable ephemeral mount: %v\n%s", err, output)
			}
			if !strings.Contains(string(output), tc.wantOutput) {
				t.Fatalf("output does not contain %q:\n%s", tc.wantOutput, output)
			}
			dropinPath := filepath.Join(cloudDir, "cloud.cfg.d", dropinName)
			content, err := os.ReadFile(dropinPath)
			if tc.wantDropin == "" {
				if err == nil {
					t.Fatalf("drop-in was written:\n%s", content)
				}
				return
			}
			if err != nil {
				t.Fatalf("read drop-in: %v\n%s", err, output)
			}
			if !strings.HasSuffix(string(content), tc.wantDropin) {
				t.Fatalf("drop-in does not end with %q:\n%s", tc.wantDropin, content)
			}
			info, err := os.Stat(dropinPath)
			if err != nil {
				t.Fatalf("stat drop-in: %v", err)
			}
			if info.Mode().Perm()&0o044 != 0o044 {
				t.Fatalf("drop-in is not world-readable: %v", info.Mode())
			}
			leftovers, err := filepath.Glob(dropinPath + ".*")
			if err != nil || len(leftovers) != 0 {
				t.Fatalf("temporary files left behind: %v (%v)", leftovers, err)
			}
		})
	}
}

// The detection loop uses the marker + UUID pair to recognise a YBA device that a failed run
// left mounted only at /mnt. Only a marker line directly followed by that UUID's entry counts.
func TestFstabYbaMountPathForUUID(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	fstabPath := filepath.Join(t.TempDir(), "fstab")
	writeTestFile(
		t,
		fstabPath,
		"UUID=root / xfs defaults 0 1\n"+
			"/dev/xvdb /mnt auto defaults,nofail,comment=cloudconfig 0 2\n"+
			"#/mnt/d0\n"+
			"UUID=AA-11 /mnt/d0 xfs defaults 0 2\n"+
			"UUID=bb-22 /mnt/user xfs defaults 0 2\n"+
			"#/mnt/d1\n"+
			"# a comment between the marker and the entry\n"+
			"UUID=cc-33 /mnt/d1 xfs defaults 0 2\n",
	)
	script := `
set -uo pipefail
source "$1"
if fstab_yba_mount_path_for_uuid "$2" "$3"; then
  echo "found=$fstab_yba_mount_path_for_uuid_rv"
else
  echo "none"
fi
`
	for uuid, expected := range map[string]string{
		"aa-11": "found=/mnt/d0",
		"AA-11": "found=/mnt/d0",
		"bb-22": "none",
		"cc-33": "none",
		"":      "none",
	} {
		output, err := exec.Command(
			"bash",
			"-c",
			script,
			"fstab-marker-test",
			helperPath,
			fstabPath,
			uuid,
		).CombinedOutput()
		if err != nil {
			t.Fatalf("lookup for %q failed: %v\n%s", uuid, err, output)
		}
		if got := strings.TrimSpace(string(output)); got != expected {
			t.Fatalf("lookup for %q: got %q, want %q", uuid, got, expected)
		}
	}
}

// Active swap is not in the mount table, so the findmnt-based mount point listing does not
// see it. The detection loop relies on this check to keep a swap disk out of mkfs.
func TestDeviceHasActiveSwap(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	script := `
set -uo pipefail
source "$1"
export PATH="$2:$PATH"
if device_has_active_swap /dev/nvme1n1; then
  echo "swap"
else
  echo "no-swap"
fi
`
	for _, tc := range []struct {
		name     string
		lsblk    string
		expected string
	}{
		{name: "whole disk is swap", lsblk: `echo "[SWAP]"`, expected: "swap"},
		{
			name:     "partition is swap",
			lsblk:    `printf '\n/data\n[SWAP]\n'`,
			expected: "swap",
		},
		{name: "unused disk", lsblk: `printf '\n'`, expected: "no-swap"},
		{name: "mounted disk", lsblk: `printf '\n/mnt/d0\n'`, expected: "no-swap"},
		{
			name:     "mount point that only contains the swap label",
			lsblk:    `echo "/mnt/[SWAP]"`,
			expected: "no-swap",
		},
		{name: "lsblk fails", lsblk: `exit 32`, expected: "no-swap"},
	} {
		t.Run(tc.name, func(t *testing.T) {
			binDir := t.TempDir()
			writeTestExecutable(
				t,
				filepath.Join(binDir, "lsblk"),
				"#!/usr/bin/env bash\n"+
					"[[ \"$*\" == \"-nr -o MOUNTPOINT /dev/nvme1n1\" ]] || "+
					"{ echo >&2 \"unexpected lsblk args: $*\"; exit 64; }\n"+
					tc.lsblk+"\n",
			)
			output, err := exec.Command(
				"bash",
				"-c",
				script,
				"swap-test",
				helperPath,
				binDir,
			).CombinedOutput()
			if err != nil {
				t.Fatalf("swap check failed: %v\n%s", err, output)
			}
			if got := strings.TrimSpace(string(output)); got != tc.expected {
				t.Fatalf("got %q, want %q", got, tc.expected)
			}
		})
	}
}

// shellFunction returns the definition of a top-level function in a rendered script.
func shellFunction(t *testing.T, script string, name string) string {
	t.Helper()
	start := strings.Index(script, "\n"+name+"() {\n")
	if start < 0 {
		t.Fatalf("rendered script does not define %s", name)
	}
	end := strings.Index(script[start:], "\n}\n")
	if end < 0 {
		t.Fatalf("rendered script does not close %s", name)
	}
	return script[start : start+end+len("\n}\n")]
}

// Reprovisioning stops only the DB processes, so another process can hold a mount open. A busy
// mount must not fail the run: the YBA paths end up mounted and the duplicate /mnt mount stays
// until the next reboot. A mount under /mnt that is not YBA's still fails it.
func TestUnmountStaleCloudInitMount(t *testing.T) {
	requireGNUUserland(t)
	modulePath := mountEphemeralDrivesModulePath(t)
	module := NewMountEphemeralDrive(filepath.Dir(modulePath))
	rendered, err := module.RenderTemplates(context.Background(), map[string]any{
		"cloud_type":     "aws",
		"device_paths":   "xvdb,xvdc",
		"mount_paths":    "/mnt/d0,/mnt/d1",
		"imdsv2required": "False",
	})
	if err != nil {
		t.Fatalf("render mount script: %v", err)
	}
	script := rendered.RenderedContent("run")
	functions := ""
	for _, name := range []string{
		"list_device_mount_points",
		"is_managed_mount_path",
		"mount_paths_again",
		"unmount_stale_cloud_init_mount",
	} {
		functions += shellFunction(t, script, name)
	}

	// The fakes keep the mount table in $MOUNT_TABLE as "<source> <target>" lines in mount
	// order. umount fails as busy for the targets listed in $BUSY_TARGETS, and mount takes the
	// source of a target from $FSTAB. While /mnt is mounted, the YBA directories under it are
	// those of the data filesystem. Once it is unmounted they are root filesystem directories,
	// which exist only if mkdir created them: it lists them in $ROOT_DIRS, and mount fails for a
	// target that is not there.
	fakes := map[string]string{
		"lsblk": `#!/usr/bin/env bash
[[ "$1 $2 $3" == "-nr -o KNAME" ]] || { echo >&2 "unexpected lsblk args: $*"; exit 64; }
basename "$4"
`,
		"findmnt": `#!/usr/bin/env bash
case "$1 $2 $3 $4" in
  "-rn -o TARGET -S")
    awk -v source="$5" '$1 == source { print $2 }' "$MOUNT_TABLE" ;;
  "-rn -o TARGET -R")
    awk -v top="$5" '$2 == top || index($2, top "/") == 1 { print $2 }' "$MOUNT_TABLE" ;;
  *) echo >&2 "unexpected findmnt args: $*"; exit 64 ;;
esac
`,
		"umount": `#!/usr/bin/env bash
[[ "$1" == "--" ]] || { echo >&2 "unexpected umount args: $*"; exit 64; }
if grep -qxF "$2" "$BUSY_TARGETS"; then
  echo >&2 "umount: $2: target is busy."
  exit 32
fi
awk -v target="$2" '$2 != target' "$MOUNT_TABLE" > "$MOUNT_TABLE.new"
mv "$MOUNT_TABLE.new" "$MOUNT_TABLE"
`,
		"mount": `#!/usr/bin/env bash
[[ "$1" == "--" ]] || { echo >&2 "unexpected mount args: $*"; exit 64; }
if ! grep -q ' /mnt$' "$MOUNT_TABLE" && ! grep -qxF "$2" "$ROOT_DIRS"; then
  echo >&2 "mount: $2: mount point does not exist."
  exit 32
fi
awk -v target="$2" '$2 == target' "$FSTAB" | grep . >> "$MOUNT_TABLE"
`,
		"mkdir": `#!/usr/bin/env bash
[[ "$1 $2" == "-p --" ]] || { echo >&2 "unexpected mkdir args: $*"; exit 64; }
grep -q ' /mnt$' "$MOUNT_TABLE" || echo "$3" >> "$ROOT_DIRS"
`,
	}
	run := `
set -euo pipefail
export PATH="$1:$PATH"
DEV_ROOT=/dev
CLOUD_INIT_EPHEMERAL_MOUNT=/mnt
mounts=(/mnt/d0 /mnt/d1)
source "$2"
unmount_stale_cloud_init_mount /dev/xvdb /mnt/d0
`
	const (
		staleMount = "/dev/xvdb /mnt"
		d0Mount    = "/dev/xvdb /mnt/d0"
		d1Mount    = "/dev/xvdc /mnt/d1"
		userMount  = "/dev/xvdf /mnt/user"
	)
	for _, tc := range []struct {
		name       string
		mountTable []string
		busy       []string
		wantTable  []string
		wantFail   bool
		wantOutput string
	}{
		{
			name:       "nothing busy",
			mountTable: []string{staleMount, d0Mount, d1Mount},
			// /mnt/d0 is the current mount path, which mount_drives mounts afterwards.
			wantTable: []string{d1Mount},
		},
		{
			name:       "current mount path is busy",
			mountTable: []string{staleMount, d0Mount, d1Mount},
			busy:       []string{"/mnt/d0"},
			wantTable:  []string{staleMount, d0Mount, d1Mount},
			wantOutput: "Leaving /dev/xvdb mounted at /mnt: /mnt/d0 is busy.",
		},
		{
			name:       "another mount path is busy",
			mountTable: []string{staleMount, d0Mount, d1Mount},
			busy:       []string{"/mnt/d1"},
			wantTable:  []string{staleMount, d0Mount, d1Mount},
			wantOutput: "Leaving /dev/xvdb mounted at /mnt: /mnt/d1 is busy.",
		},
		{
			name:       "cloud-init mount point is busy",
			mountTable: []string{staleMount, d0Mount, d1Mount},
			busy:       []string{"/mnt"},
			wantTable:  []string{staleMount, d0Mount, d1Mount},
			wantOutput: "Leaving /dev/xvdb mounted at /mnt: it is busy.",
		},
		{
			name:       "non-YBA mount under the cloud-init mount point",
			mountTable: []string{staleMount, d0Mount, userMount},
			wantTable:  []string{staleMount, d0Mount, userMount},
			wantFail:   true,
			wantOutput: "Refusing to unmount /mnt: it has a non-YBA child mount at /mnt/user.",
		},
		{
			name:       "no cloud-init mount",
			mountTable: []string{d0Mount, d1Mount},
			busy:       []string{"/mnt/d0", "/mnt/d1"},
			wantTable:  []string{d0Mount, d1Mount},
		},
	} {
		t.Run(tc.name, func(t *testing.T) {
			root := t.TempDir()
			binDir := filepath.Join(root, "bin")
			for name, content := range fakes {
				writeTestExecutable(t, filepath.Join(binDir, name), content)
			}
			functionsPath := filepath.Join(root, "functions.sh")
			writeTestFile(t, functionsPath, functions)
			mountTablePath := filepath.Join(root, "mount-table")
			writeTestFile(t, mountTablePath, strings.Join(tc.mountTable, "\n")+"\n")
			busyPath := filepath.Join(root, "busy")
			writeTestFile(t, busyPath, strings.Join(tc.busy, "\n")+"\n")
			fstabPath := filepath.Join(root, "fstab")
			writeTestFile(t, fstabPath, strings.Join(tc.mountTable, "\n")+"\n")

			rootDirsPath := filepath.Join(root, "root-dirs")
			writeTestFile(t, rootDirsPath, "")

			cmd := exec.Command("bash", "-c", run, "unmount-test", binDir, functionsPath)
			cmd.Env = append(
				os.Environ(),
				"MOUNT_TABLE="+mountTablePath,
				"BUSY_TARGETS="+busyPath,
				"FSTAB="+fstabPath,
				"ROOT_DIRS="+rootDirsPath,
			)
			output, err := cmd.CombinedOutput()
			if tc.wantFail && err == nil {
				t.Fatalf("expected a failure:\n%s", output)
			}
			if !tc.wantFail && err != nil {
				t.Fatalf("unexpected failure: %v\n%s", err, output)
			}
			if !strings.Contains(string(output), tc.wantOutput) {
				t.Fatalf("output does not contain %q:\n%s", tc.wantOutput, output)
			}
			tableBytes, err := os.ReadFile(mountTablePath)
			if err != nil {
				t.Fatalf("read mount table: %v", err)
			}
			got := strings.Fields(strings.ReplaceAll(string(tableBytes), " ", "@"))
			want := strings.Fields(strings.ReplaceAll(strings.Join(tc.wantTable, "\n"), " ", "@"))
			sort.Strings(got)
			sort.Strings(want)
			if strings.Join(got, "\n") != strings.Join(want, "\n") {
				t.Fatalf("mount table is %v, want %v\n%s", got, want, output)
			}
		})
	}
}

func TestValidateMountPathsRejectsUnsafeTargets(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	tests := []struct {
		name          string
		mountPath     string
		fstab         string
		expectedError string
	}{
		{
			name:          "protected root",
			mountPath:     "/",
			fstab:         "UUID=root / xfs defaults 0 1\n",
			expectedError: "Refusing protected mount path",
		},
		{
			name:          "shell expression",
			mountPath:     "/mnt/d0;$(touch /tmp/unsafe)",
			fstab:         "",
			expectedError: "Unsafe mount path",
		},
		{
			name:          "non-YBA fstab owner",
			mountPath:     "/data",
			fstab:         "UUID=external /data xfs defaults 0 2\n",
			expectedError: "Refusing to replace a non-YBA fstab entry",
		},
		{
			name:          "system descendant",
			mountPath:     "/home/yugabyte",
			fstab:         "",
			expectedError: "outside the approved /data and /mnt roots",
		},
	}
	for _, test := range tests {
		t.Run(test.name, func(t *testing.T) {
			fstabPath := filepath.Join(t.TempDir(), "fstab")
			writeTestFile(t, fstabPath, test.fstab)
			script := `
set -euo pipefail
source "$1"
mounts=("$2")
FSTAB_PATH=$3
validate_mount_paths
`
			output, err := exec.Command(
				"bash",
				"-c",
				script,
				"mount-path-test",
				helperPath,
				test.mountPath,
				fstabPath,
			).CombinedOutput()
			if err == nil {
				t.Fatalf("unsafe mount path %q was accepted", test.mountPath)
			}
			if !strings.Contains(string(output), test.expectedError) {
				t.Fatalf("unexpected validation error: %v\n%s", err, output)
			}
		})
	}
}

func TestValidateMountPathsRejectsOverlappingTargets(t *testing.T) {
	requireGNUUserland(t)
	helperPath := filepath.Join(
		mountEphemeralDrivesModulePath(t),
		"templates",
		"azure_disk_utils.sh.j2",
	)
	fstabPath := filepath.Join(t.TempDir(), "fstab")
	writeTestFile(t, fstabPath, "")
	script := `
set -euo pipefail
source "$1"
mounts=("/mnt/data" "/mnt/data/logs")
FSTAB_PATH=$2
validate_mount_paths
`
	output, err := exec.Command(
		"bash",
		"-c",
		script,
		"overlapping-mount-test",
		helperPath,
		fstabPath,
	).CombinedOutput()
	if err == nil {
		t.Fatal("overlapping mount paths were accepted")
	}
	if !strings.Contains(string(output), "Overlapping mount paths are not allowed") {
		t.Fatalf("unexpected validation error: %v\n%s", err, output)
	}
}

func TestAzureLUNMismatchMessageIncludesLUN(t *testing.T) {
	root := t.TempDir()
	output, stderr, err := runAzureDiskResolver(
		t,
		filepath.Join(root, "dev"),
		filepath.Join(root, "sys", "class", "nvme"),
		filepath.Join(root, "sys", "class", "block"),
		filepath.Join(
			mountEphemeralDrivesModulePath(t),
			"templates",
			"azure_disk_utils.sh.j2",
		),
		"7",
	)
	if err == nil {
		t.Fatal("resolver unexpectedly found Azure LUN 7")
	}
	if !strings.Contains(stderr, "LUN 7") {
		t.Fatalf(
			"resolver output does not identify the missing LUN: stdout: %s, stderr: %s",
			output,
			stderr,
		)
	}
}

// ociDisk is a disk and its lsblk -nr -o NAME,MOUNTPOINT output. signature is what blkid -p
// prints for it; a disk without one is blank. uuid is its filesystem UUID. blkidError makes blkid
// fail to open the disk, and lsblkFails makes lsblk fail on it. address is its SCSI
// host:channel:target:lun, if any.
type ociDisk struct {
	name       string
	address    string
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

func (disk ociDisk) at(address string) ociDisk {
	disk.address = address
	return disk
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
	sysClassBlock := filepath.Join(root, "sys", "class", "block")
	diskList := "sr0 rom\n"
	for _, disk := range disks {
		if disk.address != "" {
			device := filepath.Join(root, "sys", "devices", disk.address)
			for _, dir := range []string{device, filepath.Join(sysClassBlock, disk.name)} {
				if err := os.MkdirAll(dir, 0o755); err != nil {
					t.Fatalf("create %s: %v", dir, err)
				}
			}
			link := filepath.Join(sysClassBlock, disk.name, "device")
			if err := os.Symlink(device, link); err != nil {
				t.Fatalf("link %s: %v", link, err)
			}
		}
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
SYS_CLASS_BLOCK=$5
source "$1"
get_oci_drives
printf '%s\n' "$get_oci_drives_rv"
`
	cmd := exec.Command(
		"bash", "-c", script, "oci-disk-test", helperPath, requested, mountPaths, fstabPath,
		sysClassBlock)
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
		{
			name: "device paths, boot volume is sdb",
			disks: []ociDisk{
				ociDataDisk("sda").at("0:0:0:3"),
				ociBootDisk("sdb").at("0:0:0:1"),
				ociDataDisk("sdc").at("0:0:0:2"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sdc sda",
		},
		{
			name: "device paths, data volumes swapped",
			disks: []ociDisk{
				ociBootDisk("sda").at("2:0:0:1"),
				ociDataDisk("sdb").at("2:0:0:3"),
				ociDataDisk("sdc").at("2:0:0:2"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sdc sdb",
		},
		{
			name: "fstab is followed over device paths",
			disks: []ociDisk{
				ociBootDisk("sda").at("0:0:0:1"),
				ociDisk{name: "sdb", tree: "sdb \n", uuid: "uuid-1"}.at("0:0:0:2"),
				ociDisk{name: "sdc", tree: "sdc \n", uuid: "uuid-0"}.at("0:0:0:3"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      ociFstab("uuid-0", "uuid-1"),
			want:       "sdc sdb",
		},
		{
			name: "fstab covers every volume, lsblk fails on the boot volume",
			disks: []ociDisk{
				ociDisk{name: "sda", tree: "sda \n", lsblkFails: true}.at("0:0:0:1"),
				ociDisk{name: "sdb", tree: "sdb \n", uuid: "uuid-0"}.at("0:0:0:2"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			fstab:      ociFstab("uuid-0"),
			want:       "sdb",
		},
		{
			name: "device path for the one volume without an fstab entry",
			disks: []ociDisk{
				ociDataDisk("sda").at("0:0:0:3"),
				ociBootDisk("sdb").at("0:0:0:1"),
				ociDisk{name: "sdc", tree: "sdc \n", uuid: "uuid-0"}.at("0:0:0:2"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			fstab:      ociFstab("uuid-0", ""),
			want:       "sdc sda",
		},
		{
			// OCI puts each on its own target, at the boot volume's LUN.
			name: "volumes attached without device paths",
			disks: []ociDisk{
				ociDataDisk("sda").at("0:0:2:1"),
				ociBootDisk("sdb").at("0:0:0:1"),
				ociDataDisk("sdc").at("0:0:1:1"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sda sdc",
		},
		{
			// Using sdc for sdb by its device path would leave sdc's own name on the same disk.
			name: "only some volumes have device paths",
			disks: []ociDisk{
				ociBootDisk("sda").at("0:0:0:1"),
				ociDataDisk("sdb").at("0:0:1:1"),
				ociDataDisk("sdc").at("0:0:0:2"),
			},
			requested:  "sdb sdc",
			mountPaths: "/mnt/d0 /mnt/d1",
			want:       "sdb sdc",
		},
		{
			name: "disk at the same LUN on another SCSI host",
			disks: []ociDisk{
				ociBootDisk("sda").at("0:0:0:1"),
				ociDataDisk("sdb").at("0:0:1:1"),
				ociDataDisk("sdc").at("3:0:0:2"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
		},
		{
			name: "boot volume is not at the device path address",
			disks: []ociDisk{
				ociBootDisk("sda").at("0:0:0:0"),
				ociDataDisk("sdb").at("0:0:0:1"),
				ociDataDisk("sdc").at("0:0:0:2"),
			},
			requested:  "sdb",
			mountPaths: "/mnt/d0",
			want:       "sdb",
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
		{
			// Falling back to the kernel names could swap the volumes.
			name: "lsblk fails on the boot volume",
			disks: []ociDisk{
				ociDisk{name: "sda", tree: "sda \n", lsblkFails: true}.at("0:0:0:1"),
				ociDataDisk("sdb").at("0:0:0:3"),
				ociDataDisk("sdc").at("0:0:0:2"),
			},
			requested: "sdb sdc",
			wantError: "Cannot tell whether disk sda is the boot volume",
		},
		{
			name: "disk attached with the device path has partitions",
			disks: []ociDisk{
				ociBootDisk("sda").at("0:0:0:1"),
				ociDataDisk("sdb").at("0:0:0:3"),
				ociDisk{name: "sdc", tree: "sdc \nsdc1 \n"}.at("0:0:0:2"),
			},
			requested: "sdb",
			wantError: "Requested disk sdc has partitions or holders. Refusing to format it.",
		},
		{
			name: "disk attached with the device path holds another mount path's filesystem",
			disks: []ociDisk{
				ociBootDisk("sda").at("0:0:0:1"),
				ociDataDisk("sdb").at("0:0:0:3"),
				ociDisk{name: "sdc", tree: "sdc \n", uuid: "uuid-1"}.at("0:0:0:2"),
			},
			requested: "sdb sdc",
			fstab:     ociFstab("", "uuid-1"),
			wantError: "Requested disk sdc holds the filesystem",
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
		`if [[ $CLOUD_TYPE == "azu" || $CLOUD_TYPE == "oci" ]]; then`,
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
