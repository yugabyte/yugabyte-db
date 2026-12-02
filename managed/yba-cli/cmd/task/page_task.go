/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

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
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/task"
)

var pageTaskCmd = &cobra.Command{
	Use:   "page",
	Short: "List YugabyteDB Anywhere tasks one page at a time, with filters",
	Long: "List YugabyteDB Anywhere tasks one page at a time, newest first, " +
		"with filters for status, type, target and time. Uses the v2 paged task API, " +
		"available from YugabyteDB Anywhere " + util.YBAAllowPagedTaskListMinStableVersion +
		" (stable) and " + util.YBAAllowPagedTaskListMinPreviewVersion + " (preview).",
	Example: `yba task list page --status running

yba task list page --universe-name <universe-name> --created-after 2026-11-01 --force

yba task list page --status failure,aborted --completed-after 2026-11-22T00:00:00Z

yba task list page --uuid <task-uuid>`,
	Run: func(cmd *cobra.Command, args []string) {
		viper.BindPFlag("force", cmd.Flags().Lookup("force"))
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
		authAPI.CheckValidYBAVersionForCommand(
			"task list page",
			util.YBAAllowPagedTaskListMinStableVersion,
			util.YBAAllowPagedTaskListMinPreviewVersion,
		)

		taskCtx := formatter.Context{
			Command: "list",
			Output:  os.Stdout,
			Format:  task.NewTaskFormat(viper.GetString("output")),
		}

		if taskUUID := getStringFlag(cmd, "uuid"); taskUUID != "" {
			getTaskByUUID(authAPI, taskCtx, taskUUID)
			return
		}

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
		direction := strings.ToUpper(getStringFlag(cmd, "direction"))
		if direction != "ASC" && direction != "DESC" {
			logrus.Fatalf(formatter.Colorize(
				"--direction must be asc or desc\n", formatter.RedColor))
		}

		spec := ybav2client.TaskPagedQuerySpec{Filter: &filter}
		spec.SetLimit(pageSize)
		spec.SetOffset(0)
		spec.SetDirection(direction)

		force := viper.GetBool("force")
		tasks := make([]ybaclient.CustomerTaskData, 0)
		emit := func(page []ybaclient.CustomerTaskData) error {
			if force {
				tasks = append(tasks, page...)
				return nil
			}
			return task.Write(taskCtx, page)
		}
		next := func() error {
			return util.ConfirmCommand("List more entries", force)
		}

		count, err := pageTasks(spec, fetchTaskPage(authAPI), emit, next)
		if err != nil {
			logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if count == 0 {
			logNoTasks("No tasks found")
			return
		}
		if force {
			writeTasks(taskCtx, tasks)
			return
		}
		if util.IsOutputType(formatter.TableFormatKey) {
			logrus.Info("No more tasks present\n")
		}
	},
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
			util.FatalHTTPError(response, err, "Task", "Page - List Universes")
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
			return nil, util.ErrorFromHTTPResponse(response, err, "Task", "Page")
		}
		return r, nil
	}
}

// getTaskByUUID gets one task without listing all tasks. The v1 status call
// gives its target and type. The v2 list, filtered by both on the server,
// gives the task in the same shape as the list output.
func getTaskByUUID(
	authAPI *ybaAuthClient.AuthAPIClient,
	taskCtx formatter.Context,
	taskUUID string,
) {
	status, response, err := authAPI.GetCustomerTaskStatus(taskUUID).Execute()
	if err != nil {
		util.FatalHTTPError(response, err, "Task", "Page - Get Task Status")
	}

	filter := ybav2client.TaskApiFilter{}
	if targetUUID, ok := status["targetUUID"].(string); ok && targetUUID != "" {
		filter.SetTargetUuidList([]string{targetUUID})
	}
	if taskType, ok := status["type"].(string); ok && taskType != "" {
		filter.SetTypeList([]string{taskType})
	}
	spec := ybav2client.TaskPagedQuerySpec{Filter: &filter}
	spec.SetLimit(50)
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
	next := func() error { return nil }

	if _, err := pageTasks(spec, fetchTaskPage(authAPI), emit, next); err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	if found == nil {
		logNoTasks("No task with UUID " + taskUUID + " found")
		return
	}
	writeTasks(taskCtx, []ybaclient.CustomerTaskData{*found})
}

func writeTasks(taskCtx formatter.Context, tasks []ybaclient.CustomerTaskData) {
	if err := task.Write(taskCtx, tasks); err != nil {
		logrus.Fatalf(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
}

func init() {
	pageTaskCmd.Flags().SortFlags = false

	pageTaskCmd.Flags().StringP("uuid", "u", "",
		"[Optional] UUID of the task. Gets this one task; other filters are not allowed.")

	pageTaskCmd.Flags().String("status", "",
		"[Optional] Comma separated list of task statuses. Allowed values: "+
			"created, initializing, running, success, failure, unknown, abort, aborted.")
	pageTaskCmd.Flags().String("type", "",
		"[Optional] Comma separated list of task types, for example Create,SoftwareUpgrade. "+
			"Case-sensitive.")
	pageTaskCmd.Flags().String("target", "",
		"[Optional] Comma separated list of target types, for example Universe,Provider. "+
			"Case-sensitive.")
	pageTaskCmd.Flags().String("universe-name", "",
		"[Optional] Name of the universe whose tasks are to be listed. "+
			"Not allowed with --target-uuid.")
	pageTaskCmd.Flags().String("target-uuid", "",
		"[Optional] Comma separated list of target UUIDs.")
	pageTaskCmd.Flags().String("created-after", "",
		"[Optional] List tasks created at or after this time. "+
			"Format: RFC3339 (2026-11-23T10:00:00Z) or YYYY-MM-DD (UTC).")
	pageTaskCmd.Flags().String("created-before", "",
		"[Optional] List tasks created at or before this time. "+
			"Format: RFC3339 or YYYY-MM-DD (UTC, includes that day).")
	pageTaskCmd.Flags().String("completed-after", "",
		"[Optional] List tasks completed at or after this time. "+
			"Excludes tasks that are not complete. Format: RFC3339 or YYYY-MM-DD (UTC).")
	pageTaskCmd.Flags().String("completed-before", "",
		"[Optional] List tasks completed at or before this time. "+
			"Excludes tasks that are not complete. "+
			"Format: RFC3339 or YYYY-MM-DD (UTC, includes that day).")
	pageTaskCmd.Flags().Int32("page-size", 10,
		"[Optional] Number of tasks in one page, from 1 to 500.")
	pageTaskCmd.Flags().String("direction", "desc",
		"[Optional] Sort direction by creation time. Allowed values: asc, desc.")
	pageTaskCmd.Flags().BoolP("force", "f", false,
		"[Optional] List all pages without a prompt, for non-interactive usage.")

	for _, f := range []string{
		"status", "type", "target", "universe-name", "target-uuid", "created-after",
		"created-before", "completed-after", "completed-before", "page-size", "direction",
	} {
		pageTaskCmd.MarkFlagsMutuallyExclusive("uuid", f)
	}
	pageTaskCmd.MarkFlagsMutuallyExclusive("universe-name", "target-uuid")
}
