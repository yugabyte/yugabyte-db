// Copyright (c) YugabyteDB, Inc.

package db

import (
	"context"
	"errors"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"
)

// fakeRunner returns fixed output and records the last command.
type fakeRunner struct {
	stdout, stderr string
	err            error
	cmd            []string
	stdin          string
}

func (r *fakeRunner) Run(_ context.Context, cmd []string, stdin []byte) ([]byte, []byte, error) {
	r.cmd, r.stdin = cmd, string(stdin)
	return []byte(r.stdout), []byte(r.stderr), r.err
}

type exitErr int

func (e exitErr) Error() string   { return "command terminated with non-zero exit code" }
func (e exitErr) ExitStatus() int { return int(e) }

func TestExecErrors(t *testing.T) {
	r := &fakeRunner{
		err:    exitErr(3),
		stderr: "ysqlsh:<stdin>:1: ERROR:  40001: Restart read required\n",
	}
	err := (&execDB{runner: r}).QueryRow(context.Background(), "SELECT 1", nil, new(string))
	var pgErr *pgconn.PgError
	if !errors.As(err, &pgErr) || pgErr.Code != "40001" {
		t.Errorf("serialization failure not a PgError: %v", err)
	}
	r = &fakeRunner{err: errors.New("no ready yb-tserver pod in yb")}
	if err := (&execDB{runner: r}).QueryRow(context.Background(), "SELECT 1", nil); err == nil ||
		errors.As(err, &pgErr) {
		t.Errorf("exec failure: %v", err)
	}
	if err := (&execDB{runner: &fakeRunner{}}).QueryRow(context.Background(), "SELECT 1", nil); !errors.Is(
		err,
		pgx.ErrNoRows,
	) {
		t.Errorf("empty result: %v", err)
	}
}

// localRunner runs the command on this machine, standing in for the tserver pod.
type localRunner struct{}

func (localRunner) Run(ctx context.Context, cmd []string, stdin []byte) ([]byte, []byte, error) {
	c := exec.CommandContext(ctx, cmd[0], cmd[1:]...)
	c.Stdin = strings.NewReader(string(stdin))
	var stdout, stderr strings.Builder
	c.Stdout, c.Stderr = &stdout, &stderr
	err := c.Run()
	return []byte(stdout.String()), []byte(stderr.String()), err
}

// TestYsqlshScript runs the pod-side script with a fake ysqlsh that echoes what it got.
func TestYsqlshScript(t *testing.T) {
	// Unix socket paths are limited to ~100 bytes, too short for t.TempDir on macOS.
	dir, err := os.MkdirTemp("/tmp", "dg")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(dir)
	sockDir := filepath.Join(dir, ".yb.yb-tserver-0.yb-tservers:5433")
	if err := os.Mkdir(sockDir, 0o755); err != nil {
		t.Fatal(err)
	}
	l, err := net.Listen("unix", filepath.Join(sockDir, ".s.PGSQL.5433"))
	if err != nil {
		t.Fatal(err)
	}
	defer l.Close()
	fake := filepath.Join(dir, "ysqlsh")
	script := "#!/bin/sh\necho \"pw=$PGPASSWORD tz=$PGTZ args=$*\"\ncat\n"
	if err := os.WriteFile(fake, []byte(script), 0o755); err != nil {
		t.Fatal(err)
	}

	cmd := []string{
		"sh",
		"-c",
		ysqlshScript,
		filepath.Join(dir, ".yb.*:5433/.s.PGSQL.5433"),
		fake,
		"5433",
		"-U",
		"u",
	}
	out, stderr, err := localRunner{}.Run(context.Background(), cmd, []byte("secret\nSELECT 1;\n"))
	if err != nil {
		t.Fatalf("%v: %s", err, stderr)
	}
	want := "pw=secret tz=UTC args=-h " + sockDir + " -p 5433 -U u\nSELECT 1;\n"
	if string(out) != want {
		t.Errorf("got  %q\nwant %q", out, want)
	}

	cmd[3] = filepath.Join(dir, ".yb.*:9999/.s.PGSQL.9999")
	if _, stderr, err := (localRunner{}).Run(context.Background(), cmd, []byte("secret\n")); err == nil ||
		!strings.Contains(string(stderr), "no YSQL socket matches") {
		t.Errorf("missing socket: err=%v stderr=%s", err, stderr)
	}
}
