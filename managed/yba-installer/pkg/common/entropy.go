package common

import (
	"fmt"
	"os"
	"path/filepath"
)

// BouncyCastle FIPS runs on its Java code in every JVM yba-ctl starts or configures: its native
// random source reads RDSEED, which fails on hosts where RDSEED is exhausted. The Java code seeds
// from SecureRandom.getInstanceStrong(), whose default /dev/random blocks while the entropy pool is
// low on kernels before 5.6. Outside FIPS mode the JVMs read /dev/urandom instead; FIPS mode keeps
// /dev/random, and the fips-kernel preflight check refuses the kernels where it blocks. The
// platform makes the same choice in EntropySourceConfig.
const BCNativeJavaOnlyFlag = "-Dorg.bouncycastle.native.cpu_variant=java"

// NonBlockingEntropySecurity is a java.security override for -Djava.security.properties.
const NonBlockingEntropySecurity = "securerandom.strongAlgorithms=NativePRNGNonBlocking:SUN\n"

// bcEntropyJavaFlags returns the JVM flags for the entropy source above. Outside FIPS mode it
// writes the java.security override into dir.
func bcEntropyJavaFlags(dir string, fipsEnabled bool) ([]string, error) {
	flags := []string{BCNativeJavaOnlyFlag}
	if fipsEnabled {
		return flags, nil
	}
	path := filepath.Join(dir, "entropy.security")
	if err := os.WriteFile(path, []byte(NonBlockingEntropySecurity), 0644); err != nil {
		return nil, fmt.Errorf("write %s: %w", path, err)
	}
	return append(flags, "-Djava.security.properties="+path), nil
}
