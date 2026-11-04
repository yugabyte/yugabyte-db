// Copyright (c) YugabyteDB, Inc.

package log

import (
	"log/slog"
	"os"
	"sync"
)

var (
	logger *slog.Logger
	mutex  sync.Mutex
)

func Logger() *slog.Logger {
	mutex.Lock()
	defer mutex.Unlock()
	if logger == nil {
		logger = slog.New(slog.NewJSONHandler(os.Stdout, nil))
	}
	return logger
}

func UpdateLogger(args ...any) *slog.Logger {
	mutex.Lock()
	defer mutex.Unlock()
	if logger == nil {
		logger = slog.New(slog.NewJSONHandler(os.Stdout, nil))
	}
	logger = logger.With(args...)
	return logger
}

func ResetLogger() {
	mutex.Lock()
	defer mutex.Unlock()
	logger = slog.New(slog.NewJSONHandler(os.Stdout, nil))
}
