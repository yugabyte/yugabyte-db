/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"fmt"
	"math"
	"net/http"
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
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/task"
)

// pagedOnlyTaskFlags work only with the v2 paged task API
var pagedOnlyTaskFlags = []string{
	"status", "type", "target", "target-uuid", "created-after", "created-before",
	"completed-after", "completed-before", "page-size", "offset", "limit", "direction",
}

var listTaskCmd = &cobra.Command{
	Use:     "list",
	Aliases: []string{"ls"},
	Short:   "List YugabyteDB Anywhere tasks",
	Long: "List YugabyteDB Anywhere tasks, newest first by default. From YugabyteDB Anywhere " +
		util.YBAAllowPagedTaskListMinStableVersion + " (stable) and " +
		util.YBAAllowPagedTaskListMinPreviewVersion + " (preview), the tasks are read in " +
		"pages, and filters for status, type, target and time are available.",
	Example: `yba task list

yba task list --status running

yba task list --universe-name <universe-name> --created-after 2026-11-01

yba task list --status failure,aborted --completed-after 2026-11-22T00:00:00Z --limit 20

yba task list --offset 200 --limit 100

yba task list --uuid <task-uuid>`,
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
		taskCtx := formatter.Context{
			Command: "list",
			Output:  os.Stdout,
			Format:  task.NewTaskFormat(viper.GetString("output")),
		}

		paged, version, err := authAPI.CheckValidYBAVersion(ybaAuthClient.YBAMinimumVersion{
			Stable:  util.YBAAllowPagedTaskListMinStableVersion,
			Preview: util.YBAAllowPagedTaskListMinPreviewVersion,
		})
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if !paged {
			if err := checkNoPagedOnlyFlags(cmd, version); err != nil {
				logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
			}
			listTasksV1(cmd, authAPI, taskCtx)
			return
		}

		if taskUUID := getStringFlag(cmd, "uuid"); taskUUID != "" {
			getTaskByUUID(cmd, authAPI, taskCtx, taskUUID)
			return
		}
		listTasksPaged(cmd, authAPI, taskCtx)
	},
}

// checkNoPagedOnlyFlags fails when a flag needs the paged API, so that an older YBA does
// not silently return an unfiltered list
func checkNoPagedOnlyFlags(cmd *cobra.Command, version string) error {
	for _, f := range pagedOnlyTaskFlags {
		if cmd.Flags().Changed(f) {
			return fmt.Errorf("--%s needs YugabyteDB Anywhere %s (stable) or %s (preview) "+
				"or later; this YugabyteDB Anywhere is %s", f,
				util.YBAAllowPagedTaskListMinStableVersion,
				util.YBAAllowPagedTaskListMinPreviewVersion, version)
		}
	}
	return nil
}

func listTasksPaged(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	taskCtx formatter.Context,
) {
	filter, ok := buildTaskFilter(cmd, authAPI)
	if !ok {
		return
	}

	pageSize, err := cmd.Flags().GetInt32("page-size")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if err := validatePageSize(pageSize); err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	limit, err := cmd.Flags().GetInt("limit")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	offset, err := cmd.Flags().GetInt32("offset")
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if limit < 0 || limit > math.MaxInt32 || offset < 0 {
		logrus.Fatalf(formatter.Colorize(fmt.Sprintf(
			"--limit and --offset must be from 0 to %d\n", math.MaxInt32), formatter.RedColor))
	}
	direction := strings.ToUpper(getStringFlag(cmd, "direction"))
	if direction != "ASC" && direction != "DESC" {
		logrus.Fatalf(formatter.Colorize(
			"--direction must be asc or desc\n", formatter.RedColor))
	}

	spec := ybav2client.TaskPagedQuerySpec{Filter: &filter}
	spec.SetLimit(pageSize)
	spec.SetOffset(offset)
	spec.SetDirection(direction)

	tasks, err := collectTasks(spec, fetchTaskPage(authAPI), limit)
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if len(tasks) == 0 {
		logNoTasks("No tasks found")
		return
	}
	writeTasks(taskCtx, tasks)
}

