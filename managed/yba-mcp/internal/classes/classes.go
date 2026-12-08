/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package classes holds the reviewed class of every yba CLI command.
package classes

import (
	_ "embed"
	"fmt"
	"regexp"
	"strings"

	"gopkg.in/yaml.v3"
)

// Class says which tool, if any, may run a command.
type Class string

// The classes of a leaf command.
const (
	Read   Class = "read"
	Write  Class = "write"
	Denied Class = "denied"
)

// Excluded commands manage credentials, wait for terminal input, or do not help an agent.
// They are hidden from every tool. Matched on the canonical path and its subcommands.
var Excluded = []string{
	"auth", "login", "oidc login", "register", "host", "completion", "tree", "help",
	"__complete", "__completeNoDesc",
}

// ReservedFlags are set by the server only. The model may never pass them.
var ReservedFlags = map[string]bool{
	"host": true, "apiToken": true, "config": true, "directory": true, "ca-cert": true,
	"insecure": true, "output": true, "help": true, "debug": true, "logLevel": true,
	"disable-color": true, "wait": true, "timeout": true, "force": true,
}

// fileFlagRE matches a flag that names a file or directory. On a read it could make the CLI
// read or write a file on the user's machine, so it needs a review.
var fileFlagRE = regexp.MustCompile(`(^|-)(path|paths|file|files|dir|directory)(-|$)`)

// ReviewedFileFlags lists the "<command> --<flag>" file flags that a reviewer allowed on a
// read. It is empty: no read command has one today.
var ReviewedFileFlags = map[string]bool{}

// UnreviewedFileFlag reports whether flag is a file flag that is not reviewed for command
// key.
func UnreviewedFileFlag(key, flag string) bool {
	return fileFlagRE.MatchString(flag) && !ReviewedFileFlags[key+" --"+flag]
}

//go:embed classes.yaml
var classesYAML []byte

// File is the parsed class file.
type File struct {
	PromptList []string         `yaml:"prompts_per_page"`
	Commands   map[string]Class `yaml:"commands"`
	prompts    map[string]bool
}

// Load parses the embedded class file.
func Load() (*File, error) { return parse(classesYAML) }

func parse(b []byte) (*File, error) {
	var f File
	if err := yaml.Unmarshal(b, &f); err != nil {
		return nil, fmt.Errorf("parse classes.yaml: %w", err)
	}
	for k, c := range f.Commands {
		if c != Read && c != Write && c != Denied {
			return nil, fmt.Errorf("classes.yaml: %q has unknown class %q", k, c)
		}
	}
	f.prompts = map[string]bool{}
	for _, k := range f.PromptList {
		if f.Commands[k] != Read {
			return nil, fmt.Errorf("classes.yaml: prompts_per_page command %q is not a read", k)
		}
		f.prompts[k] = true
	}
	return &f, nil
}

// IsExcluded reports whether a canonical path is hidden from every tool.
func IsExcluded(key string) bool {
	for _, e := range Excluded {
		if key == e || strings.HasPrefix(key, e+" ") {
			return true
		}
	}
	return false
}

// Of returns the class of a canonical leaf path. A path with no entry is denied.
func (f *File) Of(key string) Class {
	if IsExcluded(key) {
		return Denied
	}
	if c, ok := f.Commands[key]; ok {
		return c
	}
	return Denied
}

// PromptsPerPage reports whether a read needs --force to skip the "List more entries" prompt.
func (f *File) PromptsPerPage(key string) bool { return f.prompts[key] }
