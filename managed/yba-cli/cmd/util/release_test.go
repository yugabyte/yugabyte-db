/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"encoding/json"
	"testing"

	ybaclient "github.com/yugabyte/platform-go-client"
)

// Kept artifacts carry the file ID or URL as well as platform and architecture, because YBA
// 2025.2 and earlier match by file ID or URL and delete a stored artifact that nothing matches.
// sha256 stays out: the list response doesn't have it, and "" would erase the stored checksum.
func TestKeepReleaseArtifactsSendsIdentityWithoutSha256(t *testing.T) {
	artifacts := []ybaclient.Artifact{
		{Platform: "LINUX", Architecture: "x86_64", PackageUrl: "https://example.com/yb.tar.gz"},
		{Platform: "LINUX", Architecture: "aarch64", PackageFileId: "file-uuid", Sha256: "sha"},
		{Platform: "KUBERNETES", PackageUrl: "https://example.com/yb.tgz"},
	}
	got, err := json.Marshal(KeepReleaseArtifacts(artifacts))
	if err != nil {
		t.Fatal(err)
	}
	want := `[{"platform":"LINUX","architecture":"x86_64",` +
		`"package_url":"https://example.com/yb.tar.gz"},` +
		`{"platform":"LINUX","architecture":"aarch64","package_file_id":"file-uuid"},` +
		`{"platform":"KUBERNETES","package_url":"https://example.com/yb.tgz"}]`
	if string(got) != want {
		t.Errorf("got %s, want %s", got, want)
	}
}

func TestKeepReleaseArtifactsNoArtifacts(t *testing.T) {
	got, err := json.Marshal(UpdateReleaseRequest{Artifacts: KeepReleaseArtifacts(nil)})
	if err != nil {
		t.Fatal(err)
	}
	want := `{"artifacts":[]}`
	if string(got) != want {
		t.Errorf("got %s, want %s", got, want)
	}
}

func TestPrintReleaseDate(t *testing.T) {
	if got := PrintReleaseDate(0); got != "" {
		t.Errorf("unset date: got %q, want empty", got)
	}
	want := PrintTime(FromEpochMilli(1700000000123))
	if got := PrintReleaseDate(1700000000123); got != want {
		t.Errorf("got %q, want %q", got, want)
	}
}
