/*
 * Copyright (c) YugabyteDB, Inc.
 */

package releaseutil

import (
	"fmt"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// The request builders below send only the fields the user named. The server leaves every release
// field it doesn't receive unchanged, so sending a value from the earlier list call would revert a
// concurrent change to it. The exception is the package_file_id or package_url of each kept
// artifact, which comes from the list call because YBA 2025.2 and earlier match artifacts by it.
// YBA 2026.1 and later save a value that differs, so a change to it between the list call and the
// update is still reverted.

// UpdateReleaseFieldsRequest builds the update for "yb-db-version update". A blank string or a nil
// date is a flag that wasn't given; dateMsecs is at least 1000 when set.
func UpdateReleaseFieldsRequest(
	release ybaclient.ResponseRelease,
	state, tag, notes string,
	dateMsecs *int64,
) util.UpdateReleaseRequest {
	req := util.UpdateReleaseRequest{
		Artifacts:    util.KeepReleaseArtifacts(release.GetArtifacts()),
		State:        util.BlankToEmpty(state),
		ReleaseTag:   util.BlankToEmpty(tag),
		ReleaseNotes: util.BlankToEmpty(notes),
	}
	if dateMsecs != nil {
		secs := *dateMsecs / 1000
		req.ReleaseDate = &secs
	}
	return req
}

// CreateReleaseFieldsRequest builds the body for "yb-db-version create". A blank string or a nil
// date is a flag that wasn't given, so the release is created without it.
func CreateReleaseFieldsRequest(
	version, releaseType, ybType, notes, tag string,
	artifact util.UpdateReleaseArtifact,
	dateMsecs *int64,
) util.CreateReleaseRequest {
	return util.CreateReleaseRequest{
		Version:          version,
		ReleaseType:      releaseType,
		YbType:           ybType,
		Artifacts:        []util.UpdateReleaseArtifact{artifact},
		ReleaseDateMsecs: dateMsecs,
		ReleaseNotes:     util.BlankToEmpty(notes),
		ReleaseTag:       util.BlankToEmpty(tag),
	}
}

// DateMsecsFlag returns the --date-msecs flag, or nil when it wasn't given. A value below 1000
// (1 Jan 1970 00:00:01 UTC) is fatal: the server would store it as 1 Jan 1970.
func DateMsecsFlag(cmd *cobra.Command) *int64 {
	if !cmd.Flags().Changed("date-msecs") {
		return nil
	}
	msecs, err := cmd.Flags().GetInt64("date-msecs")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if msecs < 1000 {
		logrus.Fatal(
			formatter.Colorize(
				fmt.Sprintf(
					"--date-msecs must be at least 1000 (1 Jan 1970 00:00:01 UTC), got %d\n",
					msecs,
				),
				formatter.RedColor,
			))
	}
	logrus.Debug("Setting date-msecs")
	return &msecs
}

// AddArchitectureRequest builds the update that adds artifact to release. YBA 2026.1 and later
// match each artifact in an update to a stored one by platform and architecture and change the
// match in place, so adding a platform and architecture the release already has would silently
// change that artifact; that is an error.
func AddArchitectureRequest(
	release ybaclient.ResponseRelease,
	artifact util.UpdateReleaseArtifact,
) (util.UpdateReleaseRequest, error) {
	if findArtifact(release.GetArtifacts(), artifact.Platform, artifact.Architecture) != -1 {
		return util.UpdateReleaseRequest{}, fmt.Errorf(
			"YugabyteDB version %s already has an artifact for platform %s%s. "+
				"\"yba yb-db-version architecture edit\" can change only its SHA256",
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
	artifacts[i].Sha256 = util.BlankToEmpty(sha256)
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
