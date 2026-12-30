/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package targets is the registry of YBA targets: a name for each yba CLI config file.
package targets

import (
	"bufio"
	"errors"
	"fmt"
	"os"
	"path/filepath"
	"regexp"
	"sort"
	"strings"

	"gopkg.in/yaml.v3"
)

// DefaultPath is the registry file of the current user.
const DefaultPath = "~/.yba-mcp/targets.yaml"

var nameRE = regexp.MustCompile(`^[a-z0-9][a-z0-9-]{0,31}$`)

// Target is one registered YBA. It never holds the API token.
type Target struct {
	Name    string `json:"name"`
	Config  string `json:"config"`
	Host    string `json:"host,omitempty"`
	Warning string `json:"warning,omitempty"`
	Error   string `json:"error,omitempty"`
}

// Registry reads the registry file again on every call, so edits apply at once.
type Registry struct{ Path string }

type fileDoc struct {
	Targets map[string]string `yaml:"targets"`
}

// ExpandHome replaces a leading "~/" with the home directory. It fails when the home
// directory is unknown, so a "~" path never resolves against the working directory.
func ExpandHome(p string) (string, error) {
	if !strings.HasPrefix(p, "~/") {
		return p, nil
	}
	h, err := os.UserHomeDir()
	if err != nil {
		return "", fmt.Errorf("expand %s: %w", p, err)
	}
	return filepath.Join(h, p[2:]), nil
}

func (r Registry) read() (map[string]string, error) {
	p, err := ExpandHome(r.Path)
	if err != nil {
		return nil, err
	}
	b, err := os.ReadFile(p)
	if errors.Is(err, os.ErrNotExist) {
		return map[string]string{}, nil
	}
	if err != nil {
		return nil, fmt.Errorf("read target registry %s: %w", r.Path, err)
	}
	var doc fileDoc
	if err := yaml.Unmarshal(b, &doc); err != nil {
		return nil, fmt.Errorf("parse target registry %s: %w", r.Path, err)
	}
	out := map[string]string{}
	for n, cfg := range doc.Targets {
		if !nameRE.MatchString(n) {
			return nil, fmt.Errorf("target registry %s: bad target name %q", r.Path, n)
		}
		if out[n], err = ExpandHome(cfg); err != nil {
			return nil, err
		}
	}
	return out, nil
}

// List returns every target with its host. It reads only the host key of each config.
func (r Registry) List() ([]Target, error) {
	ts, err := r.read()
	if err != nil {
		return nil, err
	}
	out := []Target{}
	for n, cfg := range ts {
		t := Target{Name: n, Config: cfg, Warning: modeWarning(cfg)}
		if h, err := ReadHost(cfg); err != nil {
			t.Error = err.Error()
		} else {
			t.Host = h
		}
		out = append(out, t)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].Name < out[j].Name })
	return out, nil
}

// Pick returns the target with the given name. With an empty name it returns the only
// target, or an error that lists the names.
func (r Registry) Pick(name string) (Target, error) {
	ts, err := r.read()
	if err != nil {
		return Target{}, err
	}
	names := make([]string, 0, len(ts))
	for n := range ts {
		names = append(names, n)
	}
	sort.Strings(names)
	if len(names) == 0 {
		return Target{}, errors.New("no targets; the user runs 'yba-mcp targets add' first")
	}
	if name == "" {
		if len(names) > 1 {
			return Target{}, fmt.Errorf("target is required; targets: %s",
				strings.Join(names, ", "))
		}
		name = names[0]
	}
	cfg, ok := ts[name]
	if !ok {
		return Target{}, fmt.Errorf("unknown target %q; targets: %s", name,
			strings.Join(names, ", "))
	}
	h, err := ReadHost(cfg)
	if err != nil {
		return Target{}, fmt.Errorf("target %q: %w", name, err)
	}
	return Target{Name: name, Config: cfg, Host: h}, nil
}

// Add registers a config file under a name. The file must exist and have a host.
func (r Registry) Add(name, cfg string) error {
	if !nameRE.MatchString(name) {
		return fmt.Errorf("bad target name %q: use a-z, 0-9 and -, at most 32 characters", name)
	}
	cfg, err := ExpandHome(cfg)
	if err != nil {
		return err
	}
	abs, err := filepath.Abs(cfg)
	if err != nil {
		return err
	}
	if _, err := ReadHost(abs); err != nil {
		return fmt.Errorf("%s: %w (run 'yba auth' or 'yba login' first)", abs, err)
	}
	ts, err := r.read()
	if err != nil {
		return err
	}
	ts[name] = abs
	return r.write(ts)
}

// Remove deletes a target from the registry. The config file stays.
func (r Registry) Remove(name string) error {
	ts, err := r.read()
	if err != nil {
		return err
	}
	if _, ok := ts[name]; !ok {
		return fmt.Errorf("unknown target %q", name)
	}
	delete(ts, name)
	return r.write(ts)
}

func (r Registry) write(ts map[string]string) error {
	p, err := ExpandHome(r.Path)
	if err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Dir(p), 0o700); err != nil {
		return err
	}
	b, err := yaml.Marshal(fileDoc{Targets: ts})
	if err != nil {
		return err
	}
	tmp := p + ".tmp"
	if err := os.WriteFile(tmp, b, 0o600); err != nil {
		return err
	}
	return os.Rename(tmp, p)
}

// ReadHost returns the top-level host key of a CLI config file. It does not parse or return
// the API token.
func ReadHost(path string) (string, error) {
	f, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer f.Close()
	sc := bufio.NewScanner(f)
	for sc.Scan() {
		if v, ok := strings.CutPrefix(sc.Text(), "host:"); ok {
			if h := strings.Trim(strings.TrimSpace(v), `"'`); h != "" {
				return h, nil
			}
		}
	}
	if err := sc.Err(); err != nil {
		return "", err
	}
	return "", errors.New("config file has no host key")
}

// modeWarning flags a config file that other users can read: it holds the API token.
func modeWarning(path string) string {
	st, err := os.Stat(path)
	if err != nil || st.Mode().Perm()&0o077 == 0 {
		return ""
	}
	return fmt.Sprintf("config file mode is %04o; other users can read the API token. "+
		"Run: chmod 600 %s", st.Mode().Perm(), path)
}
