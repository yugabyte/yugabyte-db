package common

import (
	"os"
	"path/filepath"
	"reflect"
	"testing"
)

func TestBCEntropyJavaFlags(t *testing.T) {
	dir := t.TempDir()
	flags, err := bcEntropyJavaFlags(dir, true)
	if err != nil || !reflect.DeepEqual(flags, []string{BCNativeJavaOnlyFlag}) {
		t.Fatalf("FIPS flags = %v, %v", flags, err)
	}
	if _, err := os.Stat(filepath.Join(dir, "entropy.security")); !os.IsNotExist(err) {
		t.Fatalf("FIPS mode wrote the java.security override: %v", err)
	}

	flags, err = bcEntropyJavaFlags(dir, false)
	path := filepath.Join(dir, "entropy.security")
	want := []string{BCNativeJavaOnlyFlag, "-Djava.security.properties=" + path}
	if err != nil || !reflect.DeepEqual(flags, want) {
		t.Fatalf("non-FIPS flags = %v, %v; want %v", flags, err, want)
	}
	if data, err := os.ReadFile(path); err != nil || string(data) != NonBlockingEntropySecurity {
		t.Fatalf("override = %q, %v", data, err)
	}
}
