/*
 * Copyright (c) YugabyteDB, Inc.
 */

package gflags

import (
	"encoding/json"
	"fmt"
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/universe/universeutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// setGflagsUniverseCmd represents the universe set gflags command
var setGflagsUniverseCmd = &cobra.Command{
	Use:   "set",
	Short: "Set gflags for a YugabyteDB Anywhere Universe",
	Long: "Set gflags for a YugabyteDB Anywhere Universe. Refer " +
		"to https://github.com/yugabyte/yugabyte-db/blob/master/managed/yba-cli/templates " +
		"for structure of specific gflags file.",
	Example: `yba universe upgrade gflags set -n <universe-name> \
	--specific-gflags-file-path <file-path>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(universeName) == 0 {
			cmd.Help()
			util.Fatal("No universe name found to upgrade")
		}

		specificGFlagsString, err := cmd.Flags().GetString("specific-gflags")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(specificGFlagsString) {
			filePath, err := cmd.Flags().GetString("specific-gflags-file-path")
			if err != nil {
				util.FatalErr(err)
			}
			if util.IsEmptyString(filePath) {
				util.Fatal("No specific gflags found to upgrade. " +
					"Provide specific-gflags or specific-gflags-file-path")
			}
		}

		// universeutil.Validations before gflags upgrade operation
		skipValidations, err := cmd.Flags().GetBool("skip-validations")
		if err != nil {
			util.FatalErr(err)
		}
		if !skipValidations {
			_, _, err := universeutil.Validations(cmd, util.UpgradeOperation)
			if err != nil {
				util.FatalErr(err)
			}

		}
		dryRun, err := cmd.Flags().GetBool("dry-run")
		if err != nil {
			util.FatalErr(err)
		}
		if !dryRun {
			err = util.ConfirmCommand(
				fmt.Sprintf("Are you sure you want to upgrade Gflags %s: %s",
					util.UniverseType, universeName),
				viper.GetBool("force"))
			if err != nil {
				util.FatalErr(err)
			}
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI, universe, err := universeutil.Validations(cmd, util.UpgradeOperation)
		if err != nil {
			util.FatalErr(err)
		}

		universeName := universe.GetName()
		universeUUID := universe.GetUniverseUUID()
		universeDetails := universe.GetUniverseDetails()
		clusters := universeDetails.GetClusters()
		if len(clusters) < 1 {
			util.Fatal("No clusters found in universe " + universeName + " (" + universeUUID + ")")
		}

		primaryCluster, _ := universeutil.MustFindPrimaryCluster(
			clusters, universeName, universeUUID)

		primaryUserIntent := primaryCluster.GetUserIntent()
		version := primaryUserIntent.GetYbSoftwareVersion()

		var cliSpecificGFlags []util.SpecificGFlagsCLIOutput

		specificGFlagsString, err := cmd.Flags().GetString("specific-gflags")
		if err != nil {
			util.FatalErr(err)
		}
		if util.IsEmptyString(specificGFlagsString) {
			filePath, err := cmd.Flags().GetString("specific-gflags-file-path")
			if err != nil {
				util.FatalErr(err)
			}
			if !util.IsEmptyString(filePath) {
				fileByte, err := os.ReadFile(filePath)
				if err != nil {
					util.FatalErr(err)
				}
				specificGFlagsString = string(fileByte)
			}
		}

		err = json.Unmarshal([]byte(specificGFlagsString), &cliSpecificGFlags)
		if err != nil {
			util.Fatal("Error unmarshaling specific gflags: " + err.Error())
		}

		skipValidations, err := cmd.Flags().GetBool("skip-validations")
		if err != nil {
			util.FatalErr(err)
		}

		if !skipValidations {
			errors := validateGFlags(
				authAPI,
				universeName,
				universeUUID,
				version,
				cliSpecificGFlags,
			)
			if len(errors) > 0 {
				errMessage := "Error validating gflags:"
				for _, err := range errors {
					errMessage = fmt.Sprintf("%s\n%s", errMessage, err)
				}
				errMessage = fmt.Sprintf(
					"%s\nPlease review them and try again. "+
						"If you still wish to proceed, you can bypass validations "+
						"by adding the --skip-validations flag.",
					errMessage,
				)
				util.Fatal(errMessage)
			}
		}

		dryRun, err := cmd.Flags().GetBool("dry-run")
		if err != nil {
			util.FatalErr(err)
		}

		if dryRun {
			logrus.Infof(
				"Dry run for universe %s (%s) gflags is complete\n",
				formatter.Colorize(universeName, formatter.GreenColor),
				universeUUID,
			)
			return
		}

		specificGFlags := make([]ybaclient.SpecificGFlags, 0)
		for _, gflagStructure := range cliSpecificGFlags {
			gflags := gflagStructure.SpecificGFlags
			specificGFlag := ybaclient.SpecificGFlags{
				InheritFromPrimary: gflags.InheritFromPrimary,
				PerProcessFlags: &ybaclient.PerProcessFlags{
					Value: *gflags.PerProcessFlags,
				},
			}

			perAzMap := make(map[string]ybaclient.PerProcessFlags, 0)
			for k, v := range *gflags.PerAZ {
				perAzMap[k] = ybaclient.PerProcessFlags{
					Value: v,
				}
			}
			specificGFlag.PerAZ = &perAzMap

			specificGFlags = append(specificGFlags, specificGFlag)
		}

		for _, gflags := range cliSpecificGFlags {
			isClusterInRequestBodyWithValidUUID := false
			for i := 0; i < len(clusters); i++ {
				clusterUserIntent := clusters[i].GetUserIntent()
				clusterType := clusters[i].GetClusterType()
				clusterUUID := clusters[i].GetUuid()
				if strings.Compare(
					strings.ToUpper(clusterType),
					strings.ToUpper(gflags.ClusterType),
				) == 0 {
					if strings.Compare(clusterUUID, gflags.ClusterUUID) == 0 {
						logrus.Debugf(
							"Updating specific gflags for cluster %s (%s)\n",
							clusterUUID,
							clusterType)
						clusterUserIntent.SetSpecificGFlags(specificGFlags[i])
						clusters[i].SetUserIntent(clusterUserIntent)
						isClusterInRequestBodyWithValidUUID = true
					}
				}
			}
			if !isClusterInRequestBodyWithValidUUID {
				util.Fatal("Cluster " + gflags.ClusterUUID + " (" + gflags.ClusterType +
					")" + " not found in universe")
			}
		}

		upgradeOption, err := cmd.Flags().GetString("upgrade-option")
		if err != nil {
			util.FatalErr(err)
		}

		masterDelay, err := cmd.Flags().GetInt32("delay-between-master-servers")
		if err != nil {
			util.FatalErr(err)
		}

		tserverDelay, err := cmd.Flags().GetInt32("delay-between-tservers")
		if err != nil {
			util.FatalErr(err)
		}

		req := ybaclient.GFlagsUpgradeParams{
			Clusters:                       clusters,
			UpgradeOption:                  upgradeOption,
			SleepAfterTServerRestartMillis: &tserverDelay,
			SleepAfterMasterRestartMillis:  &masterDelay,
			RollMaxBatchSize: universeutil.RollMaxBatchSizeFromFlags(
				cmd,
				upgradeOption,
			),
		}

		rUpgrade, response, err := authAPI.UpgradeGFlags(universeUUID).
			GflagsUpgradeParams(req).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Universe", "Upgrade GFlags")
		}

		logrus.Info(
			fmt.Sprintf("Upgrading universe %s (%s) gflags\n",
				formatter.Colorize(universeName, formatter.GreenColor),
				universeUUID,
			))

		universeutil.WaitForUpgradeUniverseTask(authAPI, universeName, rUpgrade)

	},
}

func init() {
	setGflagsUniverseCmd.Flags().SortFlags = false

	setGflagsUniverseCmd.Flags().String("specific-gflags", "",
		fmt.Sprintf(
			"[Optional] Specific gflags to be set. "+
				"Use the modified output of \"yba universe upgrade gflags get\" command "+
				"as the flag value. Quote the string with single quotes. %s",
			formatter.Colorize("Provide either specific-gflags or specific-gflags-file-path",
				formatter.GreenColor)))

	setGflagsUniverseCmd.Flags().String("specific-gflags-file-path", "",
		fmt.Sprintf(
			"[Optional] Path to modified json output file of"+
				" \"yba universe upgrade gflags get\" command. %s",
			formatter.Colorize(
				"Provide either specific-gflags or specific-gflags-file-path",
				formatter.GreenColor),
		))

	setGflagsUniverseCmd.MarkFlagsMutuallyExclusive("specific-gflags", "specific-gflags-file-path")

	setGflagsUniverseCmd.Flags().String("upgrade-option", "Rolling",
		"[Optional] Upgrade Options, defaults to Rolling. "+
			"Allowed values (case sensitive): Rolling, Non-Rolling (involves DB downtime), Non-Restart")
	setGflagsUniverseCmd.Flags().Int32("delay-between-master-servers",
		180000, "[Optional] Upgrade delay between Master servers (in miliseconds)."+
			" The CLI always sends this value, so the YBA runtime config"+
			" yb.upgrade.sleep_after_master_restart_ms does not apply.")
	setGflagsUniverseCmd.Flags().Int32("delay-between-tservers",
		180000, "[Optional] Upgrade delay between Tservers (in miliseconds)."+
			" The CLI always sends this value, so the YBA runtime config"+
			" yb.upgrade.sleep_after_tserver_restart_ms does not apply.")

	universeutil.AddRollMaxBatchSizeFlags(setGflagsUniverseCmd)

	setGflagsUniverseCmd.Flags().Bool("dry-run", false,
		"[Optional] Only validate the input and do not actually set the GFlags.")

}
