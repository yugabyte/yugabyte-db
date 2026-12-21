package checks

import (
	"fmt"
	"io"
	"os"
	"regexp"
	"strconv"
	"strings"
	"time"

	"github.com/spf13/viper"
)

// FipsKernel refuses FIPS mode where /dev/random cannot keep up. In FIPS mode the BouncyCastle
// FIPS module seeds from /dev/random (see common.BCNativeJavaOnlyFlag), which on kernels before 5.6
// blocks while the entropy pool is low, stalling the platform and keytool, unless something such
// as rngd refills it. The platform refuses to start there too (EntropySourceConfig), so this
// cannot be skipped.
var FipsKernel = &fipsKernelCheck{"fips-kernel", false}

// Test seams.
var (
	kernelReleasePath = "/proc/sys/kernel/osrelease"
	devRandomPath     = "/dev/random"
	devRandomTimeout  = 5 * time.Second
)

// devRandomProbeBytes is twice the 4096-bit pool of kernels before 5.6, so the read only completes
// in time if something refills the pool. The platform's startup check reads the same amount.
const devRandomProbeBytes = 1024

var kernelVersionRe = regexp.MustCompile(`^(\d+)\.(\d+)`)

type fipsKernelCheck struct {
	name        string
	skipAllowed bool
}

func (f fipsKernelCheck) Name() string {
	return f.name
}

func (f fipsKernelCheck) SkipAllowed() bool {
	return f.skipAllowed
}

func (f fipsKernelCheck) Execute() Result {
	res := Result{Check: f.name, Status: StatusPassed}
	if !viper.GetBool("fips.enabled") {
		return res
	}
	data, err := os.ReadFile(kernelReleasePath)
	if err != nil {
		res.Status = StatusCritical
		res.Error = fmt.Errorf("read the kernel version from %s: %w", kernelReleasePath, err)
		return res
	}
	release := strings.TrimSpace(string(data))
	mayBlock, err := devRandomMayBlock(release)
	if err != nil {
		res.Status = StatusCritical
		res.Error = err
		return res
	}
	if mayBlock && !devRandomKeepsUp(devRandomPath, devRandomProbeBytes, devRandomTimeout) {
		res.Status = StatusCritical
		res.Error = fmt.Errorf("FIPS mode on Linux kernel %s needs an entropy daemon such as rngd "+
			"(rng-tools) or haveged, or kernel 5.6 or later: %s, which seeds the FIPS module, did "+
			"not return %d bytes within %s", release, devRandomPath, devRandomProbeBytes,
			devRandomTimeout)
	}
	return res
}

// devRandomMayBlock reports whether a kernel release is before 5.6.
func devRandomMayBlock(release string) (bool, error) {
	m := kernelVersionRe.FindStringSubmatch(release)
	if m == nil {
		return false, fmt.Errorf("cannot parse the kernel version %q", release)
	}
	major, _ := strconv.Atoi(m[1])
	minor, _ := strconv.Atoi(m[2])
	return major < 5 || (major == 5 && minor < 6), nil
}

// devRandomKeepsUp reports whether the device returns n bytes before the timeout. A read that
// never completes leaves its goroutine blocked; yba-ctl exits soon after preflight.
func devRandomKeepsUp(path string, n int, timeout time.Duration) bool {
	done := make(chan bool, 1)
	go func() {
		f, err := os.Open(path)
		if err != nil {
			done <- false
			return
		}
		defer f.Close()
		_, err = io.ReadFull(f, make([]byte, n))
		done <- err == nil
	}()
	select {
	case ok := <-done:
		return ok
	case <-time.After(timeout):
		return false
	}
}
