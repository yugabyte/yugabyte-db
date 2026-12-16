/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package calllog appends one JSON line per tool call to a local file, with size rotation.
package calllog

import (
	"encoding/json"
	"fmt"
	"os"
	"path/filepath"
	"sync"
	"time"
)

// DefaultPath is the call log of the current user.
const DefaultPath = "~/.yba-mcp/calls.log"

// Entry is one tool call.
type Entry struct {
	Time     time.Time      `json:"time"`
	Client   string         `json:"client,omitempty"`
	Tool     string         `json:"tool"`
	Target   string         `json:"target,omitempty"`
	Command  []string       `json:"command,omitempty"`
	Flags    map[string]any `json:"flags,omitempty"`
	Status   string         `json:"status"`              // StatusRan, StatusKilled, or StatusNotRun
	ExitCode *int           `json:"exit_code,omitempty"` // set only when Status is StatusRan
	Duration int64          `json:"duration_ms"`
	Error    bool           `json:"error"`
}

// Status of the last CLI run of a tool call.
const (
	StatusRan    = "ran"    // the CLI exited with ExitCode
	StatusKilled = "killed" // the CLI started and was killed (timeout, cancel)
	// No CLI started: a check refused the call, no slot was free, the output came from the
	// cache, or the tool runs no CLI (yba_list_targets, yba_search_commands).
	StatusNotRun = "not_run"
)

// Logger writes entries to Path. A file over MaxSize is renamed to Path.1, and older files
// move up to Path.<Keep-1>, so Keep files are kept in all. The lock is per process: two
// servers that rotate the same file at once can lose one rotated file.
type Logger struct {
	Path    string
	MaxSize int64
	Keep    int

	mu sync.Mutex
}

// New returns a logger that rotates at 10 MiB and keeps 5 files.
func New(path string) *Logger { return &Logger{Path: path, MaxSize: 10 << 20, Keep: 5} }

// Write appends e as one line.
func (l *Logger) Write(e Entry) error {
	b, err := json.Marshal(e)
	if err != nil {
		return err
	}
	b = append(b, '\n')
	l.mu.Lock()
	defer l.mu.Unlock()
	if err := os.MkdirAll(filepath.Dir(l.Path), 0o700); err != nil {
		return err
	}
	if fi, err := os.Stat(l.Path); err == nil && fi.Size()+int64(len(b)) > l.MaxSize {
		if err := l.rotate(); err != nil {
			return fmt.Errorf("rotate %s: %w", l.Path, err)
		}
	}
	f, err := os.OpenFile(l.Path, os.O_WRONLY|os.O_APPEND|os.O_CREATE, 0o600)
	if err != nil {
		return err
	}
	_, err = f.Write(b)
	if cerr := f.Close(); err == nil {
		err = cerr
	}
	return err
}

func (l *Logger) rotate() error {
	for i := l.Keep - 1; i >= 1; i-- {
		src := l.Path
		if i > 1 {
			src = fmt.Sprintf("%s.%d", l.Path, i-1)
		}
		if err := os.Rename(src, fmt.Sprintf("%s.%d", l.Path, i)); err != nil &&
			!os.IsNotExist(err) {
			return err
		}
	}
	if l.Keep <= 1 {
		return os.Remove(l.Path)
	}
	return nil
}
