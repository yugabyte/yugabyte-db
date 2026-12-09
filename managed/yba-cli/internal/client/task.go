/*
 * Copyright (c) YugabyteDB, Inc.
 */

package client

import (
	"context"
	"errors"
	"fmt"
	"net/http"
	"os"
	"os/signal"
	"strings"
	"time"

	"github.com/briandowns/spinner"
	"github.com/sirupsen/logrus"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
	"golang.org/x/exp/slices"
)

// GetCustomerTaskStatus fetches the customer task status
func (a *AuthAPIClient) GetCustomerTaskStatus(
	taskUUID string,
) ybaclient.CustomerTasksAPITaskStatusRequest {
	return a.APIClient.CustomerTasksAPI.TaskStatus(a.ctx, a.CustomerUUID, taskUUID)
}

// ListFailedSubtasks fetches the customer failed task status
func (a *AuthAPIClient) ListFailedSubtasks(
	taskUUID string,
) ybaclient.CustomerTasksAPIListFailedSubtasksRequest {
	return a.APIClient.CustomerTasksAPI.ListFailedSubtasks(a.ctx, a.CustomerUUID, taskUUID)
}

// RetryTask triggers retry universe/provider API
func (a *AuthAPIClient) RetryTask(tUUID string) ybaclient.CustomerTasksAPIRetryTaskRequest {
	return a.APIClient.CustomerTasksAPI.RetryTask(a.ctx, a.CustomerUUID, tUUID)
}

// AbortTask triggers abort task API
func (a *AuthAPIClient) AbortTask(tUUID string) ybaclient.CustomerTasksAPIAbortTaskRequest {
	return a.APIClient.CustomerTasksAPI.AbortTask(a.ctx, a.CustomerUUID, tUUID)
}

// TasksList triggers abort task API
func (a *AuthAPIClient) TasksList() ybaclient.CustomerTasksAPITasksListRequest {
	return a.APIClient.CustomerTasksAPI.TasksList(a.ctx, a.CustomerUUID)
}

// PageListTasks fetches one page of customer tasks with the v2 API
func (a *AuthAPIClient) PageListTasks() ybav2client.TaskAPIPageListTasksRequest {
	return a.APIv2Client.TaskAPI.PageListTasks(a.ctx, a.CustomerUUID)
}

// ErrTaskNotFound marks an error from GetTaskStatus for a task that the server does not know
var ErrTaskNotFound = errors.New("task not found")

// GetTaskStatus gets the v1 status of one task. The server returns 400 for an unknown or
// malformed task UUID, so a 400 or 404 error wraps ErrTaskNotFound and the server message.
func (a *AuthAPIClient) GetTaskStatus(taskUUID, operation string) (map[string]interface{}, error) {
	r, response, err := a.GetCustomerTaskStatus(taskUUID).Execute()
	if err == nil {
		return r, nil
	}
	errMessage := util.ErrorFromHTTPResponse(response, err, "Task", operation)
	if response != nil && (response.StatusCode == http.StatusBadRequest ||
		response.StatusCode == http.StatusNotFound) {
		return nil, fmt.Errorf("%w: %w", ErrTaskNotFound, errMessage)
	}
	return nil, errMessage
}

// GetFailedSubtasks gets the failed subtasks of a task, which hold the errors. allowed is
// false on a YBA without the failed subtasks API.
func (a *AuthAPIClient) GetFailedSubtasks(taskUUID string) (
	subtasks []ybaclient.SubtaskData, allowed bool, err error) {
	allowed, _, err = a.failureSubTaskListYBAVersionCheck()
	if err != nil || !allowed {
		return nil, allowed, err
	}
	r, response, err := a.ListFailedSubtasks(taskUUID).Execute()
	if err != nil {
		return nil, true, util.ErrorFromHTTPResponse(response, err, "Task",
			"List Failed Subtasks")
	}
	return r.GetFailedSubTasks(), true, nil
}

