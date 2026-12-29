/*
 * Copyright (c) YugabyteDB, Inc.
 */

package cmd

import (
	"testing"

	"github.com/sirupsen/logrus"
)

// initConfig runs before every command, so it must not exit on the default home config path.
func TestInitConfigDefaultHomeDoesNotExit(t *testing.T) {
	t.Setenv("HOME", t.TempDir())
	oldFile, oldDir := cfgFile, cfgDirectory
	cfgFile, cfgDirectory = "", ""
	exit := logrus.StandardLogger().ExitFunc
	t.Cleanup(func() {
		cfgFile, cfgDirectory = oldFile, oldDir
		logrus.StandardLogger().ExitFunc = exit
	})
	exited := false
	logrus.StandardLogger().ExitFunc = func(int) { exited = true }

	initConfig()

	if exited {
		t.Fatal("initConfig exited with a valid home directory")
	}
}
