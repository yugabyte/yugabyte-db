/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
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
	got, err := CollectPages(PageOptions{PageSize: 10}, s.fetch, id)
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
	got, err := CollectPages(PageOptions{Offset: 5, Limit: 12, PageSize: 10}, s.fetch, id)
	if err != nil {
		t.Fatal(err)
	}
	if len(got) != 12 || got[0] != "r05" || got[11] != "r16" {
		t.Errorf("got %v", got)
	}
	// A limit below the page size asks for only that many rows.
	s = &fakeServer{rows: rows(25)}
	_, err = CollectPages(PageOptions{Limit: 3, PageSize: 10}, s.fetch, id)
	if err != nil || fmt.Sprint(s.calls) != "[[0 3]]" {
		t.Errorf("small limit: calls %v err %v", s.calls, err)
	}
	// 0 lists all rows.
	s = &fakeServer{rows: rows(25)}
	if got, err = CollectPages(PageOptions{PageSize: 10}, s.fetch, id); len(got) != 25 {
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
	got, err := CollectPages(PageOptions{PageSize: 10}, fetch, id)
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