// listTasksV1 is the list for a YBA without the paged task API
func listTasksV1(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	taskCtx formatter.Context,
) {
	universeName := getStringFlag(cmd, "universe-name")
	listTasksRequest := authAPI.TasksList()
	if universeName != "" {
		r, response, err := authAPI.ListUniverses().Name(universeName).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Task", "List - List Universes")
		}
		if len(r) < 1 {
			logNoTasks("No universes with name " + universeName + " found")
			return
		}
		listTasksRequest = listTasksRequest.UUUID(r[0].GetUniverseUUID())
	}

	r, response, err := listTasksRequest.Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Task", "List")
	}
	if taskUUID := getStringFlag(cmd, "uuid"); taskUUID != "" {
		matched := make([]ybaclient.CustomerTaskData, 0, 1)
		for _, t := range r {
			if strings.Compare(t.GetId(), taskUUID) == 0 {
				matched = append(matched, t)
			}
		}
		r = matched
	}
	// The v1 list is grouped by target. Sort it as the paged list is sorted by default.
	sortTasksNewestFirst(r)

	if len(r) < 1 {
		if universeName != "" {
			logNoTasks("No tasks found in universe " + universeName)
		} else {
			logNoTasks("No tasks found")
		}
		return
	}
	writeTasks(taskCtx, r)
}

func getStringFlag(cmd *cobra.Command, name string) string {
	value, err := cmd.Flags().GetString(name)
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	return strings.TrimSpace(value)
}

func logNoTasks(message string) {
	if util.IsOutputType(formatter.TableFormatKey) {
		logrus.Info(message + "\n")
	} else {
		logrus.Info("[]\n")
	}
}

func writeTasks(taskCtx formatter.Context, tasks []ybaclient.CustomerTaskData) {
	if err := task.Write(taskCtx, tasks); err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
}

// buildTaskFilter returns false when --universe-name matches no universe
func buildTaskFilter(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
) (ybav2client.TaskApiFilter, bool) {
	filter := ybav2client.TaskApiFilter{}

	statuses, err := normalizeTaskStatuses(getStringFlag(cmd, "status"))
	if err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if len(statuses) > 0 {
		filter.SetStatus(statuses)
	}
	if types := splitCSV(getStringFlag(cmd, "type")); len(types) > 0 {
		filter.SetTypeList(types)
	}
	if targets := splitCSV(getStringFlag(cmd, "target")); len(targets) > 0 {
		filter.SetTargetList(targets)
	}

	targetUUIDs := splitCSV(getStringFlag(cmd, "target-uuid"))
	if universeName := getStringFlag(cmd, "universe-name"); universeName != "" {
		r, response, err := authAPI.ListUniverses().Name(universeName).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Task", "List - List Universes")
		}
		if len(r) < 1 {
			logNoTasks("No universes with name " + universeName + " found")
			return filter, false
		}
		targetUUIDs = append(targetUUIDs, r[0].GetUniverseUUID())
	}
	if len(targetUUIDs) > 0 {
		filter.SetTargetUuidList(targetUUIDs)
	}

	for _, f := range []string{
		"created-after", "created-before", "completed-after", "completed-before",
	} {
		t, err := parseTaskTime(f, getStringFlag(cmd, f))
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if t == nil {
			continue
		}
		switch f {
		case "created-after":
			filter.SetDateRangeStart(*t)
		case "created-before":
			filter.SetDateRangeEnd(*t)
		case "completed-after":
			filter.SetCompletionDateRangeStart(*t)
		case "completed-before":
			filter.SetCompletionDateRangeEnd(*t)
		}
	}
	return filter, true
}

func fetchTaskPage(
	authAPI *ybaAuthClient.AuthAPIClient,
) func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error) {
	return func(spec ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error) {
		r, response, err := authAPI.PageListTasks().TaskPagedQuerySpec(spec).Execute()
		if err != nil {
			return nil, util.ErrorFromHTTPResponse(response, err, "Task", "List")
		}
		return r, nil
	}
}

