package checks

import (
	"os"
	"path/filepath"
	"syscall"
	"testing"
	"time"

	"github.com/spf13/viper"
)

func TestDevRandomMayBlock(t *testing.T) {
	cases := map[string]bool{
		"3.10.0-1160.el7.x86_64":   true,
		"4.18.0-553.el8_10.x86_64": true,
		"5.4.0-216-generic":        true,
		"5.6.0":                    false,
		"5.14.0-570.el9_6.x86_64":  false,
		"6.8.0-1021-aws":           false,
	}
	for release, want := range cases {
		got, err := devRandomMayBlock(release)
		if err != nil || got != want {
			t.Errorf("devRandomMayBlock(%q) = %v, %v; want %v", release, got, err, want)
		}
	}
	if _, err := devRandomMayBlock("unknown"); err == nil {
		t.Error("devRandomMayBlock(\"unknown\") did not fail")
	}
}

// fipsKernelFixture points the check at a fake kernel release and /dev/random.
func fipsKernelFixture(t *testing.T, release string, devRandom string) {
	t.Helper()
	savedRelease, savedDev, savedTimeout := kernelReleasePath, devRandomPath, devRandomTimeout
	t.Cleanup(func() {
		kernelReleasePath, devRandomPath, devRandomTimeout = savedRelease, savedDev, savedTimeout
		viper.Reset()
	})
	kernelReleasePath = filepath.Join(t.TempDir(), "osrelease")
	if err := os.WriteFile(kernelReleasePath, []byte(release+"\n"), 0644); err != nil {
		t.Fatal(err)
	}
	devRandomPath = devRandom
	devRandomTimeout = 200 * time.Millisecond
}

// blockingDevice is a FIFO with no writer: opening it blocks, as /dev/random does with an empty
// pool.
func blockingDevice(t *testing.T) string {
	path := filepath.Join(t.TempDir(), "fifo")
	if err := syscall.Mkfifo(path, 0600); err != nil {
		t.Fatal(err)
	}
	return path
}

func fullDevice(t *testing.T) string {
	path := filepath.Join(t.TempDir(), "random")
	if err := os.WriteFile(path, make([]byte, devRandomProbeBytes), 0644); err != nil {
		t.Fatal(err)
	}
	return path
}

func TestFipsKernel(t *testing.T) {
	cases := []struct {
		name, release string
		fips, blocks  bool
		want          Status
	}{
		{"FIPS off", "4.18.0-553.el8_10.x86_64", false, true, StatusPassed},
		{"old kernel, no entropy daemon", "4.18.0-553.el8_10.x86_64", true, true, StatusCritical},
		{"old kernel, entropy daemon", "4.18.0-553.el8_10.x86_64", true, false, StatusPassed},
		{"new kernel", "5.14.0-570.el9_6.x86_64", true, true, StatusPassed},
	}
	for _, c := range cases {
		t.Run(c.name, func(t *testing.T) {
			dev := fullDevice(t)
			if c.blocks {
				dev = blockingDevice(t)
			}
			fipsKernelFixture(t, c.release, dev)
			viper.Set("fips.enabled", c.fips)
			if res := FipsKernel.Execute(); res.Status != c.want {
				t.Fatalf("Execute() = %v, want %v", res, c.want)
			}
		})
	}
	if FipsKernel.SkipAllowed() {
		t.Fatal("fips-kernel must not be skippable")
	}
}
