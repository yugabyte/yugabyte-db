/*
 * Copyright (c) YugabyteDB, Inc.
 */

package release

import (
	"fmt"
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/release/releaseutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/release"
)

// updateReleaseCmd represents the ear command
var updateReleaseCmd = &cobra.Command{
	Use:     "update",
	Aliases: []string{"edit"},
	Short:   "Update a YugabyteDB version entry on YugabyteDB Anywhere",
	Long: "Update a YugabyteDB version entry on YugabyteDB Anywhere. " +
		"Run this command after the information provided in the " +
		"\"yba yb-db-version artifact-create <url/upload>\" commands.",
	Example: `yba yb-db-version update --version <version> --state <state>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		releaseutil.VersionValidation(cmd, "update")
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		version, err := cmd.Flags().GetString("version")
		if err != nil {
			util.FatalErr(err)
		}

		releasesListRequest := authAPI.ListNewReleases()

		rList, response, err := releasesListRequest.Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Release", "Create - List Releases")
		}

		requestedReleaseList := make([]ybaclient.ResponseRelease, 0)
		for _, v := range rList {
			if strings.Compare(v.GetVersion(), version) == 0 {
				requestedReleaseList = append(requestedReleaseList, v)
				break
			}
		}

		if len(requestedReleaseList) < 1 {
			util.Fatal(fmt.Sprintf("No YugabyteDB version: %s found", version))
		}

		requestedRelease := requestedReleaseList[0]

		state, err := cmd.Flags().GetString("state")
		if err != nil {
			util.FatalErr(err)
		}
		if !util.IsEmptyString(state) {
			state = strings.ToUpper(state)
			currentState := requestedRelease.GetState()
			if state != currentState && !isActiveDisabledToggle(currentState, state) {
				util.Fatal(fmt.Sprintf(
					"Release state cannot be changed from %s to %s",
					requestedRelease.GetState(),
					state,
				))
			}
			logrus.Debug("Updating state\n")
			requestedRelease.SetState(state)
		}

		tag, err := cmd.Flags().GetString("tag")
		if err != nil {
			util.FatalErr(err)
		}
		if !util.IsEmptyString(tag) {
			logrus.Debug("Updating tag\n")
			requestedRelease.SetReleaseTag(tag)
		}

		if cmd.Flags().Changed("date-msecs") {
			dateMsecs, err := cmd.Flags().GetInt64("date-msecs")
			if err != nil {
				util.FatalErr(err)
			}
			if dateMsecs < 1000 {
				util.Fatal(fmt.Sprintf(
					"--date-msecs must be at least 1000 (1 Jan 1970 00:00:01 UTC), got %d",
					dateMsecs,
				))
			}
			logrus.Debug("Updating date-msecs\n")
			requestedRelease.SetReleaseDateMsecs(dateMsecs)
		}

		notes, err := cmd.Flags().GetString("notes")
		if err != nil {
			util.FatalErr(err)
		}
		if !util.IsEmptyString(notes) {
			logrus.Debug("Updating notes\n")
			requestedRelease.SetReleaseNotes(notes)
		}

		req := util.UpdateReleaseRequest{
			Artifacts:    util.KeepReleaseArtifacts(requestedRelease.GetArtifacts()),
			State:        requestedRelease.GetState(),
			ReleaseTag:   requestedRelease.GetReleaseTag(),
			ReleaseDate:  util.ReleaseDateSecs(requestedRelease.GetReleaseDateMsecs()),
			ReleaseNotes: requestedRelease.GetReleaseNotes(),
		}

		rUpdate, err := authAPI.UpdateNewReleaseRest(requestedRelease.GetReleaseUuid(), req)
		if err != nil {
			util.FatalErr(err)
		}

		if !rUpdate.GetSuccess() {
			util.Fatal(fmt.Sprintf(
				"An error occurred while updating YugabyteDB version %s (%s)",
				formatter.Colorize(version, formatter.GreenColor),
				requestedRelease.GetReleaseUuid()))

		}

		rGet, response, err := authAPI.GetNewRelease(requestedRelease.GetReleaseUuid()).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Release", "Update - Get Release")
		}

		r := util.CheckAndAppend(
			make([]ybaclient.ResponseRelease, 0),
			rGet,
			fmt.Sprintf("An error occurred while updating YugabyteDB version %s (%s)",
				version,
				requestedRelease.GetReleaseUuid()),
		)

		releaseCtx := formatter.Context{
			Command: "update",
			Output:  os.Stdout,
			Format:  release.NewReleaseFormat(viper.GetString("output")),
		}
		release.Write(releaseCtx, r)

	},
}

func isActiveDisabledToggle(from, to string) bool {
	return (from == "ACTIVE" && to == "DISABLED") || (from == "DISABLED" && to == "ACTIVE")
}

func init() {
	updateReleaseCmd.Flags().SortFlags = false

	updateReleaseCmd.Flags().StringP("version", "v", "",
		"[Required] YugabyteDB version to be updated.")
	updateReleaseCmd.MarkFlagRequired("version")

	updateReleaseCmd.Flags().String("state", "",
		"[Optional] Update the state of the release. Allowed values: active, disabled")
	updateReleaseCmd.Flags().String("tag", "",
		"[Optional] Update the release tag")

	updateReleaseCmd.Flags().Int64("date-msecs", 0,
		"[Optional] Update Date in milliseconds since the epoch when the release was created.")

	updateReleaseCmd.Flags().String("notes", "",
		"[Optional] Update the release notes.")

}
