/*
 * Copyright (c) YugabyteDB, Inc.
 */

package releaseutil

import (
	"fmt"
	"strings"

	"github.com/spf13/cobra"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

// IsCommandAllowed checks if the user is allowed to use the yb-db-version command.
func IsCommandAllowed(authAPI *ybaAuthClient.AuthAPIClient) {
	allowed, version, err := authAPI.NewReleaseYBAVersionCheck()
	if err != nil {
		util.FatalErr(err)
	}

	if !allowed {
		util.Fatal(fmt.Sprintf(
			"YugabyteDB Anywhere version %s does not support yb-db-version commands."+
				" Upgrade to stable version %s.\n",
			version,
			util.YBAAllowNewReleaseMinStableVersion,
		))
	}
}

// VersionValidation validates the version flag
func VersionValidation(cmd *cobra.Command, operation string) string {
	version, err := cmd.Flags().GetString("version")
	if err != nil {
		util.FatalErr(err)
	}
	if util.IsEmptyString(version) {
		cmd.Help()
		util.Fatal(fmt.Sprintf("No version found to %s.", operation))
	}
	return version
}

// AddArchValidation validates the add arch command
func AddArchValidation(cmd *cobra.Command) {
	fileID, err := cmd.Flags().GetString("file-id")
	if err != nil {
		util.FatalErr(err)
	}
	url, err := cmd.Flags().GetString("url")
	if err != nil {
		util.FatalErr(err)
	}
	if util.IsEmptyString(fileID) && util.IsEmptyString(url) {
		cmd.Help()
		util.Fatal("One of file-id or url needed found to add architecture.")
	}

	platform, err := cmd.Flags().GetString("platform")
	if err != nil {
		util.FatalErr(err)
	}
	if strings.Compare("LINUX", strings.ToUpper(platform)) == 0 {
		architecture, err := cmd.Flags().GetString("arch")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(architecture) {
			cmd.Help()
			util.Fatal("No architecture found when platform is Linux.")
		}
	}
}

// EditArchValidation validates the edit arch command
func EditArchValidation(cmd *cobra.Command) {
	platform, err := cmd.Flags().GetString("platform")
	if err != nil {
		util.FatalErr(err)
	}
	if strings.Compare("LINUX", strings.ToUpper(platform)) == 0 {
		architecture, err := cmd.Flags().GetString("arch")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(architecture) {
			cmd.Help()
			util.Fatal("No architecture found when platform is Linux.")
		}
	}
}
