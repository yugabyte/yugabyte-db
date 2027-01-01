// Copyright (c) YugabyteDB, Inc.

// Package dbclient talks to the universe's database: it lists the servers from the master
// web servers and runs are_nodes_safe_to_take_down with the yb-admin of the universe's
// version.
package dbclient

import (
	"bytes"
	"context"
	"errors"
	"fmt"
	"os/exec"
	"regexp"
	"strconv"
	"strings"
	"time"
)

// YBAdmin runs yb-admin against one universe.
type YBAdmin struct {
	Path            string
	MasterAddresses string
	CertsDir        string
}

// AreNodesSafeToTakeDown runs are_nodes_safe_to_take_down for the given tserver and master
// UUIDs. yb-admin exits non-zero both when the nodes are unsafe and when the check itself
// fails, so a non-zero exit is reported as unsafe with yb-admin's reason as the detail.
// An error, a *CommandError that has not Exited, is returned only when yb-admin could not
// be started or timed out.
func (c *YBAdmin) AreNodesSafeToTakeDown(
	ctx context.Context, uuids []string, followerLagBoundMs int) (bool, string, error) {
	out, err := c.run(ctx, "are_nodes_safe_to_take_down",
		strings.Join(uuids, ","), strconv.Itoa(followerLagBoundMs))
	var cmdErr *CommandError
	if errors.As(err, &cmdErr) && cmdErr.Exited() {
		return false, cmdErr.Reason, nil
	}
	if err != nil {
		return false, "", err
	}
	return true, out, nil
}

// CommandError is a yb-admin run that failed: it exited non-zero, timed out, or could not
// be started.
type CommandError struct {
	Command string
	// ExitCode is yb-admin's exit status, or -1 when it did not exit on its own: it timed
	// out or could not be started.
	ExitCode int
	// Reason is yb-admin's "Error running" line or the last line of Stderr, or Err's message
	// when yb-admin did not exit on its own.
	Reason string
	Stderr string
	// Err is the *exec.ExitError, the context's error on a timeout, or the error starting
	// yb-admin.
	Err error
}

// Exited reports whether yb-admin ran and exited with a status of its own.
func (e *CommandError) Exited() bool {
	return e.ExitCode >= 0
}

func (e *CommandError) Error() string {
	return fmt.Sprintf("yb-admin %s failed: %s", e.Command, e.Reason)
}

func (e *CommandError) Unwrap() error {
	return e.Err
}

func (c *YBAdmin) run(ctx context.Context, command string, args ...string) (string, error) {
	cmdArgs := []string{"--master_addresses=" + c.MasterAddresses}
	if c.CertsDir != "" {
		cmdArgs = append(cmdArgs, "--certs_dir_name="+c.CertsDir)
	}
	if deadline, ok := ctx.Deadline(); ok {
		// Let yb-admin's RPCs give up before the process is killed, so it reports why.
		if ms := time.Until(deadline).Milliseconds() - 1000; ms > 0 {
			cmdArgs = append(cmdArgs, "--timeout_ms="+strconv.FormatInt(ms, 10))
		}
	}
	cmdArgs = append(cmdArgs, command)
	cmdArgs = append(cmdArgs, args...)

	// yb-admin writes results to stdout, and errors, usage text and glog lines to stderr.
	var stdout, stderr bytes.Buffer
	cmd := exec.CommandContext(ctx, c.Path, cmdArgs...)
	cmd.Stdout, cmd.Stderr = &stdout, &stderr
	err := cmd.Run()
	out := strings.TrimSpace(stdout.String())
	if err == nil && ctx.Err() == nil {
		return out, nil
	}
	errText := strings.TrimSpace(stderr.String())
	cmdErr := &CommandError{Command: command, ExitCode: -1, Stderr: errText, Err: err}
	var exitErr *exec.ExitError
	switch {
	case ctx.Err() != nil:
		// Killed at the deadline, or cancelled; its exit status is not its own.
		cmdErr.Err = ctx.Err()
		cmdErr.Reason = ctx.Err().Error()
	case errors.As(err, &exitErr):
		cmdErr.ExitCode = exitErr.ExitCode()
		cmdErr.Reason = errorReason(errText, exitErr)
	default:
		// Not started, e.g. the binary is missing or not executable.
		cmdErr.Reason = err.Error()
	}
	return out, cmdErr
}

// glogPattern matches a glog line prefix such as "W1021 12:00:00.000000".
var glogPattern = regexp.MustCompile(`^[IWEF]\d{4} `)

// errorReason picks the line of stderr that says why yb-admin failed: its "Error running"
// or "doesn't support" line, which precedes any usage text, else the last line that is not
// a glog line.
func errorReason(stderr string, exitErr *exec.ExitError) string {
	reason := ""
	for _, line := range strings.Split(stderr, "\n") {
		line = strings.TrimSpace(line)
		switch {
		case strings.HasPrefix(line, "Error running ") || strings.HasPrefix(line, "The cluster doesn't support "):
			return line
		case line != "" && !glogPattern.MatchString(line):
			reason = line
		}
	}
	if reason == "" {
		return exitErr.Error()
	}
	return reason
}
