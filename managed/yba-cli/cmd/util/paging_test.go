/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"bytes"
	"fmt"
	"math"
	"strings"
	"testing"

	"github.com/spf13/cobra"
)

// fakeServer pages over rows. It drops the rows in drop from a page after it reads the
// page, as a server that filters rows after the query does.
type fakeServer struct {
	rows  []string
	drop  map[string]bool
	calls [][2]int32
}

func (s *fakeServer) fetch(offset, limit int32) ([]string, bool, error) {
	s.calls = append(s.calls, [2]int32{offset, limit})
	end := int(offset) + int(limit)
	if end > len(s.rows) {
		end = len(s.rows)
	}
	page := []string{}
	for _, r := range s.rows[min(int(offset), len(s.rows)):end] {
		if !s.drop[r] {
			page = append(page, r)
		}
	}
	return page, end < len(s.rows), nil
}

func rows(n int) []string {
	out := make([]string, n)
	for i := range out {
		out[i] = fmt.Sprintf("r%02d", i)
	}
	return out
}

func id(s string) string { return s }

// With a row dropped from the first page, moving the offset by the returned count would read
// r09 twice. Moving it by the page size reads every other row once.
func TestCollectPagesMovesOffsetByPageSize(t *testing.T) {
	s := &fakeServer{rows: rows(25), drop: map[string]bool{"r03": true}}
	got, _, err := CollectPages(PageOptions{PageSize: 10}, s.fetch, id)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 24 || got[3] != "r04" || got[23] != "r24" {
		t.Errorf("got %d rows: %v", len(got), got)
	}
	want := [][2]int32{{0, 10}, {10, 10}, {20, 10}}
	if fmt.Sprint(s.calls) != fmt.Sprint(want) {
		t.Errorf("calls %v, want %v", s.calls, want)
	}
}

func TestCollectPagesOffsetAndLimit(t *testing.T) {
	s := &fakeServer{rows: rows(25)}
	got, _, err := CollectPages(PageOptions{Offset: 5, Limit: 12, PageSize: 10}, s.fetch, id)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 12 || got[0] != "r05" || got[11] != "r16" {
		t.Errorf("got %v", got)
	}
	// A limit below the page size asks for only that many rows.
	s = &fakeServer{rows: rows(25)}
	_, _, err = CollectPages(PageOptions{Limit: 3, PageSize: 10}, s.fetch, id)
	if err != nil || fmt.Sprint(s.calls) != "[[0 3]]" {
		t.Errorf("small limit: calls %v err %v", s.calls, err)
	}
	// 0 lists all rows.
	s = &fakeServer{rows: rows(25)}
	if got, _, err = CollectPages(PageOptions{PageSize: 10}, s.fetch, id); len(got) != 25 {
		t.Errorf("no limit: got %d rows, err %v; want 25", len(got), err)
	}
}

// A row added at the top while the pages are read moves r09 to the next page.
func TestCollectPagesDropsRepeatedRows(t *testing.T) {
	s := &fakeServer{rows: rows(20)}
	added := false
	fetch := func(offset, limit int32) ([]string, bool, error) {
		page, more, err := s.fetch(offset, limit)
		if !added {
			s.rows = append([]string{"new"}, s.rows...)
			added = true
		}
		return page, more, err
	}
	got, _, err := CollectPages(PageOptions{PageSize: 10}, fetch, id)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 20 || got[9] != "r09" || got[10] != "r10" {
		t.Errorf("got %v", got)
	}
}

func TestPageEachStopsBeforeOffsetOverflow(t *testing.T) {
	fetch := func(offset, limit int32) ([]string, bool, error) {
		return []string{fmt.Sprint(offset)}, true, nil
	}
	err := PageEach(math.MaxInt32-5, 10, fetch, func([]string) error { return nil })
	if err == nil {
		t.Error("expected an offset overflow error")
	}
}

// An empty page does not end the list, and ErrStopPaging ends it without an error.
func TestPageEachEmptyPageAndStop(t *testing.T) {
	s := &fakeServer{rows: rows(30), drop: map[string]bool{}}
	for _, r := range rows(10) {
		s.drop[r] = true
	}
	pages := 0
	err := PageEach(0, 10, s.fetch, func(page []string) error {
		pages++
		if page[0] == "r20" {
			return ErrStopPaging
		}
		return nil
	})
	if err != nil || pages != 2 || len(s.calls) != 3 {
		t.Errorf("err %v, %d pages, %d calls; want nil, 2, 3", err, pages, len(s.calls))
	}
}

