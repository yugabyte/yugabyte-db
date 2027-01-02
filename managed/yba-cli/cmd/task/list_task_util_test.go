/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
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
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/task"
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

// serve serves the paged task API, and the task status as status
func (f *fakeTaskServer) serve(t *testing.T, status string) *httptest.Server {
	return httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		if !strings.HasSuffix(r.URL.Path, "/tasks/page") {
			_, _ = w.Write([]byte(status))
			return
		}
		var spec ybav2client.TaskPagedQuerySpec
		if err := json.NewDecoder(r.Body).Decode(&spec); err != nil {
			t.Error(err)
		}
		resp, _ := f.fetch(spec)
		if err := json.NewEncoder(w).Encode(resp); err != nil {
			t.Error(err)
		}
	}))
}

func newTestClient(t *testing.T, srv *httptest.Server) *ybaAuthClient.AuthAPIClient {
	u, _ := url.Parse(srv.URL)
	insecure := viper.Get("insecure")
	viper.Set("insecure", true)
	c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
	viper.Set("insecure", insecure)
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"
	return c
}

func newPagedListCmd(t *testing.T, args ...string) *cobra.Command {
	cmd := &cobra.Command{}
	cmd.Flags().String("uuid", "", "")
	cmd.Flags().String("universe-name", "", "")
	cmd.Flags().AddFlagSet(newPagedTaskFlags())
	if err := cmd.Flags().Parse(args); err != nil {
		t.Fatal(err)
	}
	return cmd
}

// taskIDs returns the IDs in the JSON task list output
func taskIDs(t *testing.T, out *bytes.Buffer) string {
	var tasks []ybaclient.CustomerTaskData
	if err := json.Unmarshal(out.Bytes(), &tasks); err != nil {
		t.Fatalf("output %q: %v", out.String(), err)
	}
	ids := make([]string, 0, len(tasks))
	for _, tk := range tasks {
		ids = append(ids, tk.GetId())
	}
	return strings.Join(ids, " ")
}

func requestPages(f *fakeTaskServer) string {
	pages := make([]string, 0, len(f.requests))
	for _, r := range f.requests {
		pages = append(pages, fmt.Sprintf("%d+%d", r.GetOffset(), r.GetLimit()))
	}
	return strings.Join(pages, " ")
}

func TestListTasksPaged(t *testing.T) {
	for _, c := range []struct {
		name    string
		total   int
		dropped map[int]bool
		args    []string
		ids     string
		pages   string
	}{
		// The last page asks only for the tasks that the limit needs, so that the cut is at a
		// page end, where the next offset is known.
		{name: "limit over a page", total: 25, args: []string{"--page-size", "10", "--limit",
			"12"}, ids: "task-0 task-1 task-2 task-3 task-4 task-5 task-6 task-7 task-8 " +
			"task-9 task-10 task-11", pages: "0+10 10+2"},
		{name: "limit below the page size asks for only that many", total: 25,
			args: []string{"--page-size", "10", "--offset", "20", "--limit", "3"},
			ids:  "task-20 task-21 task-22", pages: "20+3"},
		{name: "0 lists all", total: 5, args: []string{"--page-size", "2", "--limit", "0"},
			ids: "task-0 task-1 task-2 task-3 task-4", pages: "0+2 2+2 4+2"},
		// The server reads a page, then drops tasks it cannot show. The next page must start
		// after all rows read, or a task repeats; an empty page must not end the list.
		{name: "dropped rows", total: 9, dropped: map[int]bool{2: true, 3: true, 4: true,
			5: true}, args: []string{"--page-size", "3"},
			ids: "task-0 task-1 task-6 task-7 task-8", pages: "0+3 3+3 6+3"},
	} {
		f := &fakeTaskServer{total: c.total, dropped: c.dropped}
		srv := f.serve(t, "{}")
		var out bytes.Buffer
		listTasksPaged(newPagedListCmd(t, c.args...), newTestClient(t, srv),
			formatter.Context{Command: "list", Output: &out, Format: task.NewTaskFormat("json")})
		srv.Close()
		if got := taskIDs(t, &out); got != c.ids {
			t.Errorf("%s: got %q, want %q", c.name, got, c.ids)
		}
		if got := requestPages(f); got != c.pages {
			t.Errorf("%s: pages %q, want %q", c.name, got, c.pages)
		}
	}
}

func TestGetTaskByUUIDPagesUntilFound(t *testing.T) {
	f := &fakeTaskServer{total: 1200}
	srv := f.serve(t, `{"targetUUID":"t1","type":"Create"}`)
	var out bytes.Buffer
	getTaskByUUID(newPagedListCmd(t), newTestClient(t, srv),
		formatter.Context{Command: "list", Output: &out, Format: task.NewTaskFormat("json")},
		"task-700")
	srv.Close()
	if got := taskIDs(t, &out); got != "task-700" {
		t.Errorf("got %q, want task-700", got)
	}
	if got := requestPages(f); got != "0+500 500+500" {
		t.Errorf("pages %q, want 0+500 500+500", got)
	}
	filter := f.requests[0].GetFilter()
	if fmt.Sprint(filter.GetTargetUuidList(), filter.GetTypeList()) != "[t1] [Create]" {
		t.Errorf("filter %+v, want target t1 and type Create", filter)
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
		runListTasks(newPagedListCmd(t), newTestClient(t, srv),
			formatter.Context{Output: io.Discard})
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
