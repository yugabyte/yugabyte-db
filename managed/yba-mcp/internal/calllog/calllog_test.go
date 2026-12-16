/*
 * Copyright (c) YugabyteDB, Inc.
 */

package calllog

import (
	"os"
	"path/filepath"
	"testing"
	"time"
)

func TestRotationKeepsFiveFiles(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "logs")
	l := New(filepath.Join(dir, "calls.log"))
	l.MaxSize = 300
	for i := 0; i < 100; i++ {
		if err := l.Write(Entry{Time: time.Unix(0, 0), Tool: "yba_run_read"}); err != nil {
			t.Fatal(err)
		}
	}
	names, err := filepath.Glob(filepath.Join(dir, "*"))
	if err != nil {
		t.Fatal(err)
	}
	want := map[string]bool{"calls.log": true, "calls.log.1": true, "calls.log.2": true,
		"calls.log.3": true, "calls.log.4": true}
	if len(names) != len(want) {
		t.Fatalf("want 5 files, got %v", names)
	}
	for _, n := range names {
		if !want[filepath.Base(n)] {
			t.Errorf("unexpected file %s", n)
		}
		fi, err := os.Stat(n)
		if err != nil {
			t.Fatal(err)
		}
		if fi.Size() > l.MaxSize {
			t.Errorf("%s is %d bytes, over %d", n, fi.Size(), l.MaxSize)
		}
		if fi.Mode().Perm() != 0o600 {
			t.Errorf("%s has mode %v", n, fi.Mode().Perm())
		}
	}
	if fi, err := os.Stat(dir); err != nil {
		t.Errorf("log dir: %v", err)
	} else if fi.Mode().Perm() != 0o700 {
		t.Errorf("log dir has mode %v", fi.Mode().Perm())
	}
}
