/*
 * Copyright (c) YugabyteDB, Inc.
 */

package cluster

import (
	"fmt"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/universe/universeutil"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// resizeNodeCmd is for changing volume size for nodes in the primary cluster
var resizeNodeCmd = &cobra.Command{
	Use:     "smart-resize",
	Aliases: []string{"resize-node"},
	Short: "Edit the Volume size or instance type of " +
		"Primary Cluster nodes in a YugabyteDB Anywhere universe using smart resize.",
	Long: "Edit the volume size or instance type of Primary Cluster nodes " +
		"in a YugabyteDB Anywhere universe using smart resize.",
	Example: `yba universe edit cluster smart-resize \
  -n <universe-name> --volume-size <volume-size>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		universeName, err := cmd.Flags().GetString("name")
		if err != nil {
			util.FatalErr(err)
		}
		if len(universeName) == 0 {
			cmd.Help()
			util.Fatal("No universe name found to edit")
		}

		// Validations before upgrade operation
		skipValidations, err := cmd.Flags().GetBool("skip-validations")
		if err != nil {
			util.FatalErr(err)
		}
		if !skipValidations {
			_, _, err := universeutil.Validations(cmd, util.EditOperation)
			if err != nil {
				util.FatalErr(err)
			}

		}
		err = util.ConfirmCommand(
			fmt.Sprintf("Are you sure you want to trigger "+
				"smart resize of primary cluster nodes %s: %s",
				"universe", universeName),
			viper.GetBool("force"))
		if err != nil {
			util.FatalErr(err)
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI, universe, err := universeutil.Validations(cmd, util.EditOperation)
		if err != nil {
			util.FatalErr(err)
		}
		universeUUID := universe.GetUniverseUUID()
		universeName := universe.GetName()
		universeDetails := universe.GetUniverseDetails()
		clusters := universeDetails.GetClusters()
		if len(clusters) < 1 {
			util.Fatal("No clusters found in universe " + universeName + " (" + universeUUID + ")")
		}

		cluster, primaryIndex := universeutil.MustFindPrimaryCluster(
			clusters, universeName, universeUUID)
		userIntent := cluster.GetUserIntent()
		deviceInfo := userIntent.GetDeviceInfo()

		dedicatedNodes := userIntent.GetDedicatedNodes()
		if dedicatedNodes {
			masterDeviceInfo := userIntent.GetMasterDeviceInfo()
			if cmd.Flags().Changed("dedicated-master-volume-size") {
				masterVolumeSize, err := cmd.Flags().GetInt("dedicated-master-volume-size")
				if err != nil {
					util.FatalErr(err)
				}
				masterDeviceInfo.SetVolumeSize(int32(masterVolumeSize))
				userIntent.SetMasterDeviceInfo(masterDeviceInfo)
			}
			instanceType, err := cmd.Flags().GetString("dedicated-master-instance-type")
			if err != nil {
				util.FatalErr(err)
			}
			if !util.IsEmptyString(instanceType) {
				userIntent.SetMasterInstanceType(instanceType)
			}
		}

		if cmd.Flags().Changed("volume-size") {
			volumeSize, err := cmd.Flags().GetInt("volume-size")
			if err != nil {
				util.FatalErr(err)
			}
			deviceInfo.SetVolumeSize(int32(volumeSize))
		}

		instanceType, err := cmd.Flags().GetString("instance-type")
		if err != nil {
			util.FatalErr(err)
		}
		if !util.IsEmptyString(instanceType) {
			userIntent.SetInstanceType(instanceType)
		}

		userIntent.SetDeviceInfo(deviceInfo)
		cluster.SetUserIntent(userIntent)
		clusters[primaryIndex] = cluster

		masterDelay, err := cmd.Flags().GetInt32("delay-between-master-servers")
		if err != nil {
			util.FatalErr(err)
		}

		tserverDelay, err := cmd.Flags().GetInt32("delay-between-tservers")
		if err != nil {
			util.FatalErr(err)
		}

		req := ybaclient.ResizeNodeParams{
			Clusters:                       clusters,
			UniverseUUID:                   util.GetStringPointer(universeUUID),
			UpgradeOption:                  "Rolling",
			SleepAfterTServerRestartMillis: &tserverDelay,
			SleepAfterMasterRestartMillis:  &masterDelay,
		}

		rEdit, response, err := authAPI.ResizeNode(universeUUID).
			ResizeNodeParams(req).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Universe", "Edit Volume Size of Primary Cluster")
		}

		waitForEditClusterTask(
			authAPI,
			universe.GetName(),
			universe.GetUniverseUUID(),
			rEdit)

	},
}

func init() {
	resizeNodeCmd.Flags().SortFlags = false

	resizeNodeCmd.Flags().String("instance-type", "",
		"[Optional] Instance Type for the universe nodes.")
	resizeNodeCmd.Flags().Int("volume-size", 0,
		"[Optional] The size of each volume in each instance.")

	resizeNodeCmd.Flags().String("dedicated-master-instance-type", "",
		"[Optional] Instance Type for the each master instance. "+
			"Applied only when universe has dedicated master nodes.")
	// if dedicated nodes is set to true
	resizeNodeCmd.Flags().Int("dedicated-master-volume-size", 0,
		"[Optional] The size of each volume in each master instance. "+
			"Applied only when universe has dedicated master nodes.")

	resizeNodeCmd.Flags().Int32("delay-between-master-servers",
		180000, "[Optional] Upgrade delay between Master servers (in miliseconds)."+
			" On a node that runs a Master and a TServer, YBA waits the longer delay."+
			" The CLI always sends this value, so the YBA runtime config"+
			" yb.upgrade.sleep_after_master_restart_ms does not apply.")
	resizeNodeCmd.Flags().Int32("delay-between-tservers",
		180000, "[Optional] Upgrade delay between Tservers (in miliseconds)."+
			" On a node that runs a Master and a TServer, YBA waits the longer delay."+
			" The CLI always sends this value, so the YBA runtime config"+
			" yb.upgrade.sleep_after_tserver_restart_ms does not apply.")

}
