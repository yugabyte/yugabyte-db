// Copyright (c) YugabyteDB, Inc.

package federation

import (
	"bytes"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"node-agent/util"
	"os"
	"path/filepath"
	"reflect"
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

func fakeJWT(exp int64) string {
	claims := base64.RawURLEncoding.EncodeToString([]byte(fmt.Sprintf(`{"exp":%d}`, exp)))
	return "eyJhbGciOiJSUzI1NiJ9." + claims + ".c2ln"
}

// Every .jwt file is reported by name, whichever source wrote it, and a bad one is reported rather
// than hiding the rest.
func TestReadTokenExpiries(t *testing.T) {
	dir := t.TempDir()
	write := func(name, content string) {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
	}
	write("oci-identity-token.jwt", fakeJWT(1893456000))
	write("other-source.jwt", fakeJWT(1893459600)+"\n")
	write("broken.jwt", "not a token")
	write("gcp-fed-creds.json", "{}")
	report, err := readTokenExpiries(dir)
	if err != nil {
		t.Fatal(err)
	}
	want := []tokenExpiry{
		{File: "broken.jwt", Error: "not a JWT"},
		{File: "oci-identity-token.jwt", ExpiresAt: 1893456000},
		{File: "other-source.jwt", ExpiresAt: 1893459600},
	}
	if !reflect.DeepEqual(report.Tokens, want) {
		t.Errorf("got %+v, want %+v", report.Tokens, want)
	}
	if r, err := readTokenExpiries(filepath.Join(dir, "missing")); err != nil || len(r.Tokens) != 0 {
		t.Errorf("a missing directory must report no tokens: %+v, %v", r, err)
	}
	if _, err := readTokenExpiries("relative"); err == nil {
		t.Error("a relative directory must be refused")
	}
	out, _ := json.Marshal(tokenExpiryReport{Tokens: []tokenExpiry{}})
	if string(out) != `{"tokens":[]}` {
		t.Errorf("an empty report must keep the tokens array: %s", out)
	}
}
