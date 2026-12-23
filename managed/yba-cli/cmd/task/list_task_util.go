/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"fmt"
	"slices"
	"strings"
	"time"

	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

func allTaskStatuses() []string {
	return []string{
		util.CreatedTaskStatus,
		util.InitializingTaskStatus,
		util.RunningTaskStatus,
		util.SuccessTaskStatus,
		util.FailureTaskStatus,
		util.UnknownTaskStatus,
		util.AbortTaskStatus,
		util.AbortedTaskStatus,
		util.PausedTaskStatus,
	}
}

// splitCSV splits a comma separated flag value and drops empty items
func splitCSV(value string) []string {
	out := make([]string, 0)
	for _, v := range strings.Split(value, ",") {
		v = strings.TrimSpace(v)
		if v != "" {
			out = append(out, v)
		}
	}
	return out
}

// normalizeTaskStatuses maps statuses to the server enum names, ignoring case.
// The server rejects an unknown or wrongly cased name for the whole request.
func normalizeTaskStatuses(value string) ([]string, error) {
	out := make([]string, 0)
	for _, s := range splitCSV(value) {
		found := false
		for _, allowed := range allTaskStatuses() {
			if strings.EqualFold(s, allowed) {
				out = append(out, allowed)
				found = true
				break
			}
		}
		if !found {
			return nil, fmt.Errorf("invalid task status %q, allowed values: %s",
				s, strings.Join(allTaskStatuses(), ", "))
		}
	}
	return out, nil
}

// parseTaskTime parses an RFC3339 time or a YYYY-MM-DD date in UTC. The server takes whole
// seconds and includes both bounds, so a *-before bound is rounded up: a date becomes the
// start of the next day, and a fraction the next second. A task at exactly that second also
// matches; 23:59:59 instead would miss the tasks in the last fraction of the day.
func parseTaskTime(flag, value string) (*time.Time, error) {
	value = strings.TrimSpace(value)
	if value == "" {
		return nil, nil
	}
	before := strings.HasSuffix(flag, "-before")
	if t, err := time.Parse(time.RFC3339, value); err == nil {
		t = t.UTC()
		if before && !t.Equal(t.Truncate(time.Second)) {
			t = t.Truncate(time.Second).Add(time.Second)
		}
		t = t.Truncate(time.Second)
		return &t, nil
	}
	if t, err := time.Parse(time.DateOnly, value); err == nil {
		if before {
			t = t.Add(24 * time.Hour)
		}
		return &t, nil
	}
	return nil, fmt.Errorf("invalid --%s %q, use RFC3339 (2026-11-23T10:00:00Z) "+
		"or YYYY-MM-DD", flag, value)
}

// toCustomerTaskData converts a v2 task to the v1 shape, so that the table
// and JSON output do not depend on which API was used
func toCustomerTaskData(t ybav2client.Task) ybaclient.CustomerTaskData {
	info := t.GetInfo()
	return ybaclient.CustomerTaskData{
		Abortable:        info.Abortable,
		CanRollback:      info.CanRollback,
		CompletionTime:   info.CompletionTime,
		CorrelationId:    info.CorrelationId,
		CreateTime:       info.CreateTime,
		Id:               info.Uuid,
		OriginalTaskUUID: info.OriginalTaskUuid,
		PercentComplete:  info.PercentComplete,
		Retryable:        info.Retryable,
		Status:           info.Status,
		Target:           info.Target,
		TargetUUID:       info.TargetUuid,
		Title:            info.Title,
		Type:             info.Type,
		TypeName:         info.TypeName,
		UserEmail:        info.UserEmail,
	}
}

// sortTasksNewestFirst sorts tasks by creation time, newest first. Tasks with the same or no
// creation time keep their order.
func sortTasksNewestFirst(tasks []ybaclient.CustomerTaskData) {
	slices.SortStableFunc(tasks, func(a, b ybaclient.CustomerTaskData) int {
		return b.GetCreateTime().Compare(a.GetCreateTime())
	})
}

// taskPages reads the pages of the paged task API, in the v1 task shape
func taskPages(
	spec ybav2client.TaskPagedQuerySpec,
	fetch func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error),
) util.FetchPage[ybaclient.CustomerTaskData] {
	return func(offset, limit int32) ([]ybaclient.CustomerTaskData, bool, error) {
		spec.SetOffset(offset)
		spec.SetLimit(limit)
		r, err := fetch(spec)
		if err != nil {
			return nil, false, err
		}
		page := make([]ybaclient.CustomerTaskData, 0, len(r.GetEntities()))
		for _, t := range r.GetEntities() {
			page = append(page, toCustomerTaskData(t))
		}
		return page, r.GetHasNext(), nil
	}
}
