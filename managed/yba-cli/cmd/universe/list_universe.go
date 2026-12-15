/*
 * Copyright (c) YugabyteDB, Inc.
 */

package universe

import (
	"os"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/universe"
)

var listUniverseCmd = &cobra.Command{
	Use:     "list",
	Aliases: []string{"ls"},
	GroupID: "action",
	Short:   "List YugabyteDB Anywhere universes",
	Long:    "List YugabyteDB Anywhere universes",
	Example: `yba universe list`,
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		r := listUniverses(cmd, authAPI)

		universeCtx := formatter.Context{
			Command: "list",
			Output:  os.Stdout,
			Format:  universe.NewUniverseFormat(viper.GetString("output")),
		}
		if len(r) < 1 {
			if util.IsOutputType(formatter.TableFormatKey) {
				logrus.Info("No universes found\n")
			} else {
				logrus.Info("[]\n")
			}
			return
		}
		universe.Write(universeCtx, r)

	},
}

// listUniverses reads the universes in one v1 call. With PREVIEW on, the paging flags apply
// on the client: the v2 page has a different model, and one more call per universe would be
// needed to give the v1 output. YBA returns the universes in no fixed order, so the paged
// list is sorted by name.
func listUniverses(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
) []ybaclient.UniverseResp {
	universeListRequest := authAPI.ListUniverses()
	// filter by name and/or by universe code
	universeName, err := cmd.Flags().GetString("name")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}

	if universeName != "" {
		universeListRequest = universeListRequest.Name(universeName)
	}

	r, response, err := universeListRequest.Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Universe", "List")
	}
	if util.IsFeatureFlagEnabled(util.PREVIEW) {
		util.SortByName(r, (*ybaclient.UniverseResp).GetName,
			(*ybaclient.UniverseResp).GetUniverseUUID)
		r = util.ListSlice(cmd, "universes", r)
	}
	return r
}

func init() {
	listUniverseCmd.Flags().SortFlags = false

	listUniverseCmd.Flags().StringP("name", "n", "", "[Optional] Name of the universe.")
	util.AddPreviewPagingFlags(listUniverseCmd, "universes", "", false)
}
