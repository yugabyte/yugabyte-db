/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"encoding/json"
	"testing"

	ybaclient "github.com/yugabyte/platform-go-client"
)

func TestKeepReleaseArtifactsSendsOnlyPlatformAndArchitecture(t *testing.T) {
	artifacts := []ybaclient.Artifact{
		{Platform: "LINUX", Architecture: "x86_64", PackageUrl: "https://example.com/yb.tar.gz"},
		{Platform: "LINUX", Architecture: "aarch64", PackageFileId: "file-uuid"},
		{Platform: "KUBERNETES", PackageUrl: "https://example.com/yb.tgz"},
	}
	got, err := json.Marshal(KeepReleaseArtifacts(artifacts))
	if err != nil {
		t.Fatal(err)
	}
	want := `[{"platform":"LINUX","architecture":"x86_64"},` +
		`{"platform":"LINUX","architecture":"aarch64"},` +
		`{"platform":"KUBERNETES"}]`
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

func TestUpdateReleaseRequestReleaseDate(t *testing.T) {
	for _, tc := range []struct {
		dateMsecs int64
		want      string
	}{
		{0, `{"artifacts":[]}`},
		{999, `{"artifacts":[]}`},
		{-999, `{"artifacts":[]}`},
		{1700000000123, `{"artifacts":[],"release_date":1700000000}`},
	} {
		got, err := json.Marshal(UpdateReleaseRequest{
			Artifacts:   KeepReleaseArtifacts(nil),
			ReleaseDate: ReleaseDateSecs(tc.dateMsecs),
		})
		if err != nil {
			t.Fatal(err)
		}
		if string(got) != tc.want {
			t.Errorf("date %d: got %s, want %s", tc.dateMsecs, got, tc.want)
		}
	}
}

// architecture add and edit send kept artifacts with platform and architecture only, the new or
// edited artifact with only its set fields, and no release fields.
func TestUpdateReleaseRequestArtifactsOnly(t *testing.T) {
	artifacts := append(
		KeepReleaseArtifacts([]ybaclient.Artifact{
			{Platform: "LINUX", Architecture: "x86_64", PackageFileId: "file-uuid"},
		}),
		UpdateReleaseArtifact{
			Platform:     "LINUX",
			Architecture: "aarch64",
			PackageURL:   "https://example.com/yb.tar.gz",
		})
	artifacts[0].Sha256 = "abc"
	got, err := json.Marshal(UpdateReleaseRequest{Artifacts: artifacts})
	if err != nil {
		t.Fatal(err)
	}
	want := `{"artifacts":[{"platform":"LINUX","architecture":"x86_64","sha256":"abc"},` +
		`{"platform":"LINUX","architecture":"aarch64",` +
		`"package_url":"https://example.com/yb.tar.gz"}]}`
	if string(got) != want {
		t.Errorf("got %s, want %s", got, want)
	}
}

func TestUpdateReleaseRequestReleaseFields(t *testing.T) {
	got, err := json.Marshal(UpdateReleaseRequest{
		Artifacts:    KeepReleaseArtifacts(nil),
		ReleaseNotes: "notes",
		ReleaseTag:   "tag",
		State:        "DISABLED",
	})
	if err != nil {
		t.Fatal(err)
	}
	want := `{"artifacts":[],"release_notes":"notes","release_tag":"tag","state":"DISABLED"}`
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
