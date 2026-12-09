/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	ybaclient "github.com/yugabyte/platform-go-client"
)

// UpdateReleaseRequest is the body of PUT /ybdb_release/{uuid}. The server deletes every
// artifact missing from Artifacts, stores every artifact field it receives, and leaves every
// release field it doesn't receive unchanged. ybaclient.UpdateRelease sends "" for each unset
// artifact field, which overwrites the stored value, and always sends release_date, which the
// server stores as 1 Jan 1970 when it is 0. So this body leaves out every unset field, and a
// command leaves out the release fields it doesn't change, so it doesn't revert a concurrent edit.
type UpdateReleaseRequest struct {
	Artifacts    []UpdateReleaseArtifact `json:"artifacts"`
	ReleaseDate  *int64                  `json:"release_date,omitempty"`
	ReleaseNotes string                  `json:"release_notes,omitempty"`
	ReleaseTag   string                  `json:"release_tag,omitempty"`
	State        string                  `json:"state,omitempty"`
}

// UpdateReleaseArtifact is an artifact in an update. The server matches it to a stored artifact by
// platform and architecture, and changes only the fields that are set; an artifact with only
// platform and architecture is kept unchanged. An unmatched artifact is added.
type UpdateReleaseArtifact struct {
	Platform      string `json:"platform"`
	Architecture  string `json:"architecture,omitempty"`
	PackageFileID string `json:"package_file_id,omitempty"`
	PackageURL    string `json:"package_url,omitempty"`
	Sha256        string `json:"sha256,omitempty"`
}

// ReleaseDateSecs converts a release date in milliseconds to the seconds an update sends. The
// client reads an unset date as 0, and a date under one second from the epoch truncates to 0;
// both return nil so the update leaves the date unset.
func ReleaseDateSecs(dateMsecs int64) *int64 {
	secs := dateMsecs / 1000
	if secs == 0 {
		return nil
	}
	return &secs
}

// PrintReleaseDate formats a release date in milliseconds. The client reads an unset date as 0,
// which prints as empty rather than as 1 Jan 1970.
func PrintReleaseDate(dateMsecs int64) string {
	if dateMsecs == 0 {
		return ""
	}
	return PrintTime(FromEpochMilli(dateMsecs))
}

// KeepReleaseArtifacts lists every artifact of a release so an update leaves them in place.
func KeepReleaseArtifacts(artifacts []ybaclient.Artifact) []UpdateReleaseArtifact {
	keep := make([]UpdateReleaseArtifact, 0, len(artifacts))
	for _, a := range artifacts {
		keep = append(keep, UpdateReleaseArtifact{
			Platform:     a.GetPlatform(),
			Architecture: a.GetArchitecture(),
		})
	}
	return keep
}