func TestGetPageOptionsRanges(t *testing.T) {
	for _, c := range []struct {
		flag, value string
		ok          bool
	}{
		{"page-size", "1", true}, {"page-size", "500", true}, {"page-size", "0", false},
		{"page-size", "501", false}, {"offset", "-1", false}, {"limit", "-1", false},
	} {
		cmd := &cobra.Command{}
		cmd.Flags().AddFlagSet(NewPagingFlags("items", DefaultListLimit, "", "", true))
		if err := cmd.Flags().Set(c.flag, c.value); err != nil {
			t.Fatal(err)
		}
		o, err := GetPageOptions(cmd)
		if (err == nil) != c.ok {
			t.Errorf("--%s %s: err %v, want ok %v", c.flag, c.value, err, c.ok)
		}
		if c.ok && o.Limit != DefaultListLimit {
			t.Errorf("--%s %s: limit %d, want %d", c.flag, c.value, o.Limit, DefaultListLimit)
		}
	}
}

func TestLimitNoteOnlyWhenGiven(t *testing.T) {
	u := NewPagingFlags("items", DefaultListLimit, "", "", false).Lookup("limit").Usage
	if strings.Contains(u, "older list API") {
		t.Errorf("--limit help without a limit note: %q", u)
	}
	u = NewPagingFlags("items", DefaultListLimit, "Why. ", "", false).Lookup("limit").Usage
	if !strings.Contains(u, "list. Why. 0 lists") {
		t.Errorf("--limit help with a limit note: %q", u)
	}
}

// A fetch that filters on the client keeps the full page size for a small limit.
func TestCollectPagesFilteredFetch(t *testing.T) {
	s := &fakeServer{rows: rows(25)}
	o := PageOptions{Limit: 1, PageSize: 10, FilteredFetch: true}
	_, _, err := CollectPages(o, s.fetch, id)
	if err != nil || fmt.Sprint(s.calls) != "[[0 10]]" {
		t.Errorf("calls %v err %v", s.calls, err)
	}
}

// matchFetch keeps the rows that start with prefix, as a client-side name filter does
func matchFetch(s *fakeServer, prefix string) FetchPage[string] {
	return func(offset, limit int32) ([]string, bool, error) {
		page, more, err := s.fetch(offset, limit)
		out := []string{}
		for _, r := range page {
			if strings.HasPrefix(r, prefix) {
				out = append(out, r)
			}
		}
		return out, more, err
	}
}

// With a client-side filter, --offset counts matched rows, not server rows.
func TestCollectPagesFilteredFetchOffsetCountsMatches(t *testing.T) {
	s := &fakeServer{rows: []string{"gcp-1", "gcp-2", "aws-1", "aws-2", "aws-3"}}
	o := PageOptions{Offset: 1, Limit: 1, PageSize: 2, FilteredFetch: true}
	got, next, err := CollectPages(o, matchFetch(s, "aws"), id)
	if err != nil || fmt.Sprint(got) != "[aws-2]" || next != 2 {
		t.Errorf("got %v next %d err %v; want [aws-2] 2 nil", got, next, err)
	}
	if s.calls[0][0] != 0 {
		t.Errorf("first call at offset %d; want 0", s.calls[0][0])
	}
	s = &fakeServer{rows: []string{"gcp-1", "gcp-2", "aws-1", "aws-2", "aws-3"}}
	o = PageOptions{Offset: 2, Limit: 1, PageSize: 2, FilteredFetch: true}
	got, next, _ = CollectPages(o, matchFetch(s, "aws"), id)
	if fmt.Sprint(got) != "[aws-3]" || next != 0 {
		t.Errorf("last match: got %v next %d; want [aws-3] 0", got, next)
	}
}

// next is above 0 only when the limit leaves rows out.
func TestCollectPagesReportsCut(t *testing.T) {
	for _, c := range []struct {
		total, limit int
		more         bool
	}{{25, 10, true}, {25, 25, false}, {25, 0, false}, {25, 30, false}, {25, 3, true}} {
		s := &fakeServer{rows: rows(c.total)}
		o := PageOptions{Limit: c.limit, PageSize: 10}
		got, next, err := CollectPages(o, s.fetch, id)
		want := c.limit
		if c.limit == 0 || c.limit > c.total {
			want = c.total
		}
		if err != nil || len(got) != want || (next > 0) != c.more {
			t.Errorf("total %d limit %d: got %d next %d err %v; want %d %v", c.total, c.limit,
				len(got), next, err, want, c.more)
		}
	}
}

