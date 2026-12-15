/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package runner runs the bundled yba CLI as a child process.
package runner

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"os/exec"
	"regexp"
	"time"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
)

const stderrCap = 4 * 1024

// Runner runs the CLI with argv only (no shell), an allowlisted environment (see
// manifest.CleanEnv), stdin from the null device, a timeout, and capped output.
type Runner struct {
	CLI       string
	Preview   bool
	Timeout   time.Duration
	OutputCap int
	sem       chan struct{}
}

// New returns a runner that allows at most maxProcs child processes at a time.
func New(cli string, preview bool, timeout time.Duration, outputCap, maxProcs int) *Runner {
	return &Runner{CLI: cli, Preview: preview, Timeout: timeout, OutputCap: outputCap,
		sem: make(chan struct{}, maxProcs)}
}

// Result is the outcome of one CLI run.
type Result struct {
	Stdout   string
	Stderr   string // last 4 KiB, ANSI colors removed
	Over     bool   // stdout was over the output cap and was cut
	ExitCode int
	Duration time.Duration
	Started  bool // the process started; with an error, it was killed or failed to wait
}

// Run runs the CLI with no secrets. home sets HOME for the child when not empty. An error
// means the process did not run to an exit code (start failure, timeout, cancel).
func (r *Runner) Run(ctx context.Context, home string, args []string) (Result, error) {
	return r.run(ctx, home, args, false)
}

// RunWrite is Run plus the YBA_MCP_ secrets that the create in args reads (see
// manifest.CommandSecrets). Only a write the user confirmed may call it.
func (r *Runner) RunWrite(ctx context.Context, home string, args []string) (Result, error) {
	return r.run(ctx, home, args, true)
}

func (r *Runner) run(ctx context.Context, home string, args []string, secrets bool) (Result,
	error) {
	// The timeout also covers the wait for a free slot.
	runCtx, cancel := context.WithTimeout(ctx, r.Timeout)
	defer cancel()
	select {
	case r.sem <- struct{}{}:
	case <-runCtx.Done():
		if err := ctx.Err(); err != nil {
			return Result{}, err
		}
		return Result{}, fmt.Errorf("timed out after %s waiting for a free CLI slot", r.Timeout)
	}
	defer func() { <-r.sem }()
	var names []string
	if secrets {
		names = manifest.CommandSecrets(args)
	}
	cmd := manifest.CLICommand(runCtx, r.CLI, home, r.Preview, names, args...)
	cmd.Stdin = nil // the null device: a prompt fails at once
	cmd.WaitDelay = 2 * time.Second
	stdout := &capWriter{max: r.OutputCap}
	stderr := &tailWriter{max: stderrCap}
	cmd.Stdout, cmd.Stderr = stdout, stderr

	start := time.Now()
	err := cmd.Run()
	res := Result{Stdout: stdout.buf.String(), Stderr: StripANSI(stderr.String()),
		Over: stdout.over, Duration: time.Since(start), Started: cmd.Process != nil}
	if err := ctx.Err(); err != nil {
		// The caller cancelled the call, or its own deadline ran out.
		return res, err
	}
	if errors.Is(runCtx.Err(), context.DeadlineExceeded) {
		return res, fmt.Errorf("timed out after %s", r.Timeout)
	}
	var ee *exec.ExitError
	if errors.As(err, &ee) {
		res.ExitCode = ee.ExitCode()
		return res, nil
	}
	if errors.Is(err, exec.ErrWaitDelay) {
		// The CLI exited 0, but a child it left kept stdout or stderr open past WaitDelay.
		return res, nil
	}
	return res, err
}

var ansiRE = regexp.MustCompile(`\x1b\[[0-9;]*[A-Za-z]`)

// StripANSI removes terminal color codes.
func StripANSI(s string) string { return ansiRE.ReplaceAllString(s, "") }

type capWriter struct {
	buf  bytes.Buffer
	over bool
	max  int
}

func (w *capWriter) Write(p []byte) (int, error) {
	room := w.max - w.buf.Len()
	if len(p) > room {
		w.over = true
		if room > 0 {
			w.buf.Write(p[:room])
		}
		return len(p), nil
	}
	return w.buf.Write(p)
}

// tailWriter keeps the last max bytes.
type tailWriter struct {
	buf []byte
	max int
}

func (w *tailWriter) Write(p []byte) (int, error) {
	w.buf = append(w.buf, p...)
	if len(w.buf) > w.max {
		w.buf = w.buf[len(w.buf)-w.max:]
	}
	return len(p), nil
}

func (w *tailWriter) String() string { return string(w.buf) }
