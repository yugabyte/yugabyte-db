// Copyright (c) YugabyteDB, Inc.

package common

import "testing"

func TestIsSupportedPython(t *testing.T) {
	tests := []struct {
		major, minor int
		want         bool
	}{
		{3, 9, false},
		{3, 10, true},
		{3, 14, true},
		{3, 15, true},
		{3, 16, false},
		{2, 7, false},
	}
	for _, tc := range tests {
		if got := isSupportedPython(tc.major, tc.minor); got != tc.want {
			t.Errorf("isSupportedPython(%d, %d) = %v, want %v", tc.major, tc.minor, got, tc.want)
		}
	}
}

func TestPythonBinaryNamesIncludeSupportedVersions(t *testing.T) {
	have := map[string]bool{}
	for _, name := range pythonBinaryNames {
		have[name] = true
	}
	for _, name := range []string{"python3.10", "python3.14", "python3.15", "python3"} {
		if !have[name] {
			t.Errorf("pythonBinaryNames is missing %s", name)
		}
	}
}
