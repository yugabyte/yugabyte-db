/*
 * Copyright (c) YugabyteDB, Inc.
 */

package releaseutil

import (
	"fmt"
	"strings"

	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// The request builders below send only the fields the user named. The server leaves every release
// field it doesn't receive unchanged, so sending a value from the earlier list call would revert a
// concurrent change to it.

// UpdateReleaseFieldsRequest builds the update for "yb-db-version update". A blank string or a nil
// date is a flag that wasn't given; dateMsecs is at least 1000 when set.
func UpdateReleaseFieldsRequest(
	release ybaclient.ResponseRelease,
	state, tag, notes string,
	dateMsecs *int64,
) util.UpdateReleaseRequest {
	req := util.UpdateReleaseRequest{
		Artifacts:    util.KeepReleaseArtifacts(release.GetArtifacts()),
		State:        flagValue(state),
		ReleaseTag:   flagValue(tag),
		ReleaseNotes: flagValue(notes),
	}
	if dateMsecs != nil {
		secs := *dateMsecs / 1000
		req.ReleaseDate = &secs
	}
	return req
}

// AddArchitectureRequest builds the update that adds artifact to release. The server matches each
// artifact in an update to a stored one by platform and architecture and changes the match in
// place, so adding a platform and architecture the release already has would silently change that
// artifact; that is an error that points to "architecture edit".
func AddArchitectureRequest(
	release ybaclient.ResponseRelease,
	artifact util.UpdateReleaseArtifact,
) (util.UpdateReleaseRequest, error) {
	if findArtifact(release.GetArtifacts(), artifact.Platform, artifact.Architecture) != -1 {
		return util.UpdateReleaseRequest{}, fmt.Errorf(
			"YugabyteDB version %s already has an artifact for platform %s%s. "+
				"Use \"yba yb-db-version architecture edit\" to change it",
			release.GetVersion(), artifact.Platform, describeArchitecture(artifact))
	}
	return util.UpdateReleaseRequest{
		Artifacts: append(util.KeepReleaseArtifacts(release.GetArtifacts()), artifact),
	}, nil
}

// EditArchitectureRequest builds the update that sets the SHA256 of the artifact of release with
// the given platform and architecture. A blank sha256 changes nothing.
func EditArchitectureRequest(
	release ybaclient.ResponseRelease,
	platform, architecture, sha256 string,
) (util.UpdateReleaseRequest, error) {
	i := findArtifact(release.GetArtifacts(), platform, architecture)
	if i == -1 {
		return util.UpdateReleaseRequest{}, fmt.Errorf(
			"no architecture: %s of platform: %s found for version: %s",
			architecture, platform, release.GetVersion())
	}
	artifacts := util.KeepReleaseArtifacts(release.GetArtifacts())
	artifacts[i].Sha256 = flagValue(sha256)
	return util.UpdateReleaseRequest{Artifacts: artifacts}, nil
}

// findArtifact returns the index of the artifact with the given platform and architecture, or -1.
// Kubernetes artifacts have no architecture, so only the platform is compared for them.
func findArtifact(artifacts []ybaclient.Artifact, platform, architecture string) int {
	for i, a := range artifacts {
		if !strings.EqualFold(a.GetPlatform(), platform) {
			continue
		}
		if strings.EqualFold(platform, "KUBERNETES") ||
			strings.EqualFold(a.GetArchitecture(), architecture) {
			return i
		}
	}
	return -1
}

func describeArchitecture(artifact util.UpdateReleaseArtifact) string {
	if strings.EqualFold(artifact.Platform, "KUBERNETES") {
		return ""
	}
	return " and architecture " + artifact.Architecture
}

// flagValue returns "" for a blank flag, which the request then leaves out.
func flagValue(s string) string {
	if util.IsEmptyString(s) {
		return ""
	}
	return s
}
