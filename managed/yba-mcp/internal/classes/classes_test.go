/*
 * Copyright (c) YugabyteDB, Inc.
 */

package classes

import (
	"os"
	"sort"
	"strings"
	"testing"

	"github.com/yugabyte/yugabyte-db/managed/yba-mcp/internal/manifest"
)

// TestEveryLeafHasAClass is the review gate: a new CLI command fails 'make test' until a
// reviewer adds it to classes.yaml. A plain 'go test' with no manifest skips it.
func TestEveryLeafHasAClass(t *testing.T) {
	f, err := Load()
	if err != nil {
		t.Fatal(err)
	}
	seen, flagSeen, writeFlagSeen := map[string]bool{}, map[string]bool{}, map[string]bool{}
	for _, preview := range []bool{false, true} {
		m, err := manifest.Embedded(preview)
		if err != nil {
			if os.Getenv("YBA_MCP_REQUIRE_MANIFEST") != "" {
				t.Fatal(err)
			}
			t.Skipf("no embedded manifest (run 'make manifest'): %v", err)
		}
		for _, c := range manifest.NewIndex(m).Leaves() {
			k := manifest.Key(c.Path)
			seen[k] = true
			if IsExcluded(k) {
				continue
			}
			if _, ok := f.Commands[k]; !ok {
				t.Errorf("leaf %q has no class in classes.yaml", k)
			}
			if f.Commands[k] != Read && f.Commands[k] != Write {
				continue
			}
			for _, fl := range c.Flags {
				key := k + " --" + fl.Name
				flagSeen[key] = true
				if f.Of(k) == Write {
					writeFlagSeen[key] = true
				}
				if UnreviewedFileFlag(k, fl.Name, fl.Description) {
					t.Errorf("%s %q has the file flag --%s; review it and add it to "+
						"reviewedFileFlags, or make the command denied", f.Commands[k], k,
						fl.Name)
				}
			}
		}
	}
	var stale []string
	for k := range f.Commands {
		if !seen[k] {
			stale = append(stale, k)
		}
	}
	sort.Strings(stale)
	for _, k := range stale {
		t.Errorf("classes.yaml has %q, which is not a leaf of the bundled CLI", k)
	}
	var staleFlags []string
	for k := range reviewed {
		if !flagSeen[k] {
			staleFlags = append(staleFlags, k)
		}
	}
	sort.Strings(staleFlags)
	for _, k := range staleFlags {
		t.Errorf("reviewedFileFlags has %q, which is not a flag of a read or write", k)
	}
	for k := range safetySkipFlags {
		if !writeFlagSeen[k] {
			t.Errorf("safetySkipFlags has %q, which is not a flag of an in-scope write", k)
		}
	}
	for _, k := range duplicateFileFlags {
		t.Errorf("reviewedFileFlags has %q under more than one reason", k)
	}
}

// TestSecretEnvCommandsAreWrites keeps SecretEnvByCommand to the in-scope writes, the only
// runs that may get a secret.
func TestSecretEnvCommandsAreWrites(t *testing.T) {
	f, err := Load()
	if err != nil {
		t.Fatal(err)
	}
	for k := range manifest.SecretEnvByCommand {
		if f.Of(k) != Write {
			t.Errorf("SecretEnvByCommand has %q, which is not an in-scope write", k)
		}
	}
}

