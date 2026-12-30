/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"errors"
	"fmt"
	"os"
	"slices"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/task"
)

var describeTaskCmd = &cobra.Command{
	Use:     "describe",
	Aliases: []string{"get"},
	Short:   "Describe a YugabyteDB Anywhere task",
	Long: "Describe a YugabyteDB Anywhere task. For a failed or aborted task, " +
		"it also shows the error of each failed subtask.",
	Example: `yba task describe --uuid <task-uuid>`,
	Run: func(cmd *cobra.Command, args []string) {
		authAPI := ybaAuthClient.NewAuthAPIClientAndCustomer()
		taskUUID := strings.TrimSpace(util.MaybeGetFlagString(cmd, "uuid"))
		if taskUUID == "" {
			logrus.Fatal(formatter.Colorize("--uuid cannot be empty\n", formatter.RedColor))
		}
		t, err := describeTask(authAPI, taskUUID)
		if errors.Is(err, ybaAuthClient.ErrTaskNotFound) {
			logrus.Fatal(formatter.Colorize(
				fmt.Sprintf("No task with UUID %s found (%s)\n", taskUUID, err.Error()),
				formatter.RedColor))
		}
		if err != nil {
			logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if err := task.WriteDescribe(os.Stdout, viper.GetString("output"), t); err != nil {
			logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
	},
}

// describeTask gets the task status. The v1 status call has the details on every YBA
// version. For a failed or aborted task, it adds the failed subtasks, which hold the errors.
// If they cannot be read, it warns and still returns the status.
func describeTask(
	authAPI *ybaAuthClient.AuthAPIClient,
	taskUUID string,
) (map[string]interface{}, error) {
	t, err := authAPI.GetTaskStatus(taskUUID, "Describe")
	if err != nil {
		return nil, err
	}
	// The status has no UUID field
	t["id"] = taskUUID
	status, _ := t["status"].(string)
	if !slices.Contains(util.ErrorTaskStates(), status) {
		return t, nil
	}
	failed, allowed, err := authAPI.GetFailedSubtasks(taskUUID)
	if err != nil {
		logrus.Warn(formatter.Colorize(
			"Could not get the failed subtasks: "+err.Error()+"\n", formatter.YellowColor))
		return t, nil
	}
	if allowed {
		t["failedSubTasks"] = failed
	}
	return t, nil
}

func init() {
	describeTaskCmd.Flags().SortFlags = false
	describeTaskCmd.Flags().StringP("uuid", "u", "",
		"[Required] The UUID of the task to be described.")
	describeTaskCmd.MarkFlagRequired("uuid")
}
