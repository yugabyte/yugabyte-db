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

// fileFlagRE matches a flag name that names a file or directory.
var fileFlagRE = regexp.MustCompile(`(^|-)(path|paths|file|files|dir|directory)(-|$)`)

// fileFlagNames are file flags whose names fileFlagRE does not match.
var fileFlagNames = map[string]bool{"credentials": true, "config-template": true}

// helpFileRE finds flag help that says the value is, or holds, a file path, such as the
// config-file-path field of a key=value flag.
var helpFileRE = regexp.MustCompile(`(?i)file ?paths?\b|\bpath to\b|path-for|-file-path=`)

// IsFileFlag reports whether a flag names a file or directory, by its name or its help. Such a
// flag could make the CLI read or write a file on the user's machine, so it needs a review.
func IsFileFlag(name, help string) bool {
	return fileFlagRE.MatchString(name) || fileFlagNames[name] || helpFileRE.MatchString(help)
}

// Reasons in reviewedFileFlags for a value that is, or holds, a path on this machine.
const (
	ReadsLocalFile   = "reads a local file and sends its content to YBA"
	ReadsLocalFields = "its config-file-path and overrides-file-path fields read local files"
)

// reviewedFileFlags maps the reviewer's reason to each "<command> --<flag>" that names a
// file, or whose value holds a file path.
var reviewedFileFlags = map[string][]string{
	ReadsLocalFile: {
		"ear aws create --cmk-policy-file-path",
		"ear gcp create --credentials-file-path",
		"ear gcp update --credentials-file-path",
		"ear oci create --private-key-file-path",
		"ear oci update --private-key-file-path",
		"eit custom-ca create --root-cert-file-path",
		"eit k8s-cert-manager create --root-cert-file-path",
		"eit self-signed create --key-file-path",
		"eit self-signed create --root-cert-file-path",
		"oidc configure --provider-configuration-file-path",
		"provider aws create --custom-ssh-keypair-file-path",
		"provider azure create --custom-ssh-keypair-file-path",
		"provider gcp create --credentials",
		"provider gcp create --custom-ssh-keypair-file-path",
		"provider gcp update --credentials",
		"provider kubernetes create --kubeconfig-file",
		"provider kubernetes create --pull-secret-file",
		"provider kubernetes update --kubeconfig-file",
		"provider kubernetes update --pull-secret-file",
		"provider oci create --custom-ssh-keypair-file-path",
		"provider oci create --private-key-file-path",
		"provider oci update --private-key-file-path",
		"provider onprem create --ssh-keypair-file-path",
		"storage-config gcs create --credentials-file-path",
		"storage-config gcs update --credentials-file-path",
		"telemetry-provider gcpcloudmonitoring create --credentials-file-path",
		"universe create --config-template",
		"universe create --kubernetes-az-overrides-file-path",
		"universe create --kubernetes-universe-overrides-file-path",
		"universe support-bundle create --prom-queries-file-path",
		"universe support-bundlev2 create --manifest-file",
		"universe upgrade export-telemetry-configs set --telemetry-config-file-path",
		"universe upgrade gflags set --specific-gflags-file-path",
		"yb-db-version artifact-create upload --file",
	},
	"a Vault mount path, not a file": {
		"ear hashicorp-vault create --mount-path",
		"eit hashicorp-vault create --mount-path",
	},
	"a path on the DB nodes, not on this machine": {
		"eit custom-ca create --client-cert-file-path-on-node",
		"eit custom-ca create --client-key-file-path-on-node",
		"eit custom-ca create --node-cert-file-path-on-node",
		"eit custom-ca create --node-key-file-path-on-node",
		"eit custom-ca create --root-ca-file-path-on-node",
		"provider onprem create --yb-home-dir",
		"provider onprem update --yb-home-dir",
		"universe file-collection create --directory-paths",
		"universe file-collection create --file-paths",
	},
	"a backup name on the HA leader, not a local file": {
		"ha instance promote-instance --backup-file",
	},
	ReadsLocalFields: {
		"provider kubernetes create --region",
		"provider kubernetes create --zone",
		"provider kubernetes update --add-region",
		"provider kubernetes update --add-zone",
		"provider kubernetes update --edit-region",
		"provider kubernetes update --edit-zone",
	},
	"the key itself, not a path": {
		"provider onprem create --ssh-keypair-file-contents",
	},
	"an object name prefix in the bucket": {
		"telemetry-provider s3 create --directory-prefix",
		"telemetry-provider s3 create --file-prefix",
	},
	"an S3 addressing option, not a path": {
		"telemetry-provider s3 create --force-path-style",
	},
	"reads the local spec file or directory from universe detach and sends it to YBA": {
		"universe attach --path",
	},
	"a size, not a path": {
		"universe file-collection create --max-file-size-bytes",
		"universe support-bundle create --max-core-file-size",
	},
	"a YBA artifact ID, not a path": {
		"yb-db-version architecture add --file-id",
		"yb-db-version create --file-id",
	},
}

// reviewed maps each reviewed "<command> --<flag>" to its reason. duplicateFileFlags lists the
// keys that reviewedFileFlags has under more than one reason; a test fails on them.
var reviewed, duplicateFileFlags = func() (map[string]string, []string) {
	m, dup := map[string]string{}, []string(nil)
	for why, keys := range reviewedFileFlags {
		for _, k := range keys {
			if _, ok := m[k]; ok {
				dup = append(dup, k)
			}
			m[k] = why
		}
	}
	return m, dup
}()

