/*
 * Copyright (c) YugabyteDB, Inc.
 */

package classes

import (
	"os"
	"sort"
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
	seen := map[string]bool{}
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
			if f.Commands[k] != Read {
				continue
			}
			for _, fl := range c.Flags {
				if UnreviewedFileFlag(k, fl.Name) {
					t.Errorf("read %q has the file flag --%s; review it and add it to "+
						"ReviewedFileFlags, or make the command denied", k, fl.Name)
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
	for _, k := range []string{"universe list", "telemetry-provider types", "task list"} {
		if got := f.Of(k); got != Read {
			t.Errorf("%s: class %s, want read", k, got)
		}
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
}

func TestFileFlags(t *testing.T) {
	for _, fl := range []string{"path", "manifest-file", "ssh-keypair-file-path", "directory",
		"output-dir"} {
		if !UnreviewedFileFlag("x list", fl) {
			t.Errorf("--%s is not a file flag", fl)
		}
	}
	for _, fl := range []string{"name", "cert-type", "profile", "filter", "direction"} {
		if UnreviewedFileFlag("x list", fl) {
			t.Errorf("--%s is a file flag", fl)
		}
	}
	ReviewedFileFlags["x list --path"] = true
	defer delete(ReviewedFileFlags, "x list --path")
	if UnreviewedFileFlag("x list", "path") {
		t.Error("a reviewed file flag is refused")
	}
}
