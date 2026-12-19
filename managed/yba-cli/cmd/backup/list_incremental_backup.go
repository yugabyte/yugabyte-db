/*
 * Copyright (c) YugabyteDB, Inc.
 */

package backup

import (
	"os"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/backup/commonbackupinfo"
)

// listIncrementalBackupsCmd represents the universe backup command
var listIncrementalBackupsCmd = &cobra.Command{
	Use:     "list-increments",
	Short:   "List the incremental backups of a backup",
	Long:    "List incremental backups of YugabyteDB Anywhere universe backup",
	Example: `yba backup list-increments --backup-uuid <backup-uuid>`,
	PreRun: func(cmd *cobra.Command, args []string) {
		backupUUID, err := cmd.Flags().GetString("backup-uuid")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if len(backupUUID) == 0 {
			cmd.Help()
			logrus.Fatalln(
				formatter.Colorize(
					"No backup UUID specified to list incremental backup\n",
					formatter.RedColor,
				),
			)
		}
	},
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()

		backupUUID, err := cmd.Flags().GetString("backup-uuid")
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}

		r := listIncrementalBackups(cmd, authAPI, backupUUID)

		storageConfigListRequest := authAPI.GetListOfCustomerConfig()
		rList, response, err := storageConfigListRequest.Execute()
		if err != nil {
			util.FatalHTTPError(
				response,
				err,
				"Backup",
				"List Incrementals - Get Storage Configuration",
			)
		}

		commonbackupinfo.StorageConfigs = make([]ybaclient.CustomerConfigUI, 0)
		for _, s := range rList {
			if strings.Compare(s.GetType(), util.StorageCustomerConfigType) == 0 {
				commonbackupinfo.StorageConfigs = append(commonbackupinfo.StorageConfigs, s)
			}
		}

		if len(r) > 0 && util.IsOutputType(formatter.TableFormatKey) {
			fullCommonBackupInfoContext := *commonbackupinfo.NewFullCommonBackupInfoContext()
			fullCommonBackupInfoContext.Output = os.Stdout
			fullCommonBackupInfoContext.Format = commonbackupinfo.NewFullCommonBackupInfoFormat(
				viper.GetString("output"))
			for i, cbi := range r {
				fullCommonBackupInfoContext.SetFullCommonBackupInfo(cbi)
				fullCommonBackupInfoContext.Write(i)
			}

			return
		}

		commonBackupInfoCtx := formatter.Context{
			Command: "list",
			Output:  os.Stdout,
			Format:  commonbackupinfo.NewCommonBackupInfoFormat(viper.GetString("output")),
		}
		commonbackupinfo.Write(commonBackupInfoCtx, r)
	},
}

// listIncrementalBackups uses the paged API only when the PREVIEW feature flag is on
func listIncrementalBackups(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	backupUUID string,
) []ybaclient.CommonBackupInfo {
	if util.IsFeatureFlagEnabled(util.PREVIEW) {
		return listIncrementalBackupsPaged(cmd, authAPI, backupUUID)
	}
	listIncrementalBackupRequest := authAPI.ListIncrementalBackups(backupUUID)

	r, response, err := listIncrementalBackupRequest.Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Backup", "List Incrementals")
	}
	return r
}

// listIncrementalBackupsPaged reads the backups of the chain with the v2 paged API, or with
// the v1 call on a YugabyteDB Anywhere that does not have it
func listIncrementalBackupsPaged(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	backupUUID string,
) []ybaclient.CommonBackupInfo {
	paged, version, err := authAPI.CheckValidYBAVersion(ybaAuthClient.YBAMinimumVersion{
		Stable:  util.YBAAllowPagedListMinStableVersion,
		Preview: util.YBAAllowPagedListMinPreviewVersion,
	})
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if !paged {
		if err := util.CheckNoPagingFlags(cmd, version); err != nil {
			logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		r, response, err := authAPI.ListIncrementalBackups(backupUUID).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Backup", "List Incrementals")
		}
		return r
	}

	fetch := func(offset, limit int32) ([]ybaclient.CommonBackupInfo, bool, error) {
		spec := ybav2client.IncrementalBackupPagedQuerySpec{}
		spec.SetOffset(offset)
		spec.SetLimit(limit)
		spec.SetDirection("DESC")
		r, response, err := authAPI.PageListIncrementalBackups(backupUUID).
			IncrementalBackupPagedQuerySpec(spec).Execute()
		if err != nil {
			return nil, false, util.ErrorFromHTTPResponse(
				response, err, "Backup", "List Incrementals")
		}
		backups := make([]ybaclient.CommonBackupInfo, 0, len(r.GetEntities()))
		for _, b := range r.GetEntities() {
			backups = append(backups, toCommonBackupInfo(b))
		}
		return backups, r.GetHasNext(), nil
	}
	return util.ListPages(cmd, "backups", false, fetch, func(b ybaclient.CommonBackupInfo) string {
		return b.GetBackupUUID()
	})
}

