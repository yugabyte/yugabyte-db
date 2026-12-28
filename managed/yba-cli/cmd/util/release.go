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
// server stores as 1 Jan 1970 when it is 0. So this body leaves out every unset field; see
// releaseutil for which fields each command sets.
type UpdateReleaseRequest struct {
	Artifacts    []UpdateReleaseArtifact `json:"artifacts"`
	ReleaseDate  *int64                  `json:"release_date,omitempty"`
	ReleaseNotes string                  `json:"release_notes,omitempty"`
	ReleaseTag   string                  `json:"release_tag,omitempty"`
	State        string                  `json:"state,omitempty"`
}

// CreateReleaseRequest is the body of POST /ybdb_release. ybaclient.CreateRelease always sends
// release_date_msecs, which the server stores as 1 Jan 1970 when it is 0, and sends "" for each
// unset artifact field. So this body leaves out every unset field, and a release created without
// a date has none.
type CreateReleaseRequest struct {
	Version          string                  `json:"version"`
	ReleaseType      string                  `json:"release_type"`
	YbType           string                  `json:"yb_type"`
	Artifacts        []UpdateReleaseArtifact `json:"artifacts"`
	ReleaseDateMsecs *int64                  `json:"release_date_msecs,omitempty"`
	ReleaseNotes     string                  `json:"release_notes,omitempty"`
	ReleaseTag       string                  `json:"release_tag,omitempty"`
}

// UpdateReleaseArtifact is an artifact in an update or a create. In an update, YBA 2026.1 and
// later match it to a stored artifact by platform and architecture, and YBA 2025.2 and earlier by
// package_file_id or package_url. Either way the match changes only the fields that are set and
// differ, an unmatched artifact is added, and a stored artifact that nothing matches is deleted.
type UpdateReleaseArtifact struct {
	Platform      string `json:"platform"`
	Architecture  string `json:"architecture,omitempty"`
	PackageFileID string `json:"package_file_id,omitempty"`
	PackageURL    string `json:"package_url,omitempty"`
	Sha256        string `json:"sha256,omitempty"`
}

// PrintReleaseDate formats a release date in milliseconds. The client reads an unset date as 0,
// which prints as empty rather than as 1 Jan 1970.
func PrintReleaseDate(dateMsecs int64) string {
	if dateMsecs == 0 {
		return ""
	}
	return PrintTime(FromEpochMilli(dateMsecs))
}

// KeepReleaseArtifacts lists every artifact of a release so an update leaves them in place. Each
// carries its platform, architecture and the package_file_id or package_url from the list
// response, so the server matches it to the stored artifact and changes nothing. It leaves out
// sha256, which the list response doesn't include. An artifact in S3 or GCS has neither
// package_file_id nor package_url in the list response, so YBA 2025.2 and earlier can't match it;
// UpdateNewReleaseRest refuses to send one to those versions.
func KeepReleaseArtifacts(artifacts []ybaclient.Artifact) []UpdateReleaseArtifact {
	keep := make([]UpdateReleaseArtifact, 0, len(artifacts))
	for _, a := range artifacts {
		keep = append(keep, UpdateReleaseArtifact{
			Platform:      a.GetPlatform(),
			Architecture:  a.GetArchitecture(),
			PackageFileID: a.GetPackageFileId(),
			PackageURL:    a.GetPackageUrl(),
		})
	}
	return keep
}
