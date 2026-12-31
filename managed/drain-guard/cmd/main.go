// Copyright (c) YugabyteDB, Inc.

// Command drain-guard is a validating admission webhook that gates evictions
// of one YugabyteDB universe's tserver and master pods (Phase 1 of the design).
package main

import (
	"os"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/log"

	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/server"
)

var (
	rootCmd = &cobra.Command{
		Use:           "drain-guard ...",
		Short:         "Command for drain guard",
		SilenceUsage:  true,
		SilenceErrors: true,
	}
)

func main() {
	server.SetupCommand(rootCmd)
	if err := rootCmd.Execute(); err != nil {
		log.Logger().Error("Drain-guard exiting", "error", err)
		os.Exit(1)
	}
}