// The --offset in the note is the next server offset, so that rows the server dropped or
// rows read twice do not make the next run list rows again.
func TestCollectPagesNextOffsetAfterDroppedRows(t *testing.T) {
	s := &fakeServer{rows: rows(30), drop: map[string]bool{"r03": true, "r04": true}}
	got, next, err := CollectPages(PageOptions{Limit: 10, PageSize: 10}, s.fetch, id)
	if err != nil || len(got) != 10 || got[9] != "r11" || next != 12 {
		t.Fatalf("got %v next %d err %v; want r00 to r11 without r03 r04, next 12",
			got, next, err)
	}
	got, _, _ = CollectPages(PageOptions{Offset: int32(next), Limit: 1, PageSize: 10}, s.fetch,
		id)
	if fmt.Sprint(got) != "[r12]" {
		t.Errorf("next run: got %v, want [r12]", got)
	}
	// A row added on top moves r01 to the second page. It is listed once, and the next
	// offset still counts it.
	pages := map[int32][]string{0: {"r00", "r01"}, 2: {"r01", "r02"}, 4: {"r03", "r04"}}
	fetch := func(offset, limit int32) ([]string, bool, error) {
		return pages[offset][:limit], true, nil
	}
	got, next, _ = CollectPages(PageOptions{Limit: 4, PageSize: 2}, fetch, id)
	if fmt.Sprint(got) != "[r00 r01 r02 r03]" || next != 5 {
		t.Errorf("repeated row: got %v next %d; want [r00 r01 r02 r03] 5", got, next)
	}
}

func TestPageSlice(t *testing.T) {
	r := rows(5)
	for _, c := range []struct {
		o    PageOptions
		want string
		next int
	}{
		{PageOptions{}, "[r00 r01 r02 r03 r04]", 0},
		{PageOptions{Offset: 1, Limit: 2}, "[r01 r02]", 3},
		{PageOptions{Offset: 3, Limit: 2}, "[r03 r04]", 0},
		{PageOptions{Offset: 9}, "[]", 0},
	} {
		got, next := PageSlice(r, c.o)
		if fmt.Sprint(got) != c.want || next != c.next {
			t.Errorf("%+v: got %v %d, want %s %d", c.o, got, next, c.want, c.next)
		}
	}
}

func TestNoteLimitSilentWithoutCut(t *testing.T) {
	var b bytes.Buffer
	NoteLimit(&b, "alerts", 5, 0)
	if b.Len() != 0 {
		t.Errorf("no cut: got %q", b.String())
	}
}

// A tie on the name is sorted by id, so that the order is the same on each run.
func TestSortByName(t *testing.T) {
	type item struct{ name, id string }
	items := []item{{"b", "1"}, {"a", "2"}, {"b", "0"}, {"a", "1"}}
	SortByName(items, func(i *item) string { return i.name }, func(i *item) string {
		return i.id
	})
	if fmt.Sprint(items) != "[{a 1} {a 2} {b 0} {b 1}]" {
		t.Errorf("got %v", items)
	}
}

func TestPreviewPagingFlagsNeedPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		cmd := &cobra.Command{}
		cmd.Flags().Bool("force", false, "")
		AddPreviewPagingFlags(cmd, "items", "", true)
		for _, f := range PagingFlags {
			if got := cmd.Flags().Lookup(f) != nil; got != (preview == "true") {
				t.Errorf("YBA_FF_PREVIEW=%q: --%s present = %v", preview, f, got)
			}
		}
		force := cmd.Flags().Lookup("force")
		if force.Hidden || force.Deprecated != "" {
			t.Errorf("YBA_FF_PREVIEW=%q: --force is hidden", preview)
		}
		noted := strings.Contains(force.Usage, "without a prompt")
		if noted != (preview == "true") || (cmd.PreRun != nil) != (preview == "true") {
			t.Errorf("YBA_FF_PREVIEW=%q: --force help %q, PreRun set %v", preview,
				force.Usage, cmd.PreRun != nil)
		}
	}
	// A list paged on the client has no --page-size.
	cmd := &cobra.Command{}
	AddPreviewPagingFlags(cmd, "items", "", false)
	if cmd.Flags().Lookup("page-size") != nil || cmd.Flags().Lookup("limit") == nil {
		t.Error("client paging: want --limit and no --page-size")
	}
}
