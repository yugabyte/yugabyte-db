/*
 * Copyright (c) YugabyteDB, Inc.
 */

package edit

import (
	"testing"

	"github.com/spf13/cobra"
)

// The Run funcs read these flags with GetInt32, which fails on a flag of any other type.
func TestPortFlagsReadAsInt32(t *testing.T) {
	cases := []struct {
		cmd        *cobra.Command
		flag       string
		defaultVal string
	}{
		{editYSQLUniverseCmd, "ysql-server-http-port", "13000"},
		{editYSQLUniverseCmd, "ysql-server-rpc-port", "5433"},
		{editYSQLUniverseCmd, "internal-ysql-server-rpc-port", "6433"},
		{editYCQLUniverseCmd, "ycql-server-http-port", "12000"},
		{editYCQLUniverseCmd, "ycql-server-rpc-port", "9042"},
	}
	for _, c := range cases {
		f := c.cmd.Flags().Lookup(c.flag)
		if f == nil {
			t.Fatalf("%s: flag not found", c.flag)
		}
		if f.DefValue != c.defaultVal {
			t.Errorf("%s: default %s, want %s", c.flag, f.DefValue, c.defaultVal)
		}
		if got := f.Value.Type(); got != "int32" {
			t.Errorf("%s: type %s, want int32", c.flag, got)
		}
	}
}
