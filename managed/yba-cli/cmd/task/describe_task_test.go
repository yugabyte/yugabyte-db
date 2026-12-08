/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"bytes"
	"encoding/json"
	"errors"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"

	"github.com/spf13/viper"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter/task"
)

const subtaskErr = `Failed to execute task AnsibleConfigureServers {"a":1}, hit error:

 Error occurred. Code: 1.`

// fakeTaskYBA answers the status, failed subtasks and version calls for task t1
func fakeTaskYBA(t *testing.T, status string, statusCode int) *ybaAuthClient.AuthAPIClient {
	t.Helper()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		var body interface{}
		switch {
		case strings.HasSuffix(r.URL.Path, "/app_version"):
			body = map[string]string{"version": "2026.2.0.0-b1"}
		case strings.HasSuffix(r.URL.Path, "/tasks/t1/failed_subtasks"):
			body = map[string]interface{}{"failedSubTasks": []map[string]string{{
				"subTaskType": "AnsibleConfigureServers", "subTaskGroupType": "InstallingSoftware",
				"errorString": subtaskErr,
			}}}
		case strings.HasSuffix(r.URL.Path, "/tasks/t1"):
			if statusCode != http.StatusOK {
				w.WriteHeader(statusCode)
				body = map[string]interface{}{"success": false, "error": "Invalid Task UUID"}
				break
			}
			body = map[string]interface{}{
				"title": "Created Universe : u1", "status": status, "percent": 36.6,
				"details": map[string]interface{}{"taskDetails": []interface{}{}},
			}
		default:
			http.NotFound(w, r)
			return
		}
		_ = json.NewEncoder(w).Encode(body)
	}))
	t.Cleanup(srv.Close)
	u, _ := url.Parse(srv.URL)
	insecure := viper.Get("insecure")
	t.Cleanup(func() { viper.Set("insecure", insecure) })
	viper.Set("insecure", true)
	c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"
	return c
}

func TestDescribeTaskFailedAddsSubtaskErrors(t *testing.T) {
	got, err := describeTask(fakeTaskYBA(t, "Failure", http.StatusOK), "t1")
	if err != nil {
		t.Fatal(err)
	}
	var js bytes.Buffer
	if err := task.WriteDescribe(&js, "json", got); err != nil {
		t.Fatal(err)
	}
	for _, want := range []string{`"id":"t1"`, `"details":`, `"failedSubTasks":[`,
		`"errorString":"Failed to execute task AnsibleConfigureServers`} {
		if !strings.Contains(js.String(), want) {
			t.Errorf("json misses %s: %s", want, js.String())
		}
	}
	var table bytes.Buffer
	if err := task.WriteDescribe(&table, "table", got); err != nil {
		t.Fatal(err)
	}
	out := table.String()
	if !strings.Contains(out, "AnsibleConfigureServers (InstallingSoftware): Error occurred.") ||
		strings.Contains(out, `{"a":1}`) || !strings.Contains(out, "36%") {
		t.Errorf("table: %s", out)
	}
}

func TestDescribeTaskSuccessHasNoSubtasks(t *testing.T) {
	got, err := describeTask(fakeTaskYBA(t, "Success", http.StatusOK), "t1")
	if err != nil {
		t.Fatal(err)
	}
	if _, ok := got["failedSubTasks"]; ok {
		t.Errorf("success task has failedSubTasks: %v", got)
	}
}

func TestDescribeTaskNotFound(t *testing.T) {
	_, err := describeTask(fakeTaskYBA(t, "", http.StatusBadRequest), "t1")
	if !errors.Is(err, ybaAuthClient.ErrTaskNotFound) {
		t.Fatalf("got %v, want ErrTaskNotFound", err)
	}
	_, err = describeTask(fakeTaskYBA(t, "", http.StatusInternalServerError), "t1")
	if err == nil || errors.Is(err, ybaAuthClient.ErrTaskNotFound) {
		t.Fatalf("500: got %v, want a server error", err)
	}
}
