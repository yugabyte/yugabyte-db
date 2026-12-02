/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"errors"
	"fmt"
	"testing"
	"time"

	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
)

// fakeTaskServer serves total tasks, newest first, and records each request
type fakeTaskServer struct {
	total    int
	statuses []string
	requests []ybav2client.TaskPagedQuerySpec
}

func (f *fakeTaskServer) fetch(
	spec ybav2client.TaskPagedQuerySpec,
) (*ybav2client.TaskPagedResp, error) {
	f.requests = append(f.requests, spec)
	offset, limit := int(spec.GetOffset()), int(spec.GetLimit())
	r := &ybav2client.TaskPagedResp{}
	for i := offset; i < offset+limit && i < f.total; i++ {
		status := "Success"
		if len(f.statuses) > 0 {
			status = f.statuses[i%len(f.statuses)]
		}
		uuid := fmt.Sprintf("task-%d", i)
		r.Entities = append(r.Entities, ybav2client.Task{Info: &ybav2client.TaskInfo{
			Uuid: &uuid, Status: &status,
		}})
	}
	r.SetHasNext(offset+limit < f.total)
	return r, nil
}

func newSpec(limit int32) ybav2client.TaskPagedQuerySpec {
	spec := ybav2client.TaskPagedQuerySpec{}
	spec.SetLimit(limit)
	spec.SetOffset(0)
	return spec
}

func TestPageTasksWalksAllPages(t *testing.T) {
	server := &fakeTaskServer{total: 25}
	var got []string
	pages := 0
	count, err := pageTasks(newSpec(10), server.fetch,
		func(page []ybaclient.CustomerTaskData) error {
			pages++
			for _, p := range page {
				got = append(got, p.GetId())
			}
			return nil
		},
		func() error { return nil })
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if count != 25 || len(got) != 25 || pages != 3 {
		t.Fatalf("got count %d, ids %d, pages %d; want 25, 25, 3", count, len(got), pages)
	}
	for i, id := range got {
		if id != fmt.Sprintf("task-%d", i) {
			t.Fatalf("task %d: got %s, a page was skipped or repeated", i, id)
		}
	}
	wantOffsets := []int32{0, 10, 20}
	for i, r := range server.requests {
		if r.GetOffset() != wantOffsets[i] {
			t.Errorf("request %d: offset %d, want %d", i, r.GetOffset(), wantOffsets[i])
		}
	}
}

func TestPageTasksStopsWhenNextDeclines(t *testing.T) {
	server := &fakeTaskServer{total: 25}
	declined := errors.New("command aborted")
	count, err := pageTasks(newSpec(10), server.fetch,
		func([]ybaclient.CustomerTaskData) error { return nil },
		func() error { return declined })
	if !errors.Is(err, declined) {
		t.Fatalf("got error %v, want %v", err, declined)
	}
	if count != 10 || len(server.requests) != 1 {
		t.Fatalf("got count %d after %d requests; want 10 after 1",
			count, len(server.requests))
	}
}

func TestPageTasksStopPagingIsNotAnError(t *testing.T) {
	server := &fakeTaskServer{total: 250}
	count, err := pageTasks(newSpec(100), server.fetch,
		func(page []ybaclient.CustomerTaskData) error {
			for _, p := range page {
				if p.GetId() == "task-120" {
					return errStopPaging
				}
			}
			return nil
		},
		func() error { return nil })
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if count != 200 || len(server.requests) != 2 {
		t.Fatalf("got count %d after %d requests; want 200 after 2",
			count, len(server.requests))
	}
}

func TestPageTasksEmptyPageWithHasNextEnds(t *testing.T) {
	calls := 0
	fetch := func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error) {
		calls++
		r := &ybav2client.TaskPagedResp{}
		r.SetHasNext(true)
		return r, nil
	}
	count, err := pageTasks(newSpec(10), fetch,
		func([]ybaclient.CustomerTaskData) error { return nil },
		func() error { return nil })
	if err != nil || count != 0 || calls != 1 {
		t.Fatalf("got count %d, err %v, calls %d; want 0, nil, 1", count, err, calls)
	}
}

func TestNormalizeTaskStatuses(t *testing.T) {
	got, err := normalizeTaskStatuses(" running, FAILURE ,aborted,")
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	want := []string{"Running", "Failure", "Aborted"}
	if fmt.Sprint(got) != fmt.Sprint(want) {
		t.Fatalf("got %v, want %v", got, want)
	}
	// "Failed" is the support bundle state, not a task state.
	if _, err := normalizeTaskStatuses("failed"); err == nil {
		t.Fatal("want an error for status \"failed\"")
	}
	if got, err := normalizeTaskStatuses(""); err != nil || len(got) != 0 {
		t.Fatalf("empty value: got %v, %v; want no statuses", got, err)
	}
}

func TestParseTaskTime(t *testing.T) {
	cases := []struct {
		in   string
		want string
	}{
		{"2026-11-23T10:00:00Z", "2026-11-23T10:00:00Z"},
		// Offsets are converted to UTC.
		{"2026-11-23T10:00:00+05:30", "2026-11-23T04:30:00Z"},
		{"2026-11-23", "2026-11-23T00:00:00Z"},
	}
	for _, c := range cases {
		got, err := parseTaskTime("created-after", c.in)
		if err != nil {
			t.Fatalf("%s: unexpected error: %v", c.in, err)
		}
		if got.Format(time.RFC3339) != c.want {
			t.Errorf("%s: got %s, want %s", c.in, got.Format(time.RFC3339), c.want)
		}
	}
	if got, err := parseTaskTime("created-after", ""); got != nil || err != nil {
		t.Fatalf("empty value: got %v, %v; want nil, nil", got, err)
	}
	if _, err := parseTaskTime("created-after", "yesterday"); err == nil {
		t.Fatal("want an error for \"yesterday\"")
	}
}

func TestToCustomerTaskDataKeepsListFields(t *testing.T) {
	created := time.Date(2026, 11, 23, 10, 0, 0, 0, time.UTC)
	info := ybav2client.TaskInfo{}
	info.SetUuid("u1")
	info.SetTitle("Created Universe : u")
	info.SetTarget("Universe")
	info.SetTargetUuid("t1")
	info.SetType("Create")
	info.SetTypeName("Create")
	info.SetStatus("Running")
	info.SetPercentComplete(40)
	info.SetCreateTime(created)
	info.SetAbortable(true)
	info.SetRetryable(false)
	info.SetCanRollback(true)
	info.SetOriginalTaskUuid("o1")
	info.SetUserEmail("admin@example.com")
	info.SetCorrelationId("c1")

	got := toCustomerTaskData(ybav2client.Task{Info: &info})
	if got.GetId() != "u1" || got.GetTitle() != "Created Universe : u" ||
		got.GetTarget() != "Universe" || got.GetTargetUUID() != "t1" ||
		got.GetType() != "Create" || got.GetTypeName() != "Create" ||
		got.GetStatus() != "Running" || got.GetPercentComplete() != 40 ||
		!got.GetCreateTime().Equal(created) || !got.GetAbortable() ||
		got.GetRetryable() || !got.GetCanRollback() ||
		got.GetOriginalTaskUUID() != "o1" || got.GetUserEmail() != "admin@example.com" ||
		got.GetCorrelationId() != "c1" {
		t.Fatalf("field lost in conversion: %+v", got)
	}
	if got.CompletionTime != nil {
		t.Fatal("completion time must stay unset for a running task")
	}
}
