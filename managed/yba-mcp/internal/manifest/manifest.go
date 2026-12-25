/*
 * Copyright (c) YugabyteDB, Inc.
 */

package manifest

import (
	"embed"
	"encoding/json"
	"errors"
	"fmt"
	"strings"
)

// File names of the two scans. Preview adds commands and flags (for example "universe upgrade
// finalize"), so each mode loads its own scan.
const (
	CleanFile   = "manifest_clean.json"
	PreviewFile = "manifest.json"
)

// The build writes the scans of the bundled CLI into data/ (see GNUmakefile).
//
//go:embed all:data
var data embed.FS

// Embedded loads the scan for the given mode from the binary.
func Embedded(preview bool) (*Manifest, error) {
	name := CleanFile
	if preview {
		name = PreviewFile
	}
	b, err := data.ReadFile("data/" + name)
	if err != nil {
		return nil, fmt.Errorf("no embedded manifest %s; build with 'make': %w", name, err)
	}
	return Parse(b)
}

// Parse decodes a manifest file.
func Parse(b []byte) (*Manifest, error) {
	var m Manifest
	if err := json.Unmarshal(b, &m); err != nil {
		return nil, err
	}
	if len(m.Commands) == 0 {
		return nil, errors.New("manifest has no commands")
	}
	return &m, nil
}

// Key is the canonical path of a command, words joined by spaces.
func Key(path []string) string { return strings.Join(path, " ") }

// Index maps canonical paths to commands and resolves aliases.
type Index struct {
	byPath map[string]*Command
	// children maps a parent key to its child names and aliases.
	children map[string]map[string]string
}

// NewIndex builds an index over every command of m.
func NewIndex(m *Manifest) *Index {
	ix := &Index{byPath: map[string]*Command{}, children: map[string]map[string]string{}}
	for i := range m.Commands {
		c := &m.Commands[i]
		ix.byPath[Key(c.Path)] = c
		if len(c.Path) == 0 {
			continue
		}
		parent := Key(c.Path[:len(c.Path)-1])
		if ix.children[parent] == nil {
			ix.children[parent] = map[string]string{}
		}
		name := c.Path[len(c.Path)-1]
		ix.children[parent][name] = name
		for _, a := range c.Aliases {
			if _, taken := ix.children[parent][a]; !taken {
				ix.children[parent][a] = name
			}
		}
	}
	return ix
}

// Resolve maps a path that may use aliases to a command with its canonical path.
func (ix *Index) Resolve(path []string) (*Command, error) {
	if len(path) == 0 {
		return nil, errors.New("command path is empty")
	}
	var canon []string
	for _, seg := range path {
		name, ok := ix.children[Key(canon)][seg]
		if !ok {
			return nil, fmt.Errorf("unknown command %q", Key(path))
		}
		canon = append(canon, name)
	}
	return ix.byPath[Key(canon)], nil
}

// Leaves returns every leaf command, except the root.
func (ix *Index) Leaves() []*Command {
	var out []*Command
	for _, c := range ix.byPath {
		if c.Leaf && len(c.Path) > 0 {
			out = append(out, c)
		}
	}
	return out
}
