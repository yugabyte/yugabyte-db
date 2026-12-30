/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	ybaclient "github.com/yugabyte/platform-go-client"
)

// UpdateReleaseRequest is the body of PUT /ybdb_release/{uuid}. The server deletes every
// artifact missing from Artifacts and stores every artifact field it receives, so an empty
// string overwrites the stored value. ybaclient.UpdateRelease sends "" for each unset artifact
// field, so it can't be used to keep artifacts unchanged. The server stores a release_date of 0 as
// 1 Jan 1970, so ReleaseDate is nil when the release has no date.
type UpdateReleaseRequest struct {
	Artifacts    []UpdateReleaseArtifact `json:"artifacts"`
	ReleaseDate  *int64                  `json:"release_date,omitempty"`
	ReleaseNotes string                  `json:"release_notes"`
	ReleaseTag   string                  `json:"release_tag"`
	State        string                  `json:"state"`
}

// UpdateReleaseArtifact names an artifact to keep. The server matches it to a stored artifact by
// platform and architecture and leaves that artifact unchanged.
type UpdateReleaseArtifact struct {
	Platform     string `json:"platform"`
	Architecture string `json:"architecture,omitempty"`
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
