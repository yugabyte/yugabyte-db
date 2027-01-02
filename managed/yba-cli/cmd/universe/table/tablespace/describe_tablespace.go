/*
 * Copyright (c) YugabyteDB, Inc.
 */

package tablespace

import (
	"fmt"
	"os"
	"strings"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/universe/table"
)

var describeTablespaceCmd = &cobra.Command{
	Use:     "describe",
	Aliases: []string{"get"},
	Short:   "Describe a YugabyteDB Anywhere universe tablespace",
	Long:    "Describe a universe tablespace in YugabyteDB Anywhere",
	Example: `yba universe table tablespace describe --name <universe-name> \
	--tablespace-name <tablespace-name>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		universeNameFlag, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(universeNameFlag) == 0 {
			cmd.Help()
			util.Fatal("No universe name found to describe")
		}

		tablespaceNameFlag, err := cmd.Flags().GetString("tablespace-name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(tablespaceNameFlag) == 0 {
			cmd.Help()
			util.Fatal("No tablespace name found to describe")
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		universeListRequest := authAPI.ListUniverses()
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		universeListRequest = universeListRequest.Name(universeName)

		rUniverse, response, err := universeListRequest.Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Table", "Describe - Fetch Universe")
		}

		if len(rUniverse) < 1 {
			util.Fatal(fmt.Sprintf("No universes with name: %s found", universeName))
		}

		universeUUID := rUniverse[0].GetUniverseUUID()

		tablespaceName, err := cmd.Flags().GetString("tablespace-name")
		if err != nil {
			util.FatalErr(err)
		}

		rTablespace, response, err := authAPI.GetAllTableSpaces(universeUUID).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Table", "Describe")
		}

		r := make([]ybaclient.TableSpaceInfo, 0)

		for _, table := range rTablespace {
			if strings.Compare(table.GetName(), tablespaceName) == 0 {
				r = append(r, table)
			}
		}

		if len(r) < 1 {
			util.Fatal(fmt.Sprintf("No tablespace with name: %s found", tablespaceName))
		}

		if len(r) > 0 && util.IsOutputType(formatter.TableFormatKey) {
			fullTableContext := *table.NewFullTablespaceContext()
			fullTableContext.Output = os.Stdout
			fullTableContext.Format = table.NewFullTablespaceFormat(viper.GetString("output"))
			fullTableContext.SetFullTablespace(r[0])
			fullTableContext.Write()
			return
		}

		tablespaceCtx := formatter.Context{
			Command: "describe",
			Output:  os.Stdout,
			Format:  table.NewTableFormat(viper.GetString("output")),
		}
		table.TablespaceWrite(tablespaceCtx, r)

	},
}

func init() {
	describeTablespaceCmd.Flags().SortFlags = false
	describeTablespaceCmd.Flags().String("tablespace-name", "",
		"[Required] The Name of the tablespace to be described.")
	describeTablespaceCmd.MarkFlagRequired("tablespace-name")
}
