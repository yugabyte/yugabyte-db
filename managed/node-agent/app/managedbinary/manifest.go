// Copyright (c) YugabyteDB, Inc.

// Package managedbinary reads the YNP manifest, the target version of each bundled binary.
package managedbinary

import (
	"bytes"
	"errors"
	"fmt"
	"io"
	"os"
	"regexp"
	"strings"

	"gopkg.in/yaml.v3"
)

// SchemaVersion is the only manifest schema this agent can read.
const SchemaVersion = 1

// supportedPlatforms lists the <os>-<arch> keys every binary must ship a package for.
var supportedPlatforms = []string{"linux-amd64", "linux-arm64"}

// Manifest is the YNP manifest: one target version per managed binary.
type Manifest struct {
	SchemaVersion int               `yaml:"schema_version"`
	Binaries      map[string]Binary `yaml:"binaries"`
}

// Binary is one managed binary in the manifest.
type Binary struct {
	// Version is the target. It also names the releases/<version> dir the binary is staged in.
	Version string `yaml:"version"`
	// ReportedVersion is what the binary prints for --version.
	ReportedVersion string `yaml:"reported_version"`
	// Packages maps <os>-<arch> to the package file name in the bundle thirdparty dir.
	Packages map[string]string `yaml:"packages"`
}

// Load reads and validates the manifest at path.
func Load(path string) (*Manifest, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, fmt.Errorf("failed to read manifest %s: %w", path, err)
	}
	return Parse(data)
}

// Parse decodes and validates manifest data. Unknown fields are errors.
func Parse(data []byte) (*Manifest, error) {
	m := &Manifest{}
	dec := yaml.NewDecoder(bytes.NewReader(data))
	dec.KnownFields(true)
	if err := dec.Decode(m); err != nil {
		return nil, fmt.Errorf("failed to parse manifest: %w", err)
	}
	if err := dec.Decode(&struct{}{}); err != io.EOF {
		return nil, errors.New("manifest must be a single YAML document")
	}
	if err := m.validate(); err != nil {
		return nil, err
	}
	return m, nil
}

// validate checks the manifest is complete and safe to act on.
func (m *Manifest) validate() error {
	if m.SchemaVersion != SchemaVersion {
		return fmt.Errorf(
			"unsupported manifest schema_version %d, expected %d", m.SchemaVersion, SchemaVersion)
	}
	if len(m.Binaries) == 0 {
		return errors.New("manifest has no binaries")
	}
	for name, b := range m.Binaries {
		if err := b.validate(); err != nil {
			return fmt.Errorf("binary %s: %w", name, err)
		}
	}
	return nil
}

func (b *Binary) validate() error {
	if err := checkPathSegment(b.Version); err != nil {
		return fmt.Errorf("version: %w", err)
	}
	if b.ReportedVersion == "" || strings.ContainsAny(b.ReportedVersion, " \t\r\n") {
		return fmt.Errorf("reported_version %q must be one non-empty word", b.ReportedVersion)
	}
	// Catches a version bump that did not update reported_version. Only a letters-only suffix
	// such as -fips may differ, so 0.165.1-1 and 0.165.1 do not match 0.165.1-10-fips.
	if !regexp.MustCompile(`^` + regexp.QuoteMeta(b.ReportedVersion) + `(-[a-z]+)?$`).
		MatchString(b.Version) {
		return fmt.Errorf("version %s is not reported_version %s plus an optional letters-only"+
			" suffix", b.Version, b.ReportedVersion)
	}
	for _, platform := range supportedPlatforms {
		if _, ok := b.Packages[platform]; !ok {
			return fmt.Errorf("no package for %s", platform)
		}
	}
	if len(b.Packages) != len(supportedPlatforms) {
		return fmt.Errorf("packages must list exactly %v", supportedPlatforms)
	}
	for platform, pkg := range b.Packages {
		if err := checkPathSegment(pkg); err != nil {
			return fmt.Errorf("package for %s: %w", platform, err)
		}
		// Catches a version bump that did not update the package names.
		if !containsVersion(pkg, b.Version) {
			return fmt.Errorf("package %s does not match version %s", pkg, b.Version)
		}
		// Catches a package listed under the wrong platform.
		goos, goarch, _ := strings.Cut(platform, "-")
		if !strings.Contains(pkg, goos) || !strings.Contains(pkg, goarch) {
			return fmt.Errorf("package %s is not built for %s", pkg, platform)
		}
	}
	return nil
}

// containsVersion reports whether name holds version after a '_' or '-' (or the start) and
// before a '_' or '.' (or the end), so 0.165.1-1 does not match 0.165.1-10 or 0.165.1-1-fips.
func containsVersion(name, version string) bool {
	return regexp.MustCompile(`(^|[_-])` + regexp.QuoteMeta(version) + `([_.]|$)`).
		MatchString(name)
}

// checkPathSegment rejects values that cannot be used as one file or dir name.
func checkPathSegment(s string) error {
	if strings.TrimSpace(s) == "" {
		return errors.New("is empty")
	}
	if s == "." || s == ".." || strings.ContainsAny(s, `/\`) {
		return fmt.Errorf("%q is not a plain file name", s)
	}
	return nil
}

// Binary returns the named binary.
func (m *Manifest) Binary(name string) (Binary, error) {
	b, ok := m.Binaries[name]
	if !ok {
		return Binary{}, fmt.Errorf("binary %s is not in the manifest", name)
	}
	return b, nil
}

// Package returns the package file name for the given os and arch.
func (b *Binary) Package(goos, goarch string) (string, error) {
	pkg, ok := b.Packages[goos+"-"+goarch]
	if !ok {
		return "", fmt.Errorf("no package for %s-%s", goos, goarch)
	}
	return pkg, nil
}

// CheckReportedVersion confirms the --version output of a swapped binary. It is a sanity
// check only: the installed version is the staged releases/<version> dir, because --version
// does not show the -fips suffix.
func (b *Binary) CheckReportedVersion(output string) error {
	firstLine, _, _ := strings.Cut(strings.TrimSpace(output), "\n")
	fields := strings.Fields(firstLine)
	if len(fields) == 0 || fields[len(fields)-1] != b.ReportedVersion {
		return fmt.Errorf(
			"--version output %q does not report %s", strings.TrimSpace(output), b.ReportedVersion)
	}
	return nil
}
