// Copyright (c) YugabyteDB, Inc.

package managedbinary

import (
	"os"
	"path"
	"regexp"
	"strings"
	"testing"
)

const (
	bundledManifest = "../../resources/ynp/manifest.yml"
	thirdpartyDeps  = "../../../support/thirdparty-dependencies.txt"
	otelJavaSource  = "../../../src/main/java/com/yugabyte/yw/commissioner/tasks/subtasks/" +
		"ManageOtelCollector.java"
)

func loadBundled(t *testing.T) *Manifest {
	t.Helper()
	m, err := Load(bundledManifest)
	if err != nil {
		t.Fatalf("bundled manifest is invalid: %v", err)
	}
	return m
}

func TestBundledManifestIsValid(t *testing.T) {
	m := loadBundled(t)
	if _, err := m.Binary("otelcol"); err != nil {
		t.Fatal(err)
	}
}

// Every package the manifest names must be downloaded into the bundle.
func TestBundledManifestPackagesAreDownloaded(t *testing.T) {
	data, err := os.ReadFile(thirdpartyDeps)
	if err != nil {
		t.Fatal(err)
	}
	downloaded := map[string]bool{}
	for _, line := range strings.Split(string(data), "\n") {
		line = strings.TrimSpace(line)
		if line != "" && !strings.HasPrefix(line, "#") {
			downloaded[path.Base(line)] = true
		}
	}
	for name, b := range loadBundled(t).Binaries {
		for platform, pkg := range b.Packages {
			if !downloaded[pkg] {
				t.Errorf("%s %s package %s is not in %s", name, platform, pkg, thirdpartyDeps)
			}
		}
	}
}

// Until YBA reads the target from the manifest, its OTEL constant must agree with it.
func TestBundledManifestMatchesYbaOtelVersion(t *testing.T) {
	data, err := os.ReadFile(otelJavaSource)
	if err != nil {
		t.Fatal(err)
	}
	match := regexp.MustCompile(`OtelCollectorVersion\s*=\s*"([^"]+)"`).FindSubmatch(data)
	if match == nil {
		t.Fatalf("OtelCollectorVersion not found in %s", otelJavaSource)
	}
	b, err := loadBundled(t).Binary("otelcol")
	if err != nil {
		t.Fatal(err)
	}
	if b.Version != string(match[1]) {
		t.Errorf("manifest otelcol version %s != YBA OtelCollectorVersion %s",
			b.Version, match[1])
	}
}

const validManifest = `
schema_version: 1
binaries:
  otelcol:
    version: 0.165.1-1-fips
    reported_version: 0.165.1-1
    packages:
      linux-amd64: otelcol-unified_0.165.1-1-fips_linux_amd64.tar.gz
      linux-arm64: otelcol-unified_0.165.1-1-fips_linux_arm64.tar.gz
`

func TestParseValid(t *testing.T) {
	m, err := Parse([]byte(validManifest))
	if err != nil {
		t.Fatal(err)
	}
	b, err := m.Binary("otelcol")
	if err != nil {
		t.Fatal(err)
	}
	pkg, err := b.Package("linux", "arm64")
	if err != nil || pkg != "otelcol-unified_0.165.1-1-fips_linux_arm64.tar.gz" {
		t.Errorf("Package(linux, arm64) = %q, %v", pkg, err)
	}
	if _, err := b.Package("darwin", "arm64"); err == nil {
		t.Error("expected an error for an unsupported platform")
	}
	if _, err := m.Binary("ybc"); err == nil {
		t.Error("expected an error for a binary not in the manifest")
	}
}