// getTaskByUUID gets one task without listing all tasks. The v1 status call
// gives its target and type. The v2 list, filtered by both on the server,
// gives the task in the same shape as the list output.
func getTaskByUUID(
	cmd *cobra.Command,
	authAPI *ybaAuthClient.AuthAPIClient,
	taskCtx formatter.Context,
	taskUUID string,
) {
	status, response, err := authAPI.GetCustomerTaskStatus(taskUUID).Execute()
	if err != nil {
		// The server returns 400 for an unknown or malformed UUID. As in v1, that is no match.
		if response != nil && (response.StatusCode == http.StatusBadRequest ||
			response.StatusCode == http.StatusNotFound) {
			logNoTasks("No task with UUID " + taskUUID + " found")
			return
		}
		util.FatalHTTPError(response, err, "Task", "List - Get Task Status")
	}
	// As in the v1 list, --universe-name limits the result to the tasks of that universe.
	if universeName := getStringFlag(cmd, "universe-name"); universeName != "" {
		r, response, err := authAPI.ListUniverses().Name(universeName).Execute()
		if err != nil {
			util.FatalHTTPError(response, err, "Task", "List - List Universes")
		}
		targetUUID, _ := status["targetUUID"].(string)
		if len(r) < 1 || !strings.EqualFold(r[0].GetUniverseUUID(), targetUUID) {
			logNoTasks("No task with UUID " + taskUUID + " found in universe " + universeName)
			return
		}
	}

	filter := ybav2client.TaskApiFilter{}
	if targetUUID, ok := status["targetUUID"].(string); ok && targetUUID != "" {
		filter.SetTargetUuidList([]string{targetUUID})
	}
	if taskType, ok := status["type"].(string); ok && taskType != "" {
		filter.SetTypeList([]string{taskType})
	}
	spec := ybav2client.TaskPagedQuerySpec{Filter: &filter}
	spec.SetLimit(maxTaskPageSize)
	spec.SetOffset(0)
	spec.SetDirection("DESC")

	var found *ybaclient.CustomerTaskData
	emit := func(page []ybaclient.CustomerTaskData) error {
		for i := range page {
			if strings.EqualFold(page[i].GetId(), taskUUID) {
				found = &page[i]
				return errStopPaging
			}
		}
		return nil
	}
	if _, err := pageTasks(spec, fetchTaskPage(authAPI), emit); err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if found == nil {
		logNoTasks("No task with UUID " + taskUUID + " found")
		return
	}
	writeTasks(taskCtx, []ybaclient.CustomerTaskData{*found})
}

func init() {
	listTaskCmd.Flags().SortFlags = false

	listTaskCmd.Flags().StringP("uuid", "u", "",
		"[Optional] UUID of the task. Gets this one task. "+
			"Only --universe-name can be used with it.")
	listTaskCmd.Flags().String("universe-name", "",
		"[Optional] The name of the universe whose tasks are to be listed.")

	paged := " Needs YugabyteDB Anywhere " + util.YBAAllowPagedTaskListMinStableVersion +
		" (stable) or " + util.YBAAllowPagedTaskListMinPreviewVersion + " (preview)."
	listTaskCmd.Flags().String("status", "",
		"[Optional] Comma separated list of task statuses. Allowed values: "+
			"created, initializing, running, success, failure, unknown, abort, aborted, paused."+
			paged)
	listTaskCmd.Flags().String("type", "",
		"[Optional] Comma separated list of task types, for example Create,SoftwareUpgrade. "+
			"Case-sensitive."+paged)
	listTaskCmd.Flags().String("target", "",
		"[Optional] Comma separated list of target types, for example Universe,Provider. "+
			"Case-sensitive."+paged)
	listTaskCmd.Flags().String("target-uuid", "",
		"[Optional] Comma separated list of target UUIDs. Not allowed with --universe-name."+
			paged)
	listTaskCmd.Flags().String("created-after", "",
		"[Optional] List tasks created at or after this time. "+
			"Format: RFC3339 (2026-11-23T10:00:00Z) or YYYY-MM-DD (UTC)."+paged)
	listTaskCmd.Flags().String("created-before", "",
		"[Optional] List tasks created at or before this time. "+
			"Format: RFC3339 or YYYY-MM-DD (UTC, includes that day)."+paged)
	listTaskCmd.Flags().String("completed-after", "",
		"[Optional] List tasks completed at or after this time. "+
			"Excludes tasks that are not complete. Format: RFC3339 or YYYY-MM-DD (UTC)."+paged)
	listTaskCmd.Flags().String("completed-before", "",
		"[Optional] List tasks completed at or before this time. "+
			"Excludes tasks that are not complete. "+
			"Format: RFC3339 or YYYY-MM-DD (UTC, includes that day)."+paged)
	listTaskCmd.Flags().Int32("offset", 0,
		"[Optional] Number of tasks to skip from the start of the list. "+
			"For example, --offset 200 --limit 100 lists tasks 201 to 300."+paged)
	listTaskCmd.Flags().Int("limit", 2000,
		"[Optional] Maximum number of tasks to list. The default is the default cap of the "+
			"older list API. 0 lists all tasks."+paged)
	listTaskCmd.Flags().Int32("page-size", 100,
		"[Optional] Number of tasks in one request to YugabyteDB Anywhere, from 1 to 500."+
			paged)
	listTaskCmd.Flags().String("direction", "desc",
		"[Optional] Sort direction by creation time. Allowed values: asc, desc."+paged)

	for _, f := range pagedOnlyTaskFlags {
		listTaskCmd.MarkFlagsMutuallyExclusive("uuid", f)
	}
	listTaskCmd.MarkFlagsMutuallyExclusive("universe-name", "target-uuid")
}
