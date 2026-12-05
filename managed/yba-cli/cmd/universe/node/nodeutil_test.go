/*
 * Copyright (c) YugabyteDB, Inc.
 */

package node

import (
	"testing"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

func TestForceFlagOnlyOnConfirmedActions(t *testing.T) {
	cases := []struct {
		cmd       *cobra.Command
		wantForce bool
	}{
		{stopNodeCmd, true},
		{rebootNodeCmd, true},
		{hardRebootNodeCmd, true},
		{decommissionNodeCmd, true},
		{replaceNodeCmd, true},
		{reprovisionNodeCmd, true},
		{startNodeCmd, false},
		{startMasterNodeCmd, false},
	}
	for _, c := range cases {
		hasForce := c.cmd.Flags().Lookup("force") != nil
		if hasForce != c.wantForce {
			t.Errorf("%s: has --force %v, want %v", c.cmd.Name(), hasForce, c.wantForce)
		}
	}
}

func TestConfirmNodeOperation(t *testing.T) {
	// go test has no terminal on stdin, so a prompt that is shown fails.
	withForce := func(cmd *cobra.Command, force string) *cobra.Command {
		if err := cmd.Flags().Set("force", force); err != nil {
			t.Fatalf("%s: set --force: %v", cmd.Name(), err)
		}
		return cmd
	}

	if err := confirmNodeOperation(
		withForce(stopNodeCmd, "true"), util.StopNode, "n1", "u1"); err != nil {
		t.Errorf("stop with --force: got %v, want no prompt", err)
	}
	if err := confirmNodeOperation(
		withForce(replaceNodeCmd, "false"), util.ReplaceNode, "n1", "u1"); err == nil {
		t.Error("replace without --force: got no error, want a prompt")
	}
	if err := confirmNodeOperation(startNodeCmd, util.StartNode, "n1", "u1"); err != nil {
		t.Errorf("start: got %v, want no prompt", err)
	}
	for _, action := range confirmNodeActions {
		if err := confirmNodeOperation(
			withForce(stopNodeCmd, "false"), action, "n1", "u1"); err == nil {
			t.Errorf("%s without --force: got no error, want a prompt", action)
		}
	}
}

// YBA_FORCE and the config file reach the prompt through viper.
func TestConfirmNodeOperationForceFromViper(t *testing.T) {
	cmd := &cobra.Command{Use: "stop-processes"}
	addForceFlag(cmd)
	viper.SetDefault("force", true)
	defer viper.SetDefault("force", false)
	if err := confirmNodeOperation(cmd, util.StopNode, "n1", "u1"); err != nil {
		t.Fatalf("force from viper: got %v, want no prompt", err)
	}
}
