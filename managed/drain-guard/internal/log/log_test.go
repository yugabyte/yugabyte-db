// Copyright (c) YugabyteDB, Inc.

package log

import "testing"

// The server calls UpdateLogger before anything has logged, so it must not need Logger()
// to have run first.
func TestUpdateLoggerBeforeLogger(t *testing.T) {
	mutex.Lock()
	logger = nil
	mutex.Unlock()
	t.Cleanup(ResetLogger)

	if l := UpdateLogger("universe", "u1"); l == nil {
		t.Fatal("UpdateLogger returned nil")
	}
	if Logger() == nil {
		t.Fatal("Logger returned nil")
	}
}
