/*
 * Copyright (c) YugabyteDB, Inc.
 */

package targets

import (
	"fmt"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func writeCfg(t *testing.T, dir, name, body string, mode os.FileMode) string {
	t.Helper()
	p := filepath.Join(dir, name)
	if err := os.WriteFile(p, []byte(body), mode); err != nil {
		t.Fatal(err)
	}
	return p
}

func TestReadHostOnly(t *testing.T) {
	p := writeCfg(t, t.TempDir(), "c.yaml", "apitoken: secret\nhost: \"http://h:9000\"\n", 0o600)
	h, err := ReadHost(p)
	if err != nil || h != "http://h:9000" {
		t.Fatalf("host %q err %v", h, err)
	}
	p = writeCfg(t, t.TempDir(), "c.yaml", "apitoken: secret\n", 0o600)
	if _, err := ReadHost(p); err == nil {
		t.Error("expected an error for a config with no host")
	}
}

func TestAddPickRemove(t *testing.T) {
	dir := t.TempDir()
	r := Registry{Path: filepath.Join(dir, "targets.yaml")}
	if _, err := r.Pick(""); err == nil || !strings.Contains(err.Error(), "targets add") {
		t.Fatalf("empty registry: %v", err)
	}
	a := writeCfg(t, dir, "a.yaml", "host: http://a\napitoken: tok-a-SECRET\n", 0o600)
	b := writeCfg(t, dir, "b.yaml", "host: http://b\napitoken: tok-b-SECRET\n", 0o644)
	if err := r.Add("Bad Name", a); err == nil {
		t.Error("expected a bad name error")
	}
	if err := r.Add("a", a); err != nil {
		t.Fatal(err)
	}
	if tg, err := r.Pick(""); err != nil || tg.Name != "a" || tg.Host != "http://a" {
		t.Fatalf("single target: %+v %v", tg, err)
	}
	if err := r.Add("b", b); err != nil {
		t.Fatal(err)
	}
	if _, err := r.Pick(""); err == nil || !strings.Contains(err.Error(), "a, b") {
		t.Fatalf("two targets need a name: %v", err)
	}
	ts, err := r.List()
	if err != nil || len(ts) != 2 || ts[0].Warning != "" || ts[1].Warning == "" {
		t.Fatalf("list: %+v %v", ts, err)
	}
	for _, tg := range ts {
		if strings.Contains(fmt.Sprintf("%+v", tg), "SECRET") {
			t.Errorf("token leaked: %+v", tg)
		}
	}
	st, _ := os.Stat(r.Path)
	if st.Mode().Perm() != 0o600 {
		t.Errorf("registry mode %o", st.Mode().Perm())
	}
	if err := r.Remove("a"); err != nil {
		t.Fatal(err)
	}
	if _, err := r.Pick("a"); err == nil {
		t.Error("removed target still found")
	}
}

// With no home directory, a "~/" path is an error, not a "~" folder in the working directory.
func TestHomeUnset(t *testing.T) {
	t.Setenv("HOME", "")
	r := Registry{Path: "~/.yba-mcp/targets.yaml"}
	if _, err := r.Pick(""); err == nil || !strings.Contains(err.Error(), "expand") {
		t.Errorf("pick: %v", err)
	}
	cfg := writeCfg(t, t.TempDir(), "c.yaml", "host: http://h\n", 0o600)
	if err := r.Add("a", cfg); err == nil {
		t.Error("add with no home directory worked")
	}
	if err := r.Add("a", "~/c.yaml"); err == nil || !strings.Contains(err.Error(), "expand") {
		t.Errorf("add of a ~ config: %v", err)
	}
}
