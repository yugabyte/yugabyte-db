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

// errStopPaging from emit or next ends pageTasks without an error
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

// parseTaskTime parses an RFC3339 time or a YYYY-MM-DD date (UTC midnight)
func parseTaskTime(flag, value string) (*time.Time, error) {
	value = strings.TrimSpace(value)
	if value == "" {
		return nil, nil
	}
	for _, layout := range []string{time.RFC3339, time.DateOnly} {
		if t, err := time.Parse(layout, value); err == nil {
			t = t.UTC()
			return &t, nil
		}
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

// pageTasks fetches pages until the last page, or until emit or next returns
// an error. It returns the number of tasks emitted.
func pageTasks(
	spec ybav2client.TaskPagedQuerySpec,
	fetch func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error),
	emit func([]ybaclient.CustomerTaskData) error,
	next func() error,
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
		// An empty page with has_next set would loop forever.
		if len(page) == 0 {
			return count, nil
		}
		count += len(page)
		if err := emit(page); err != nil {
			return count, ignoreStopPaging(err)
		}
		if !r.GetHasNext() {
			return count, nil
		}
		if err := next(); err != nil {
			return count, ignoreStopPaging(err)
		}
		offset += int32(len(page))
	}
}

func ignoreStopPaging(err error) error {
	if errors.Is(err, errStopPaging) {
		return nil
	}
	return err
}