func (a *AuthAPIClient) failureSubTaskListYBAVersionCheck() (
	bool, string, error) {
	allowedVersions := YBAMinimumVersion{
		Stable:  util.YBAAllowFailureSubTaskListMinVersion,
		Preview: util.YBAAllowFailureSubTaskListMinVersion,
	}
	allowed, version, err := a.CheckValidYBAVersion(allowedVersions)
	if err != nil {
		return false, "", err
	}
	return allowed, version, err
}

// pausedTaskError ends a wait on a paused task. The server does not count Paused as
// completed, but the task does not change until it is resumed.
func pausedTaskError(taskUUID string) error {
	return fmt.Errorf("task %s is paused, the operation continues only when the task "+
		"is resumed", taskUUID)
}

// WaitForTask waits for state changes for a YugabyteDB Anywhere task
func (a *AuthAPIClient) WaitForTask(taskUUID, message string) error {
	if strings.ToLower(os.Getenv("YBA_CI")) == "true" {
		return a.WaitForTaskCI(taskUUID, message)
	}
	return a.WaitForTaskProgressBar(taskUUID, message)
}

// WaitForTaskCI waits for State change for a YugabyteDB Anywhere task for CI
func (a *AuthAPIClient) WaitForTaskCI(taskUUID, message string) error {
	currentStatus := util.UnknownTaskStatus
	previousStatus := util.UnknownTaskStatus

	timeout := time.After(viper.GetDuration("timeout"))
	checkEveryInSec := time.NewTicker(2 * time.Second)
	for {
		select {
		case <-timeout:

			return fmt.Errorf("wait timeout, operation could still be on-going")
		case <-a.ctx.Done():
			a.stop()
			err := abortAfterCtrlC(taskUUID, a)
			if err != nil {
				return err // Signal that the task was aborted
			}

		case <-checkEveryInSec.C:
			r, response, err := a.GetCustomerTaskStatus(taskUUID).Execute()
			if err != nil {
				errMessage := util.ErrorFromHTTPResponse(response, err, "Wait For Task",
					"Get Task Status")
				return errMessage
			}

			currentStatus = r["status"].(string)
			taskProgressString := fmt.Sprintf("Task \"%s\" completion percentage: %.0f%%",
				r["title"].(string),
				r["percent"].(float64))
			output := fmt.Sprintf("%s: %s", message, currentStatus)

			logrus.Infoln(taskProgressString + "\n")

			subtasksDetailsList := r["details"].(map[string]interface{})["taskDetails"].([]interface{})
			var subtasksStatus string
			for _, task := range subtasksDetailsList {
				taskMap := task.(map[string]interface{})
				subtasksStatus = fmt.Sprintf("%sTitle: \"%s\", Status: \"%s\"; \n",
					subtasksStatus, taskMap["title"].(string), taskMap["state"].(string))
			}
			if subtasksStatus != "" {
				logrus.Debugln(fmt.Sprintf("Subtasks: %s\n", subtasksStatus))
			}

			if currentStatus == util.PausedTaskStatus {
				return pausedTaskError(taskUUID)
			}
			if slices.Contains(util.CompletedTaskStates(), currentStatus) {
				if !slices.Contains(util.ErrorTaskStates(), currentStatus) {
					return nil
				}
				failed, allowed, errF := a.GetFailedSubtasks(taskUUID)
				if errF != nil {
					return errF
				}
				var subtasksFailure string
				if allowed {
					for _, f := range failed {
						subtasksFailure = fmt.Sprintf("%sSubTaskType: \"%s\", Error: \"%s\"; \n",
							subtasksFailure, f.GetSubTaskType(), f.GetErrorString())
					}
				} else {
					subtasksFailure = fmt.Sprintln("Please refer to the YugabyteDB Anywhere Tasks",
						"for description")
				}

				logrus.Info(
					fmt.Sprintf(
						"\nOperation failed. Retry operation with \"%s\" command\n",
						formatter.Colorize(
							fmt.Sprintf("yba task retry --uuid %s", taskUUID),
							formatter.BlueColor,
						),
					))

				if subtasksFailure != "" {
					logrus.Fatalf(
						formatter.Colorize(
							"Operation failed with state: "+currentStatus+", error: "+
								subtasksFailure+"\n", formatter.RedColor))
				}
				logrus.Fatalf(
					formatter.Colorize(
						"Operation failed with state: "+currentStatus+"\n", formatter.RedColor))
			}

			if previousStatus != currentStatus {
				logrus.Info(output + "\n")
			}

		}
	}

}

