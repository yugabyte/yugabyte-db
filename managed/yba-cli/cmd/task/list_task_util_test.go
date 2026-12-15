/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"fmt"
	"io"
	"math"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"
	"time"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybaclient "github.com/yugabyte/platform-go-client"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// fakeTaskServer serves total tasks, newest first, and records each request
type fakeTaskServer struct {
	total    int
	statuses []string
	dropped  map[int]bool
	requests []ybav2client.TaskPagedQuerySpec
}

func (f *fakeTaskServer) fetch(
	spec ybav2client.TaskPagedQuerySpec,
) (*ybav2client.TaskPagedResp, error) {
	f.requests = append(f.requests, spec)
	offset, limit := int(spec.GetOffset()), int(spec.GetLimit())
	r := &ybav2client.TaskPagedResp{}
	for i := offset; i < offset+limit && i < f.total; i++ {
		if f.dropped[i] {
			continue
		}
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
		})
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
		})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if count != 200 || len(server.requests) != 2 {
		t.Fatalf("got count %d after %d requests; want 200 after 2",
			count, len(server.requests))
	}
}

// The server reads limit rows, then drops tasks it cannot show. The next page must
// start after all rows read, or a task repeats; an empty page must not end the list.
func TestPageTasksSkipsDroppedRows(t *testing.T) {
	server := &fakeTaskServer{total: 9, dropped: map[int]bool{2: true, 3: true, 4: true, 5: true}}
	var got []string
	count, err := pageTasks(newSpec(3), server.fetch,
		func(page []ybaclient.CustomerTaskData) error {
			for _, p := range page {
				got = append(got, p.GetId())
			}
			return nil
		})
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	want := "[task-0 task-1 task-6 task-7 task-8]"
	if fmt.Sprint(got) != want || count != 5 {
		t.Fatalf("got %v (count %d), want %s", got, count, want)
	}
}

func TestCollectTasksLimit(t *testing.T) {
	server := &fakeTaskServer{total: 25}
	got, err := collectTasks(newSpec(10), server.fetch, 12)
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if len(got) != 12 || got[11].GetId() != "task-11" || len(server.requests) != 2 {
		t.Fatalf("got %d tasks after %d requests; want 12 after 2", len(got),
			len(server.requests))
	}
	// A limit below the page size asks for only that many.
	server = &fakeTaskServer{total: 25}
	got, err = collectTasks(newSpec(10), server.fetch, 3)
	if err != nil || len(got) != 3 || server.requests[0].GetLimit() != 3 {
		t.Fatalf("got %d tasks, limit %d, err %v; want 3, 3, nil", len(got),
			server.requests[0].GetLimit(), err)
	}
	// The first page starts at the offset.
	server = &fakeTaskServer{total: 25}
	spec := newSpec(10)
	spec.SetOffset(20)
	got, err = collectTasks(spec, server.fetch, 3)
	if err != nil || len(got) != 3 || got[0].GetId() != "task-20" {
		t.Fatalf("got %v, err %v; want task-20 to task-22", got, err)
	}
	// 0 lists all tasks.
	server = &fakeTaskServer{total: 25}
	if got, err = collectTasks(newSpec(10), server.fetch, 0); err != nil || len(got) != 25 {
		t.Fatalf("got %d tasks, err %v; want 25, nil", len(got), err)
	}
}

// A task created while the pages are read moves the rows down by one.
func TestCollectTasksDropsRepeatedTasks(t *testing.T) {
	calls := 0
	fetch := func(spec ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error) {
		calls++
		r := &ybav2client.TaskPagedResp{}
		ids := [][]string{{"a", "b"}, {"b", "c"}}[calls-1]
		for _, id := range ids {
			id := id
			r.Entities = append(r.Entities,
				ybav2client.Task{Info: &ybav2client.TaskInfo{Uuid: &id}})
		}
		r.SetHasNext(calls == 1)
		return r, nil
	}
	got, err := collectTasks(newSpec(2), fetch, 0)
	if err != nil || len(got) != 3 {
		t.Fatalf("got %d tasks, err %v; want 3 (a, b, c)", len(got), err)
	}
}

func TestPageTasksOffsetOverflow(t *testing.T) {
	spec := newSpec(500)
	spec.SetOffset(math.MaxInt32 - 100)
	fetch := func(ybav2client.TaskPagedQuerySpec) (*ybav2client.TaskPagedResp, error) {
		r := &ybav2client.TaskPagedResp{}
		r.SetHasNext(true)
		return r, nil
	}
	_, err := pageTasks(spec, fetch, func([]ybaclient.CustomerTaskData) error { return nil })
	if err == nil {
		t.Fatal("got no error; want an offset overflow error")
	}
}

