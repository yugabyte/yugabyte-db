// Copyright (c) YugabyteDB, Inc.

package federation

import (
	"bytes"
	"fmt"
	"node-agent/util"
	"strings"
	"testing"

	"github.com/spf13/cobra"
)

// The federation commands are package state, and registering their flags twice panics.
var root = &cobra.Command{Use: "node-agent", SilenceErrors: true, SilenceUsage: true}

func init() { SetupFederationCommand(root) }

// The FIPS mode comes from --fips_enabled; a failure goes to stderr, which the task shows.
func TestOciTokenCommand(t *testing.T) {
	for _, fips := range []bool{true, false} {
		got := !fips // stays wrong unless the hook runs
		root.PersistentPreRunE = func(cmd *cobra.Command, _ []string) error {
			got = util.NodeAgentFipsEnabled(cmd.Flags())
			return nil
		}
		var stderr bytes.Buffer
		root.SetErr(&stderr)
		root.SetArgs([]string{"federation", "oci-token", "--identity-domain-url",
			"http://x.example.com", "--output", "/x", fmt.Sprintf("--fips_enabled=%t", fips)})
		err := root.Execute()
		if got != fips {
			t.Errorf("--fips_enabled=%t: the FIPS hook read %t", fips, got)
		}
		if err == nil || !strings.Contains(stderr.String(), "identity domain URL must be") {
			t.Errorf("an insecure domain must fail with the reason on stderr: %v, %q", err, &stderr)
		}
	}
}