func TestParseInvalid(t *testing.T) {
	const (
		amd64Pkg = "otelcol-unified_0.165.1-1-fips_linux_amd64.tar.gz"
		arm64Pkg = "otelcol-unified_0.165.1-1-fips_linux_arm64.tar.gz"
	)
	tests := []struct {
		name    string
		repl    []string // old, new pairs applied in order
		extra   string   // appended after the replacements
		wantErr string
	}{
		{"unknown schema", []string{"schema_version: 1", "schema_version: 2"}, "", "schema_version"},
		{"unknown field", []string{"    version:", "    target:"}, "", "field target not found"},
		{"empty version", []string{"version: 0.165.1-1-fips", "version: ''"}, "", "version: is empty"},
		{"version is a path", []string{"version: 0.165.1-1-fips", "version: ../x"}, "", "not a plain"},
		{"no reported version", []string{"reported_version: 0.165.1-1", "reported_version: ''"},
			"", "one non-empty word"},
		{"reported version has a space",
			[]string{"reported_version: 0.165.1-1", "reported_version: 0.165.1-1 x"},
			"", "one non-empty word"},
		{"version bumped, reported version not",
			[]string{"0.165.1-1-fips", "0.170.0-1-fips"}, "", "optional letters-only suffix"},
		{"build number bumped, reported version not",
			[]string{"version: 0.165.1-1-fips", "version: 0.165.1-10-fips", "1-1-fips_linux",
				"1-10-fips_linux"}, "", "optional letters-only suffix"},
		{"reported version cut short",
			[]string{"reported_version: 0.165.1-1", "reported_version: 0.165.1"},
			"", "optional letters-only suffix"},
		{"missing arch", []string{"      linux-arm64: " + arm64Pkg + "\n", ""},
			"", "no package for linux-arm64"},
		{"typo arch", []string{"linux-arm64:", "linux-aarch64:"}, "", "no package for linux-arm64"},
		{"extra arch", []string{"    packages:\n", "    packages:\n      darwin-arm64: " +
			"otelcol-unified_0.165.1-1-fips_darwin_arm64.tar.gz\n"}, "", "must list exactly"},
		{"version bumped, packages not", []string{"version: 0.165.1-1-fips",
			"version: 0.170.0-1-fips", "reported_version: 0.165.1-1", "reported_version: 0.170.0-1"},
			"", "does not match version"},
		{"non-FIPS version, FIPS packages",
			[]string{"version: 0.165.1-1-fips", "version: 0.165.1-1"}, "", "does not match version"},
		{"version is a prefix of the package version", []string{"version: 0.165.1-1-fips",
			"version: 0.165.1-1", "1-fips_linux", "10_linux"}, "", "does not match version"},
		{"package under the wrong arch",
			[]string{"linux-amd64: " + amd64Pkg, "linux-amd64: " + arm64Pkg}, "", "not built for"},
		{"package is a path", []string{"linux-amd64: otelcol", "linux-amd64: x/otelcol"},
			"", "not a plain"},
		{"second YAML document", nil, "---\nschema_version: 1\n", "single YAML document"},
	}
	for _, tc := range tests {
		t.Run(tc.name, func(t *testing.T) {
			data := validManifest
			for i := 0; i < len(tc.repl); i += 2 {
				changed := strings.ReplaceAll(data, tc.repl[i], tc.repl[i+1])
				if changed == data {
					t.Fatalf("replacement %q did not change the manifest", tc.repl[i])
				}
				data = changed
			}
			data += tc.extra
			_, err := Parse([]byte(data))
			if err == nil || !strings.Contains(err.Error(), tc.wantErr) {
				t.Errorf("Parse() error = %v, want it to contain %q", err, tc.wantErr)
			}
		})
	}
	if _, err := Parse([]byte("schema_version: 1\n")); err == nil {
		t.Error("expected an error for a manifest with no binaries")
	}
}

// The binary prints 0.165.1-1 for the 0.165.1-1-fips package, so the target version must
// never be compared with --version output directly.
func TestCheckReportedVersion(t *testing.T) {
	m, err := Parse([]byte(validManifest))
	if err != nil {
		t.Fatal(err)
	}
	b, _ := m.Binary("otelcol")
	for _, out := range []string{
		"otelcol-custom version 0.165.1-1\n",
		"otelcol-custom version 0.165.1-1\nGODEBUG notice: fips140=on\n",
	} {
		if err := b.CheckReportedVersion(out); err != nil {
			t.Errorf("good --version output %q rejected: %v", out, err)
		}
	}
	if b.Version == b.ReportedVersion {
		t.Error("test data must keep version and reported_version different")
	}
	for _, out := range []string{
		"otelcol-custom version 0.145.0-1", "otelcol-custom version 0.165.1-1-fips", "",
	} {
		if err := b.CheckReportedVersion(out); err == nil {
			t.Errorf("CheckReportedVersion(%q) passed, want an error", out)
		}
	}
}
