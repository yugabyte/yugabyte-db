/*
 * Copyright (c) YugabyteDB, Inc.
 */

package task

import (
	"encoding/json"
	"fmt"
	"io"
	"math"
	"strings"
	"text/tabwriter"

	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

// hitErrorMarker separates the task parameters from the error in a subtask error string
const hitErrorMarker = ", hit error:"

// WriteDescribe writes one task from the v1 task status, with its failed subtasks if any.
// JSON keeps the server fields as they are. Any other output shows the main fields and, for each
// failed subtask, the error without the task parameters.
func WriteDescribe(out io.Writer, output string, t map[string]interface{}) error {
	f := formatter.Format(output)
	if f.IsPrettyJSON() || f.IsJSON() {
		return writeJSON(out, t, f.IsPrettyJSON())
	}

	w := tabwriter.NewWriter(out, 0, 0, 2, ' ', 0)
	fmt.Fprintln(w, formatter.Colorize("General", formatter.GreenColor))
	rows := [][2]string{
		{formatter.UUIDHeader, str(t["id"])},
		{titleHeader, str(t["title"])},
		{formatter.StatusHeader, colorStatus(str(t["status"]))},
		{"Percent Complete", percent(t["percent"])},
		{targetHeader, fmt.Sprintf("%s(%s)", str(t["target"]), str(t["targetUUID"]))},
		{"Type", str(t["type"])},
		{"User", str(t["userEmail"])},
		{createTimeHeader, str(t["createTime"])},
		{completionTimeHeader, str(t["completionTime"])},
		{"Retryable", str(t["retryable"])},
		{"Can Rollback", str(t["canRollback"])},
		{"Abortable", str(t["abortable"])},
		{"Original Task UUID", str(t["originalTaskUUID"])},
	}
	for _, r := range rows {
		fmt.Fprintf(w, "%s\t%s\n", r[0], r[1])
	}
	if err := w.Flush(); err != nil {
		return err
	}

	failed, _ := t["failedSubTasks"].([]ybaclient.SubtaskData)
	if len(failed) == 0 {
		return nil
	}
	fmt.Fprintln(out)
	fmt.Fprintln(out, formatter.Colorize("Failed Subtasks", formatter.GreenColor))
	for _, f := range failed {
		fmt.Fprintf(out, "%s (%s): %s\n", f.GetSubTaskType(), f.GetSubTaskGroupType(),
			subtaskError(f.GetErrorString()))
	}
	return nil
}

func writeJSON(out io.Writer, t map[string]interface{}, pretty bool) error {
	var b []byte
	var err error
	if pretty {
		b, err = json.MarshalIndent(t, "", "  ")
	} else {
		b, err = json.Marshal(t)
	}
	if err != nil {
		return err
	}
	_, err = out.Write(append(b, '\n'))
	return err
}

// subtaskError drops the task parameters that the server puts before the error
func subtaskError(e string) string {
	if i := strings.Index(e, hitErrorMarker); i >= 0 {
		e = e[i+len(hitErrorMarker):]
	}
	return strings.TrimSpace(e)
}

func str(v interface{}) string {
	if v == nil {
		return ""
	}
	return fmt.Sprint(v)
}

// percent rounds down, so an unfinished task never shows 100%
func percent(v interface{}) string {
	if p, ok := v.(float64); ok {
		return fmt.Sprintf("%.0f%%", math.Floor(p))
	}
	return ""
}