func TestCheckNoPagedOnlyFlags(t *testing.T) {
	cmd := &cobra.Command{}
	cmd.Flags().AddFlagSet(listTaskCmd.Flags())
	cmd.Flags().AddFlagSet(newPagedTaskFlags())
	if err := checkNoPagedOnlyFlags(cmd, "2025.2.0.0-b1"); err != nil {
		t.Fatalf("no flags: unexpected error: %v", err)
	}
	if err := cmd.Flags().Set("universe-name", "u1"); err != nil {
		t.Fatal(err)
	}
	if err := checkNoPagedOnlyFlags(cmd, "2025.2.0.0-b1"); err != nil {
		t.Fatalf("--universe-name works on v1: unexpected error: %v", err)
	}
	if err := cmd.Flags().Set("status", "failure"); err != nil {
		t.Fatal(err)
	}
	if err := checkNoPagedOnlyFlags(cmd, "2025.2.0.0-b1"); err == nil {
		t.Fatal("--status on an old YBA: got no error")
	}
}

func TestPagedTaskFlagsNeedPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		cmd := &cobra.Command{}
		cmd.Flags().String("uuid", "", "")
		cmd.Flags().String("universe-name", "", "")
		addPagedTaskFlags(cmd)
		for _, f := range pagedOnlyTaskFlags {
			if got := cmd.Flags().Lookup(f) != nil; got != (preview == "true") {
				t.Errorf("YBA_FF_PREVIEW=%q: --%s present = %v", preview, f, got)
			}
		}
	}
}

func TestValidatePageSize(t *testing.T) {
	for _, size := range []int32{1, 500} {
		if err := validatePageSize(size); err != nil {
			t.Errorf("%d: unexpected error: %v", size, err)
		}
	}
	for _, size := range []int32{0, -1, 501} {
		if err := validatePageSize(size); err == nil {
			t.Errorf("%d: want an error", size)
		}
	}
}

func TestNormalizeTaskStatuses(t *testing.T) {
	got, err := normalizeTaskStatuses(" running, FAILURE ,aborted,paused")
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	want := []string{"Running", "Failure", "Aborted", "Paused"}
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
		// The server takes whole seconds.
		{"2026-11-23T10:00:00.5Z", "2026-11-23T10:00:00Z"},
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
	// A *-before bound rounds up, so it includes the whole day or second.
	for _, f := range []string{"created-before", "completed-before"} {
		for in, want := range map[string]string{
			"2026-11-23":             "2026-11-24T00:00:00Z",
			"2026-11-23T10:00:00.5Z": "2026-11-23T10:00:01Z",
			"2026-11-23T10:00:00Z":   "2026-11-23T10:00:00Z",
		} {
			got, err := parseTaskTime(f, in)
			if err != nil || got.Format(time.RFC3339Nano) != want {
				t.Errorf("%s %s: got %v, %v; want %s", f, in, got, err, want)
			}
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

func TestSortTasksNewestFirst(t *testing.T) {
	at := func(id string, h int) ybaclient.CustomerTaskData {
		c := time.Date(2026, 12, 1, h, 0, 0, 0, time.UTC)
		return ybaclient.CustomerTaskData{Id: &id, CreateTime: &c}
	}
	noTime := "none"
	// Grouped by target, as the v1 list returns it.
	tasks := []ybaclient.CustomerTaskData{
		at("a1", 1), at("a3", 3), {Id: &noTime}, at("b2", 2), at("b4", 4),
	}
	sortTasksNewestFirst(tasks)
	got := make([]string, 0, len(tasks))
	for _, tk := range tasks {
		got = append(got, tk.GetId())
	}
	if want := "[b4 a3 b2 a1 none]"; fmt.Sprint(got) != want {
		t.Fatalf("got %v, want %s", got, want)
	}
}

func TestRunListTasksUsesPagedAPIOnlyWithPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		var calls []string
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			calls = append(calls, r.Method+" "+r.URL.Path)
			w.Header().Set("Content-Type", "application/json")
			switch {
			case strings.HasSuffix(r.URL.Path, "/app_version"):
				_, _ = w.Write([]byte(`{"version":"2026.2.0.0-b1"}`))
			case strings.HasSuffix(r.URL.Path, "/tasks_list"):
				_, _ = w.Write([]byte(`[]`))
			case strings.HasSuffix(r.URL.Path, "/tasks/page"):
				_, _ = w.Write([]byte(`{"entities":[],"hasNext":false,"hasPrev":false}`))
			default:
				http.NotFound(w, r)
			}
		}))
		u, _ := url.Parse(srv.URL)
		insecure := viper.Get("insecure")
		viper.Set("insecure", true)
		c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
		viper.Set("insecure", insecure)
		if err != nil {
			t.Fatal(err)
		}
		c.CustomerUUID = "c1"
		cmd := &cobra.Command{}
		cmd.Flags().String("uuid", "", "")
		cmd.Flags().String("universe-name", "", "")
		cmd.Flags().AddFlagSet(newPagedTaskFlags())

		runListTasks(cmd, c, formatter.Context{Output: io.Discard})
		srv.Close()

		got := strings.Join(calls, ", ")
		usedPaged := strings.Contains(got, "/tasks/page")
		usedV1 := strings.Contains(got, "/tasks_list")
		if preview == "true" && (!usedPaged || usedV1) {
			t.Errorf("preview on: calls %q; want the paged API only", got)
		}
		if preview == "" && (usedPaged || !usedV1 || strings.Contains(got, "app_version")) {
			t.Errorf("preview off: calls %q; want only the v1 list", got)
		}
	}
}