// toCommonBackupInfo converts a v2 backup to the v1 shape, so that the output does not
// depend on which API was used
func toCommonBackupInfo(b ybav2client.Backup) ybaclient.CommonBackupInfo {
	spec := b.GetSpec()
	info := b.GetInfo()
	out := ybaclient.CommonBackupInfo{
		BackupUUID:             info.GetUuid(),
		BaseBackupUUID:         info.GetBaseBackupUuid(),
		CompletionTime:         info.CompletionTime,
		CreateTime:             info.CreateTime,
		KmsConfigUUID:          info.GetKmsConfigUuid(),
		ResponseList:           make([]ybaclient.KeyspaceTablesList, 0),
		Sse:                    info.GetSse(),
		State:                  string(info.GetState()),
		StorageConfigUUID:      info.GetStorageConfigUuid(),
		TableByTableBackup:     info.GetTableByTableBackup(),
		TaskUUID:               info.GetTaskUuid(),
		TotalBackupSizeInBytes: info.GetTotalBackupSizeInBytes(),
		UpdateTime:             info.UpdateTime,
	}
	for _, k := range spec.GetKeyspaceTables() {
		kt := ybaclient.KeyspaceTablesList{
			AllTables:          k.GetAllTables(),
			BackupSizeInBytes:  k.GetBackupSizeInBytes(),
			DefaultLocation:    k.GetDefaultLocation(),
			Keyspace:           k.GetKeyspace(),
			PerRegionLocations: make([]ybaclient.RegionLocations, 0),
			TableUUIDList:      append([]string{}, k.GetTableUuidList()...),
			TablesList:         append([]string{}, k.GetTablesList()...),
		}
		for _, l := range k.GetPerRegionLocations() {
			kt.PerRegionLocations = append(kt.PerRegionLocations, ybaclient.RegionLocations{
				HOST_BASE: l.GetHostBase(),
				LOCATION:  l.GetLocation(),
				REGION:    l.GetRegion(),
			})
		}
		if w, ok := k.GetBackupPointInTimeRestoreWindowOk(); ok {
			kt.BackupPointInTimeRestoreWindow = ybaclient.BackupPointInTimeRestoreWindow{
				TimestampRetentionWindowStartMillis: w.GetTimestampRetentionWindowStartMillis(),
				TimestampRetentionWindowEndMillis:   w.GetTimestampRetentionWindowEndMillis(),
			}
		}
		out.ResponseList = append(out.ResponseList, kt)
	}
	return out
}

func init() {
	listIncrementalBackupsCmd.Flags().SortFlags = false
	listIncrementalBackupsCmd.Flags().String("backup-uuid", "",
		"[Required] Base backup uuid to list incremental backups.")
	listIncrementalBackupsCmd.MarkFlagRequired("backup-uuid")
	addPagedIncrementFlags(listIncrementalBackupsCmd)

}

// addPagedIncrementFlags adds the paging flags of the v2 paged API when PREVIEW is on
func addPagedIncrementFlags(cmd *cobra.Command) {
	if !util.IsFeatureFlagEnabled(util.PREVIEW) {
		return
	}
	version := util.HelpVersion(util.YBAAllowPagedListMinStableVersion)
	cmd.Flags().Lookup("backup-uuid").Usage += " On YugabyteDB Anywhere " + version +
		" or later, the UUID of any backup in the chain lists the whole chain."
	util.AddPreviewPagingFlags(cmd, "backups",
		" Needs YugabyteDB Anywhere "+version+" or later.", true)
}
