/*
 * Copyright (c) YugabyteDB, Inc.
 */

package releaseutil

import (
	"encoding/json"
	"testing"

	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// fixtureRelease has every release field set and artifacts that differ only by platform or
// architecture, with Kubernetes first so a selection that ignores --platform picks it.
func fixtureRelease() ybaclient.ResponseRelease {
	r := ybaclient.ResponseRelease{}
	r.SetVersion("2025.1.0.0-b1")
	r.SetState("DISABLED")
	r.SetReleaseTag("beta")
	r.SetReleaseNotes("notes")
	r.SetReleaseDateMsecs(1700000000123)
	r.SetArtifacts([]ybaclient.Artifact{
		{Platform: "KUBERNETES", PackageUrl: "https://example.com/yb.tgz", Sha256: "k8s-sha"},
		{Platform: "LINUX", Architecture: "x86_64", PackageFileId: "file-uuid", Sha256: "x86-sha"},
	})
	return r
}

// Kept artifacts carry platform, architecture and file ID or URL but not sha256, so servers that
// match by either leave them unchanged.
const (
	keptK8s       = `{"platform":"KUBERNETES","package_url":"https://example.com/yb.tgz"`
	keptX86       = `{"platform":"LINUX","architecture":"x86_64","package_file_id":"file-uuid"`
	keptArtifacts = keptK8s + `},` + keptX86 + `}`
)

func marshal(t *testing.T, req util.UpdateReleaseRequest) string {
	t.Helper()
	got, err := json.Marshal(req)
	if err != nil {
		t.Fatal(err)
	}
	return string(got)
}

// The server leaves out-of-request fields unchanged, so a request that names only the flagged
// field leaves every other field of the release as it was.
func TestUpdateReleaseFieldsRequestSendsOnlyNamedFields(t *testing.T) {
	date := int64(1800000000999)
	for _, tc := range []struct {
		name             string
		state, tag, note string
		date             *int64
		want             string
	}{
		{"tag", "", "rc", "", nil, `{"artifacts":[` + keptArtifacts + `],"release_tag":"rc"}`},
		{"state", "ACTIVE", "", "", nil,
			`{"artifacts":[` + keptArtifacts + `],"state":"ACTIVE"}`},
		{"date", "", "", "", &date,
			`{"artifacts":[` + keptArtifacts + `],"release_date":1800000000}`},
		{"blank flags", " ", " ", " ", nil, `{"artifacts":[` + keptArtifacts + `]}`},
	} {
		got := marshal(t,
			UpdateReleaseFieldsRequest(fixtureRelease(), tc.state, tc.tag, tc.note, tc.date))
		if got != tc.want {
			t.Errorf("%s: got %s, want %s", tc.name, got, tc.want)
		}
	}
}

func TestAddArchitectureRequest(t *testing.T) {
	req, err := AddArchitectureRequest(fixtureRelease(), util.UpdateReleaseArtifact{
		Platform:     "LINUX",
		Architecture: "aarch64",
		PackageURL:   "https://example.com/yb.tar.gz",
	})
	if err != nil {
		t.Fatal(err)
	}
	want := `{"artifacts":[` + keptArtifacts + `,{"platform":"LINUX","architecture":"aarch64",` +
		`"package_url":"https://example.com/yb.tar.gz"}]}`
	if got := marshal(t, req); got != want {
		t.Errorf("got %s, want %s", got, want)
	}
}

// The server would change a matching artifact in place, so add refuses an existing pair.
func TestAddArchitectureRequestExisting(t *testing.T) {
	for _, artifact := range []util.UpdateReleaseArtifact{
		{Platform: "LINUX", Architecture: "x86_64", PackageURL: "https://example.com/yb.tar.gz"},
		{Platform: "KUBERNETES", PackageURL: "https://example.com/other.tgz"},
	} {
		if _, err := AddArchitectureRequest(fixtureRelease(), artifact); err == nil {
			t.Errorf("%s %s: got no error", artifact.Platform, artifact.Architecture)
		}
	}
}

func TestEditArchitectureRequest(t *testing.T) {
	for _, tc := range []struct {
		platform, arch, sha256 string
		want                   string
	}{
		{"linux", "x86_64", "new-sha",
			`{"artifacts":[` + keptK8s + `},` + keptX86 + `,"sha256":"new-sha"}]}`},
		{"kubernetes", "", "new-sha",
			`{"artifacts":[` + keptK8s + `,"sha256":"new-sha"},` + keptX86 + `}]}`},
		{"linux", "x86_64", " ", `{"artifacts":[` + keptArtifacts + `]}`},
	} {
		req, err := EditArchitectureRequest(fixtureRelease(), tc.platform, tc.arch, tc.sha256)
		if err != nil {
			t.Fatalf("%s %s: %v", tc.platform, tc.arch, err)
		}
		if got := marshal(t, req); got != tc.want {
			t.Errorf("%s %s: got %s, want %s", tc.platform, tc.arch, got, tc.want)
		}
	}
}

func TestEditArchitectureRequestMissing(t *testing.T) {
	if _, err := EditArchitectureRequest(fixtureRelease(), "linux", "aarch64", "sha"); err == nil {
		t.Error("got no error")
	}
}

// A create without --date-msecs, --tag or --notes leaves them out, so the server stores no date
// rather than 1 Jan 1970; an unset artifact field is left out rather than sent as "".
func TestCreateReleaseFieldsRequestLeavesOutUnsetFields(t *testing.T) {
	date := int64(1800000000999)
	urlArtifact := util.UpdateReleaseArtifact{
		Platform: "LINUX", Architecture: "x86_64", PackageURL: "https://example.com/yb.tgz",
	}
	const head = `{"version":"2025.1.0.0-b1","release_type":"PREVIEW","yb_type":"YBDB",` +
		`"artifacts":[{"platform":"LINUX","architecture":"x86_64",` +
		`"package_url":"https://example.com/yb.tgz"}]`
	for _, tc := range []struct {
		name      string
		tag, note string
		date      *int64
		want      string
	}{
		{"no optional flags", "", "", nil, head + `}`},
		{"blank flags", " ", " ", nil, head + `}`},
		{"all flags", "rc", "notes", &date,
			head + `,"release_date_msecs":1800000000999,"release_notes":"notes","release_tag":"rc"}`},
	} {
		got, err := json.Marshal(CreateReleaseFieldsRequest(
			"2025.1.0.0-b1", "PREVIEW", "YBDB", tc.note, tc.tag, urlArtifact, tc.date))
		if err != nil {
			t.Fatal(err)
		}
		if string(got) != tc.want {
			t.Errorf("%s: got %s, want %s", tc.name, got, tc.want)
		}
	}
}
