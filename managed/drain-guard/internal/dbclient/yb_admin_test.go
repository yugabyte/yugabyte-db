// Copyright (c) YugabyteDB, Inc.

package dbclient

import (
	"context"
	"errors"
	"io/fs"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"
)

// fakeYBAdmin writes a script standing in for yb-admin that records its arguments.
func fakeYBAdmin(t *testing.T, stdout, stderr string, exitCode int) (*YBAdmin, string) {
	t.Helper()
	dir := t.TempDir()
	argsFile := filepath.Join(dir, "args")
	script := "#!/bin/sh\nprintf '%s\\n' \"$@\" > " + argsFile +
		"\ncat <<'EOF'\n" + stdout + "\nEOF\ncat >&2 <<'EOF'\n" + stderr + "\nEOF\nexit " +
		string(rune('0'+exitCode)) + "\n"
	path := filepath.Join(dir, "yb-admin")
	if err := os.WriteFile(path, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}
	return &YBAdmin{
		Path:            path,
		MasterAddresses: "m0:7100,m1:7100",
		CertsDir:        "/opt/certs/yb",
	}, argsFile
}

func TestAreNodesSafeToTakeDown(t *testing.T) {
	c, argsFile := fakeYBAdmin(t, "Successfully checked", "", 0)
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()

	safe, _, err := c.AreNodesSafeToTakeDown(ctx, []string{"aaaa"}, 1000)
	if err != nil || !safe {
		t.Fatalf("safe=%v err=%v", safe, err)
	}
	args, _ := os.ReadFile(argsFile)
	got := strings.Fields(string(args))
	if got[0] != "--master_addresses=m0:7100,m1:7100" ||
		got[1] != "--certs_dir_name=/opt/certs/yb" ||
		!strings.HasPrefix(got[2], "--timeout_ms=") ||
		strings.Join(got[3:], " ") != "are_nodes_safe_to_take_down aaaa 1000" {
		t.Fatalf("args = %q", got)
	}

	c, _ = fakeYBAdmin(t, "",
		"W1021 12:00:00.000000 1 client.cc:1] retrying\n"+
			"Error running are_nodes_safe_to_take_down: Illegal state: 2 tablets would be under-replicated", 1)
	safe, detail, err := c.AreNodesSafeToTakeDown(ctx, []string{"aaaa"}, 1000)
	if err != nil || safe ||
		detail != "Error running are_nodes_safe_to_take_down: Illegal state: 2 tablets would be under-replicated" {
		t.Fatalf("unsafe: safe=%v detail=%q err=%v", safe, detail, err)
	}
}

func TestUnsafeReason(t *testing.T) {
	ctx := context.Background()
	// Usage text follows the error line, so the reason is not the last line of stderr.
	c, _ := fakeYBAdmin(
		t,
		"",
		"Error running are_nodes_safe_to_take_down: Invalid argument\nUsage: are_nodes_safe_to_take_down",
		1,
	)
	safe, detail, err := c.AreNodesSafeToTakeDown(ctx, []string{"aaaa"}, 1000)
	if err != nil || safe ||
		detail != "Error running are_nodes_safe_to_take_down: Invalid argument" {
		t.Fatalf("safe=%v detail=%q err=%v", safe, detail, err)
	}

	c, _ = fakeYBAdmin(t, "", "", 1)
	safe, detail, err = c.AreNodesSafeToTakeDown(ctx, []string{"aaaa"}, 1000)
	if err != nil || safe || detail != "exit status 1" {
		t.Fatalf("no stderr: safe=%v detail=%q err=%v", safe, detail, err)
	}
}

// A yb-admin that did not exit on its own is an error, not an unsafe verdict, though it
// is still a *CommandError.
func TestAreNodesSafeToTakeDownNotExited(t *testing.T) {
	c := &YBAdmin{Path: filepath.Join(t.TempDir(), "yb-admin"), MasterAddresses: "m0:7100"}
	_, _, err := c.AreNodesSafeToTakeDown(context.Background(), []string{"aaaa"}, 1000)
	var cmdErr *CommandError
	if !errors.As(err, &cmdErr) || cmdErr.Exited() || !errors.Is(err, fs.ErrNotExist) {
		t.Fatalf("missing binary: err = %v", err)
	}

	// exec replaces the shell, so killing it at the deadline closes the output pipes.
	path := filepath.Join(t.TempDir(), "yb-admin")
	if err := os.WriteFile(path, []byte("#!/bin/sh\nexec sleep 10\n"), 0o755); err != nil {
		t.Fatal(err)
	}
	c = &YBAdmin{Path: path, MasterAddresses: "m0:7100"}
	ctx, cancel := context.WithTimeout(context.Background(), 200*time.Millisecond)
	defer cancel()
	_, _, err = c.AreNodesSafeToTakeDown(ctx, []string{"aaaa"}, 1000)
	if !errors.As(err, &cmdErr) || cmdErr.Exited() ||
		!errors.Is(err, context.DeadlineExceeded) {
		t.Fatalf("timeout: err = %v", err)
	}
}