// FileFlagReason returns the reviewer's reason for the file flag key ("<command> --<flag>").
// TestEveryLeafHasAClass fails on a file flag of a read or write that has no reason. The
// yba_run_write confirmation shows the value of each such flag, with its reason.
func FileFlagReason(key string) (string, bool) {
	why, ok := reviewed[key]
	return why, ok
}

// UnreviewedFileFlag reports whether a flag of command key, with the given help, is a file
// flag that is not reviewed.
func UnreviewedFileFlag(key, name, help string) bool {
	_, ok := reviewed[key+" --"+name]
	return IsFileFlag(name, help) && !ok
}

// safetySkipFlags lists each reviewed "<command> --<flag>" of an in-scope write that turns off
// a check. The write confirmation names them on their own line.
var safetySkipFlags = map[string]bool{
	"provider aws create --skip-ssh-keypair-validation": true,
}

// SkipsSafetyCheck reports whether flag name of command key turns off a check.
func SkipsSafetyCheck(key, name string) bool { return safetySkipFlags[key+" --"+name] }

// SecretFlags take a secret value, which must never go through the model or show in the
// confirmation, the call log, or the process list. Each maps to the reference to use.
var SecretFlags = map[string]string{
	"access-key-id":     awsHint,
	"secret-access-key": awsHint,
	"client-secret":     "set YBA_MCP_AZURE_CLIENT_SECRET" + inEnvBlock,
	"sas-token":         "set YBA_MCP_AZURE_STORAGE_SAS_TOKEN" + inEnvBlock,
	"token":             "set YBA_MCP_VAULT_TOKEN" + inEnvBlock,
	"secret-id": "set YBA_MCP_VAULT_TOKEN" + inEnvBlock +
		", and do not pass --role-id (Vault AppRole is not supported)",
	"password":                  NoReference,
	"refresh-token":             NoReference,
	"ssh-keypair-file-contents": "pass the key file with --ssh-keypair-file-path",
	"ysql-password":             "put ysql-password in a YAML or JSON file" + inTemplate,
	"ycql-password":             "put ycql-password in a YAML or JSON file" + inTemplate,
}

// NoReference is the hint of a secret flag that has no environment variable or file to use.
const NoReference = "no reference is supported for this command"

const (
	inEnvBlock = " in the env block of the client config"
	inTemplate = " passed with --config-template"
)

// The CLI reads both AWS variables only when both key flags are empty.
const awsHint = "set YBA_MCP_AWS_ACCESS_KEY_ID and YBA_MCP_AWS_SECRET_ACCESS_KEY" + inEnvBlock +
	", or pass --use-iam-instance-profile"

// secretHintByCommand replaces the SecretFlags hint for "<command> --<flag>" where the CLI
// reads the variable only when other flags are empty too.
var secretHintByCommand = map[string]string{
	"provider azure create --client-secret": "set YBA_MCP_AZURE_CLIENT_ID, " +
		"YBA_MCP_AZURE_CLIENT_SECRET, YBA_MCP_AZURE_SUBSCRIPTION_ID, YBA_MCP_AZURE_TENANT_ID " +
		"and YBA_MCP_AZURE_RG" + inEnvBlock + ", and pass none of --client-id, " +
		"--client-secret, --rg, --subscription-id, --tenant-id",
	"ear hashicorp-vault create --token": "set YBA_MCP_VAULT_TOKEN" + inEnvBlock +
		", and do not pass --role-id",
}

// SecretHint returns the reference to use for secret flag name of command key, and whether
// the flag takes a secret.
func SecretHint(key, name string) (string, bool) {
	if h, ok := secretHintByCommand[key+" --"+name]; ok {
		return h, true
	}
	h, ok := SecretFlags[name]
	return h, ok
}

//go:embed classes.yaml
var classesYAML []byte

// File is the parsed class file.
type File struct {
	PromptList []string         `yaml:"prompts_per_page"`
	ScopeList  []string         `yaml:"phase1_scope"`
	Commands   map[string]Class `yaml:"commands"`
	prompts    map[string]bool
	scope      map[string]bool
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
	f.scope = map[string]bool{}
	for _, k := range f.ScopeList {
		if c := f.Commands[k]; c != Read && c != Write {
			return nil, fmt.Errorf("classes.yaml: phase1_scope command %q is not a read or "+
				"a write", k)
		}
		f.scope[k] = true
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

// Of returns the class of a canonical leaf path. A path with no entry, or one outside the
// Phase 1 scope, is denied.
func (f *File) Of(key string) Class {
	if IsExcluded(key) || !f.scope[key] {
		return Denied
	}
	// parse admits only reads and writes to the scope.
	return f.Commands[key]
}

// OutOfScope reports whether a read or write command is denied only because it is outside
// the Phase 1 scope.
func (f *File) OutOfScope(key string) bool {
	c := f.Commands[key]
	return (c == Read || c == Write) && !f.scope[key] && !IsExcluded(key)
}

// PromptsPerPage reports whether a read needs --force to skip the "List more entries" prompt.
func (f *File) PromptsPerPage(key string) bool { return f.prompts[key] }