func TestDeniedCommands(t *testing.T) {
	f, err := Load()
	if err != nil {
		t.Fatal(err)
	}
	for _, k := range []string{
		"universe run-script", "ha describe", "eit download client",
		"eit self-signed download client", "runtime-config scope key get",
		"universe support-bundle download", "user reset-password",
	} {
		if got := f.Of(k); got != Denied {
			t.Errorf("%s: class %s, want denied", k, got)
		}
	}
	for _, k := range []string{"auth", "login", "oidc login", "completion bash", "nope"} {
		if got := f.Of(k); got != Denied {
			t.Errorf("%s: class %s, want denied", k, got)
		}
	}
	for _, k := range []string{"universe list", "backup restore describe", "task list",
		"task describe"} {
		if got := f.Of(k); got != Read {
			t.Errorf("%s: class %s, want read", k, got)
		}
	}
	for _, k := range []string{"provider aws create", "ear oci create", "backup schedule create"} {
		if got := f.Of(k); got != Write {
			t.Errorf("%s: class %s, want write", k, got)
		}
	}
	for _, k := range []string{"telemetry-provider types", "alert list", "universe delete",
		"provider onprem create", "storage-config oci create", "ear ciphertrust create"} {
		if got := f.Of(k); got != Denied || !f.OutOfScope(k) {
			t.Errorf("%s: class %s, out of scope %t; want denied and out of scope", k, got,
				f.OutOfScope(k))
		}
	}
	if f.OutOfScope("ha describe") || f.OutOfScope("universe list") {
		t.Error("OutOfScope is true for a denied or an in-scope command")
	}
	if !f.PromptsPerPage("backup list") || f.PromptsPerPage("universe support-bundlev2 list") {
		t.Error("prompts_per_page set is wrong")
	}
}

func TestParseRejectsBadClass(t *testing.T) {
	if _, err := parse([]byte("commands:\n  a b: maybe\n")); err == nil {
		t.Error("expected error for an unknown class")
	}
	if _, err := parse([]byte("prompts_per_page: [a]\ncommands:\n  a: write\n")); err == nil {
		t.Error("expected error for a prompts_per_page write")
	}
	bad := "phase1_scope: [a, b]\ncommands:\n  a: read\n  b: denied\n"
	if _, err := parse([]byte(bad)); err == nil {
		t.Error("expected error for a denied command in phase1_scope")
	}
}

func TestFileFlags(t *testing.T) {
	for _, fl := range []string{"path", "manifest-file", "ssh-keypair-file-path", "directory",
		"output-dir", "credentials", "config-template"} {
		if !UnreviewedFileFlag("x list", fl, "") {
			t.Errorf("--%s is not a file flag", fl)
		}
	}
	for _, fl := range []string{"name", "cert-type", "profile", "filter", "direction"} {
		if UnreviewedFileFlag("x list", fl, "") {
			t.Errorf("--%s is a file flag", fl)
		}
	}
	reviewed["x list --path"] = "test"
	defer delete(reviewed, "x list --path")
	if UnreviewedFileFlag("x list", "path", "") {
		t.Error("a reviewed file flag is refused")
	}
	if !IsFileFlag("zone", "a=1::config-file-path=<path-for-the-config-file>") {
		t.Error("a file path in a key=value field is not found")
	}
	if IsFileFlag("num-volumes", "Number of volumes to be mounted at the default path.") {
		t.Error("help with no file path is found")
	}
}

func TestSecretHint(t *testing.T) {
	// A per-command hint must override a flag that SecretFlags rejects.
	for k := range secretHintByCommand {
		_, flag, _ := strings.Cut(k, " --")
		if _, ok := SecretFlags[flag]; !ok {
			t.Errorf("%s: --%s is not in SecretFlags", k, flag)
		}
	}
	// provider azure create reads AZURE_CLIENT_SECRET only with no --client-id, and then
	// needs all five Azure vars.
	h, _ := SecretHint("provider azure create", "client-secret")
	for _, v := range []string{"YBA_MCP_AZURE_CLIENT_ID", "YBA_MCP_AZURE_RG", "--tenant-id"} {
		if !strings.Contains(h, v) {
			t.Errorf("provider azure create hint %q lacks %s", h, v)
		}
	}
	if h, _ := SecretHint("ear azure create", "client-secret"); strings.Contains(h, "AZURE_RG") {
		t.Errorf("ear azure create hint %q", h)
	}
	if _, ok := SecretHint("universe list", "name"); ok {
		t.Error("--name is a secret flag")
	}
}

func TestSkipsSafetyCheck(t *testing.T) {
	if !SkipsSafetyCheck("provider aws create", "skip-ssh-keypair-validation") {
		t.Error("--skip-ssh-keypair-validation is not found")
	}
	if SkipsSafetyCheck("provider aws create", "force-x") ||
		SkipsSafetyCheck("provider gcp create", "skip-ssh-keypair-validation") {
		t.Error("a flag that is not on the reviewed list is found")
	}
}
