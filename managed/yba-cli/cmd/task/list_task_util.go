/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"errors"
	"fmt"
	"strings"
	"time"

	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// errStopPaging from emit ends pageTasks without an error
var errStopPaging = errors.New("stop paging")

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

// parseTaskTime parses an RFC3339 time or a YYYY-MM-DD date in UTC. A date is the
// start of that day, or its last second for a *-before flag. The server takes whole seconds.
func parseTaskTime(flag, value string) (*time.Time, error) {
	value = strings.TrimSpace(value)
	if value == "" {
		return nil, nil
	}
	if t, err := time.Parse(time.RFC3339, value); err == nil {
		t = t.UTC().Truncate(time.Second)
		return &t, nil
	}
	if t, err := time.Parse(time.DateOnly, value); err == nil {
		if strings.HasSuffix(flag, "-before") {
			t = t.Add(24*time.Hour - time.Second)
		}
		return &t, nil
	}
	return nil, fmt.Errorf("invalid --%s %q, use RFC3339 (2026-11-23T10:00:00Z) "+
		"or YYYY-MM-DD", flag, value)
}

// maxTaskPageSize is the largest limit the v2 paged APIs accept
const maxTaskPageSize = 500

func validatePageSize(size int32) error {
	if size < 1 || size > maxTaskPageSize {
		return fmt.Errorf("--page-size must be from 1 to %d", maxTaskPageSize)
	}
	return nil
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

// pageTasks fetches pages until the last page, or until emit returns an error.
// It returns the number of tasks emitted. The server can drop rows from a page
// after it reads them, so the offset moves by the limit, and an empty page does
// not end the list.
func pageTasks(
	spec ybav2client.TaskPagedQuerySpec,
	fetch func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error),
	emit func([]ybaclient.CustomerTaskData) error,
) (int, error) {
	count := 0
	offset := spec.GetOffset()
	for {
		spec.SetOffset(offset)
		r, err := fetch(spec)
		if err != nil {
			return count, err
		}
		page := make([]ybaclient.CustomerTaskData, 0, len(r.GetEntities()))
		for _, t := range r.GetEntities() {
			page = append(page, toCustomerTaskData(t))
		}
		if len(page) > 0 {
			count += len(page)
			if err := emit(page); err != nil {
				return count, ignoreStopPaging(err)
			}
		}
		if !r.GetHasNext() {
			return count, nil
		}
		offset += spec.GetLimit()
	}
}

// collectTasks reads all pages, or the first limit tasks when limit is above 0
func collectTasks(
	spec ybav2client.TaskPagedQuerySpec,
	fetch func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error),
	limit int,
) ([]ybaclient.CustomerTaskData, error) {
	if limit > 0 && int32(limit) < spec.GetLimit() {
		spec.SetLimit(int32(limit))
	}
	tasks := make([]ybaclient.CustomerTaskData, 0)
	_, err := pageTasks(spec, fetch, func(page []ybaclient.CustomerTaskData) error {
		tasks = append(tasks, page...)
		if limit > 0 && len(tasks) >= limit {
			tasks = tasks[:limit]
			return errStopPaging
		}
		return nil
	})
	return tasks, err
}

func ignoreStopPaging(err error) error {
	if errors.Is(err, errStopPaging) {
		return nil
	}
	return err
}
