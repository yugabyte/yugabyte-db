/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"bytes"
	"errors"
	"strings"
	"testing"

	"github.com/sirupsen/logrus"
	"github.com/spf13/viper"
	easy "github.com/t-tomalak/logrus-easy-formatter"
)

// captureFatal runs fn with the standard logger writing to a buffer and exits captured.
func captureFatal(t *testing.T, f logrus.Formatter, reportCaller bool, fn func()) (string, int) {
	t.Helper()
	l := logrus.StandardLogger()
	out, fm, rc, exit := l.Out, l.Formatter, l.ReportCaller, l.ExitFunc
	t.Cleanup(func() {
		l.SetOutput(out)
		l.SetFormatter(fm)
		l.SetReportCaller(rc)
		l.ExitFunc = exit
		viper.Set("disable-color", nil)
	})
	viper.Set("disable-color", true)
	var buf bytes.Buffer
	code := -1
	l.SetOutput(&buf)
	l.SetFormatter(f)
	l.SetReportCaller(reportCaller)
	l.ExitFunc = func(c int) { code = c }
	fn()
	return buf.String(), code
}

func TestFatalEndsTheLineOnce(t *testing.T) {
	cli := &easy.Formatter{LogFormat: "%msg%"}
	tests := []struct {
		name string
		fn   func()
	}{
		{name: "Fatal", fn: func() { Fatal("boom") }},
		{name: "Fatal with newlines", fn: func() { Fatal("boom\n\n") }},
		{name: "FatalErr", fn: func() { FatalErr(errors.New("boom\n")) }},
	}
	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			out, code := captureFatal(t, cli, false, tt.fn)
			if out != "boom\n" || code != 1 {
				t.Fatalf("output %q, exit %d; want %q, exit 1", out, code, "boom\n")
			}
		})
	}
}

func TestFatalDebugQuotesNoNewlineAndNamesTheSite(t *testing.T) {
	out, code := captureFatal(t, &logrus.TextFormatter{DisableColors: true}, true,
		func() { Fatal("boom\n") })
	if code != 1 {
		t.Fatalf("exit %d, want 1", code)
	}
	if !strings.Contains(out, "msg=boom ") {
		t.Fatalf("output %q, want msg=boom with no newline", out)
	}
	if !strings.Contains(out, "site=\"fatal_test.go:") {
		t.Fatalf("output %q, want the site of the Fatal call", out)
	}
}
