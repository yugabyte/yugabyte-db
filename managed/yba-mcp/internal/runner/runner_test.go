/*
 * Copyright (c) YugabyteDB, Inc.
 */

package runner

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// fakeCLI writes a shell script that stands in for the yba binary.
func fakeCLI(t *testing.T, body string) string {
	t.Helper()
	p := filepath.Join(t.TempDir(), "yba")
	if err := os.WriteFile(p, []byte("#!/bin/sh\n"+body+"\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	return p
}

func TestCleanEnvAndArgs(t *testing.T) {
	t.Setenv("YBA_HOST", "http://wrong")
	t.Setenv("YBA_APITOKEN", "leak")
	t.Setenv("OTHER_SECRET", "leak")
	t.Setenv("AWS_SECRET_ACCESS_KEY", "inherited")
	t.Setenv("YBA_MCP_AWS_SECRET_ACCESS_KEY", "by-reference")
	t.Setenv("YBA_MCP_OTHER", "leak")
	t.Setenv("GODEBUG", "fips140=on")
	// Only names this test sets are checked, so other vars in the shell do not change the
	// output.
	cli := fakeCLI(t, `echo "args=$*"; env | grep -E '^(YBA_|OTHER_|AWS_SECRET_ACCESS_KEY=|HOME=)' `+
		`| sort; test -n "$PATH" || echo no-path; echo "GODEBUG=$GODEBUG"
echo err >&2; exit 3`)
	r := New(cli, true, 5*time.Second, 1024, 2)
	res, err := r.Run(context.Background(), "/h", []string{"universe", "list", "--name=a b"})
	if err != nil {
		t.Fatal(err)
	}
	if res.ExitCode != 3 || strings.TrimSpace(res.Stderr) != "err" {
		t.Errorf("exit %d stderr %q", res.ExitCode, res.Stderr)
	}
	// A read gets no secret, and the server's HOME wins over the parent's.
	want := "args=universe list --name=a b\nHOME=/h\nYBA_FF_PREVIEW=true\nGODEBUG=fips140=on\n"
	if res.Stdout != want {
		t.Errorf("read stdout %q, want %q", res.Stdout, want)
	}
	// A write gets YBA_MCP_AWS_SECRET_ACCESS_KEY as AWS_SECRET_ACCESS_KEY, never the
	// inherited one, and no YBA_MCP_ var outside the secret list.
	res, err = r.RunWrite(context.Background(), "/h", []string{"storage-config", "s3", "create"})
	if err != nil {
		t.Fatal(err)
	}
	want = "args=storage-config s3 create\nAWS_SECRET_ACCESS_KEY=by-reference\nHOME=/h\n" +
		"YBA_FF_PREVIEW=true\nGODEBUG=fips140=on\n"
	if res.Stdout != want {
		t.Errorf("write stdout %q, want %q", res.Stdout, want)
	}
	// A write whose CLI code reads no secret gets none.
	res, err = r.RunWrite(context.Background(), "/h", []string{"universe", "create"})
	if err != nil {
		t.Fatal(err)
	}
	want = "args=universe create\nHOME=/h\nYBA_FF_PREVIEW=true\nGODEBUG=fips140=on\n"
	if res.Stdout != want {
		t.Errorf("universe create stdout %q, want %q", res.Stdout, want)
	}
}

func TestOutputCapAndTimeout(t *testing.T) {
	r := New(fakeCLI(t, `head -c 5000 /dev/zero`), false, 5*time.Second, 100, 1)
	res, err := r.Run(context.Background(), "", nil)
	if err != nil || !res.Over || len(res.Stdout) != 100 {
		t.Fatalf("cap: over=%t len=%d err=%v", res.Over, len(res.Stdout), err)
	}
	r = New(fakeCLI(t, `sleep 5`), false, 200*time.Millisecond, 100, 1)
	if _, err := r.Run(context.Background(), "", nil); err == nil ||
		!strings.Contains(err.Error(), "timed out") {
		t.Fatalf("timeout: %v", err)
	}
	// A cancel by the caller is reported as a cancel, not as a CLI exit or a timeout.
	ctx, cancel := context.WithTimeout(context.Background(), 200*time.Millisecond)
	defer cancel()
	r = New(fakeCLI(t, `sleep 5`), false, 5*time.Second, 100, 1)
	if _, err := r.Run(ctx, "", nil); !errors.Is(err, context.DeadlineExceeded) ||
		strings.Contains(err.Error(), "timed out after") {
		t.Fatalf("caller cancel: %v", err)
	}
}

// The timeout counts the wait for a free slot, so a queued call cannot outlast it.
func TestChildHoldsOutput(t *testing.T) {
	// The CLI exits 0 at once, but its child keeps stdout open past WaitDelay.
	r := New(fakeCLI(t, `echo ok; sleep 5 &`), false, 10*time.Second, 100, 1)
	res, err := r.Run(context.Background(), "", nil)
	if err != nil || res.ExitCode != 0 || res.Stdout != "ok\n" {
		t.Fatalf("exit %d stdout %q err %v", res.ExitCode, res.Stdout, err)
	}
}

func TestTimeoutCoversSlotWait(t *testing.T) {
	r := New(fakeCLI(t, `sleep 2`), false, 300*time.Millisecond, 100, 1)
	r.sem <- struct{}{} // another call holds the only slot
	defer func() { <-r.sem }()
	start := time.Now()
	_, err := r.Run(context.Background(), "", nil)
	if err == nil || !strings.Contains(err.Error(), "timed out") ||
		time.Since(start) > time.Second {
		t.Fatalf("slot wait: %v after %s", err, time.Since(start))
	}
}

func TestStdinIsNull(t *testing.T) {
	r := New(fakeCLI(t, `read x && echo "got $x" || echo eof`), false, 2*time.Second, 100, 1)
	res, err := r.Run(context.Background(), "", nil)
	if err != nil || strings.TrimSpace(res.Stdout) != "eof" {
		t.Fatalf("stdin: %q %v", res.Stdout, err)
	}
}

func TestStripANSI(t *testing.T) {
	if got := StripANSI("\x1b[31mError\x1b[0m: x"); got != "Error: x" {
		t.Errorf("got %q", got)
	}
}