// WaitForTaskProgressBar waits for State change for a YugabyteDB Anywhere task
func (a *AuthAPIClient) WaitForTaskProgressBar(taskUUID, message string) error {
	currentStatus := util.UnknownTaskStatus
	output := fmt.Sprintf(" %s: %s", message, currentStatus)

	s := spinner.New(spinner.CharSets[36], 300*time.Millisecond)
	s.Color(formatter.GreenColor)
	s.Start()
	s.Suffix = " " + output
	s.FinalMSG = ""
	defer s.Stop()

	timeout := time.After(viper.GetDuration("timeout"))
	checkEveryInSec := time.NewTicker(2 * time.Second)
	for {
		select {
		case <-timeout:

			s.Stop()

			return fmt.Errorf("wait timeout, operation could still be on-going")
		case <-a.ctx.Done():

			s.Stop()
			a.stop()
			err := abortAfterCtrlC(taskUUID, a)
			if err != nil {
				return err // Signal that the task was aborted
			}

		case <-checkEveryInSec.C:
			r, response, err := a.GetCustomerTaskStatus(taskUUID).Execute()
			if err != nil {
				errMessage := util.ErrorFromHTTPResponse(response, err, "Wait For Task",
					"Get Task Status")
				return errMessage
			}

			currentStatus = r["status"].(string)
			taskProgressString := fmt.Sprintf("Task \"%s\" completion percentage: %.0f%%",
				r["title"].(string),
				r["percent"].(float64))
			output = fmt.Sprintf("%s: %s", message, currentStatus)

			output = fmt.Sprintf(" %s [%s]",
				output,
				taskProgressString)

			if currentStatus == util.PausedTaskStatus {
				return pausedTaskError(taskUUID)
			}
			if slices.Contains(util.CompletedTaskStates(), currentStatus) {
				if !slices.Contains(util.ErrorTaskStates(), currentStatus) {
					return nil
				}
				failed, allowed, errF := a.GetFailedSubtasks(taskUUID)
				if errF != nil {
					return errF
				}
				var subtasksFailure string
				if allowed {
					for _, f := range failed {
						subtasksFailure = fmt.Sprintf("%sSubTaskType: \"%s\", Error: \"%s\"; \n",
							subtasksFailure, f.GetSubTaskType(), f.GetErrorString())
					}
				} else {
					subtasksFailure = fmt.Sprintln("Please refer to the YugabyteDB Anywhere Tasks",
						"for description")
				}

				logrus.Info(
					fmt.Sprintf(
						"\nOperation failed. Retry operation with \"%s\" command\n",
						formatter.Colorize(
							fmt.Sprintf("yba task retry --uuid %s", taskUUID),
							formatter.BlueColor,
						),
					))

				if subtasksFailure != "" {
					logrus.Fatalf(
						formatter.Colorize(
							"Operation failed with state: "+currentStatus+", error: "+
								subtasksFailure, formatter.RedColor))
				}
				logrus.Fatalf(
					formatter.Colorize(
						"Operation failed with state: "+currentStatus, formatter.RedColor))
			}

			s.Suffix = output

		}
	}
}

func abortAfterCtrlC(taskUUID string, a *AuthAPIClient) error {
	var stop context.CancelFunc
	a.ctx, stop = signal.NotifyContext(context.Background(), os.Interrupt)
	defer stop()

	logrus.Info("Received interrupt signal, aborting task\n")

	r, response, err := a.AbortTask(taskUUID).Execute()
	if err != nil {
		errMessage := util.ErrorFromHTTPResponse(
			response,
			err,
			"Wait For Task",
			"Abort Task")
		return errMessage
	}
	stop()
	if r.GetSuccess() {
		logrus.Info(fmt.Sprintf("Task %s aborted successfully\n", taskUUID))
		return fmt.Errorf("Task %s aborted by user", taskUUID)
	}
	return fmt.Errorf("Failed to abort task %s\n", taskUUID)
}
