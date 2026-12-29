/*
 * Copyright (c) YugabyteDB, Inc.
 */

package shape

import (
	"encoding/json"
	"fmt"
	"strings"
	"testing"
	"unicode/utf8"
)

// items makes n objects whose sizes differ, so a cut inside an item or an off-by-one in
// next_offset shows.
func items(n int) string {
	var parts []string
	for i := 0; i < n; i++ {
		parts = append(parts, fmt.Sprintf(`{"name":"u%d","pad":%q,"details":{"clusters":[`+
			`{"userIntent":{"ver":"2.%d"}},{"userIntent":{"ver":"3.%d"}}]}}`, i,
			strings.Repeat("x", 50+i*37%400), i, i))
	}
	return "[" + strings.Join(parts, ",") + "]"
}

func decodePage(t *testing.T, s string) Page {
	t.Helper()
	var p Page
	if err := json.Unmarshal([]byte(s), &p); err != nil {
		t.Fatalf("not a page: %v\n%s", err, s)
	}
	return p
}

func TestSmallArrayIsReturnedAsIs(t *testing.T) {
	out := Fit(items(2), Request{Budget: 40000})
	var arr []map[string]any
	if err := json.Unmarshal([]byte(out), &arr); err != nil || len(arr) != 2 {
		t.Fatalf("want the plain array: %v\n%s", err, out)
	}
}

func TestPagesCoverEveryItemOnce(t *testing.T) {
	const n = 60
	src := items(n)
	seen := map[string]int{}
	off, calls := 0, 0
	for {
		out := Fit(src, Request{Offset: off, Budget: 4000})
		if len(out) > 4000 {
			t.Fatalf("page is %d bytes, over the budget", len(out))
		}
		p := decodePage(t, out)
		if p.Total != n || p.Returned != len(p.Items) || p.Returned == 0 {
			t.Fatalf("bad page at offset %d: %+v", off, p)
		}
		for _, it := range p.Items {
			seen[it.(map[string]any)["name"].(string)]++
		}
		calls++
		if !p.Truncated {
			break
		}
		if p.NextOffset != off+p.Returned {
			t.Fatalf("next_offset %d, want %d", p.NextOffset, off+p.Returned)
		}
		off = p.NextOffset
	}
	if len(seen) != n || calls < 2 {
		t.Fatalf("saw %d distinct items in %d calls", len(seen), calls)
	}
	for k, c := range seen {
		if c != 1 {
			t.Errorf("%s returned %d times", k, c)
		}
	}
}

func TestFieldsGoThroughArrays(t *testing.T) {
	out := Fit(items(3), Request{Budget: 40000,
		Fields: []string{"name", "details.clusters.userIntent.ver", "nope"}})
	p := decodePage(t, out)
	first, _ := json.Marshal(p.Items[0])
	want := `{"details":{"clusters":[{"userIntent":{"ver":"2.0"}},{"userIntent":{"ver":"3.0"}}]},` +
		`"name":"u0"}`
	if string(first) != want {
		t.Errorf("projection:\n got %s\nwant %s", first, want)
	}
	if !strings.Contains(p.Note, "nope") {
		t.Errorf("unknown field not reported: %q", p.Note)
	}
}

// A describe that matches several objects prints one JSON value for each.
func TestSeveralValuesAreOneArray(t *testing.T) {
	out := Fit("{\"name\":\"a\",\"x\":1}\n{\"name\":\"b\",\"x\":2}\n",
		Request{Budget: 40000, Fields: []string{"name"}})
	if !strings.Contains(out, `"a"`) || !strings.Contains(out, `"b"`) ||
		strings.Contains(out, `"x"`) {
		t.Errorf("fields not applied to every value:\n%s", out)
	}
}

func TestLimitAndOffsetPastEnd(t *testing.T) {
	p := decodePage(t, Fit(items(10), Request{Offset: 2, Limit: 3, Budget: 40000}))
	if p.Returned != 3 || p.NextOffset != 5 || !p.Truncated ||
		p.Items[0].(map[string]any)["name"] != "u2" {
		t.Errorf("limit: %+v", p)
	}
	p = decodePage(t, Fit(items(10), Request{Offset: 10, Budget: 40000}))
	if p.Returned != 0 || !strings.Contains(p.Note, "past the last item") {
		t.Errorf("past end: %+v", p)
	}
}

func TestBigObjectGivesOutline(t *testing.T) {
	obj := fmt.Sprintf(`{"name":"u1","nodes":[%s]}`, strings.TrimSuffix(strings.TrimPrefix(
		items(50), "["), "]"))
	out := Fit(obj, Request{Budget: 3000})
	if len(out) > 3000 || !strings.Contains(out, `"truncated": true`) ||
		!strings.Contains(out, "array, 50 items") {
		t.Errorf("outline:\n%s", out)
	}
}

func TestTextIsCutAtALineEnd(t *testing.T) {
	var lines []string
	for i := 0; i < 500; i++ {
		lines = append(lines, fmt.Sprintf("line %d", i))
	}
	out := Fit(strings.Join(lines, "\n"), Request{Budget: 2000})
	body, marker, ok := strings.Cut(out, "\n[cut: ")
	if !ok || len(out) > 2000 || !strings.HasSuffix(body, "\n") ||
		!strings.HasPrefix(body[strings.LastIndex(strings.TrimSuffix(body, "\n"), "\n")+1:],
			"line ") || !strings.Contains(marker, "of ") {
		t.Errorf("cut text:\n%s", out[len(out)-120:])
	}
}

// One item that fits the estimate can still be too large inside the page, where every line
// gets a deeper indent. The result must stay under the budget for every item size.
func TestOneLargeItemStaysUnderBudget(t *testing.T) {
	for keys := 200; keys <= 600; keys += 20 {
		var kv []string
		for k := 0; k < keys; k++ {
			kv = append(kv, fmt.Sprintf(`"k%d":%d`, k, k))
		}
		item := "{" + strings.Join(kv, ",") + "}"
		out := Fit("["+item+","+item+"]", Request{Budget: 5000})
		if len(out) > 5000 || !json.Valid([]byte(out)) {
			t.Fatalf("%d keys: %d bytes, valid %t", keys, len(out), json.Valid([]byte(out)))
		}
	}
}

func TestOutlineIsCapped(t *testing.T) {
	var kv []string
	for k := 0; k < 2000; k++ {
		kv = append(kv, fmt.Sprintf(`"key%d":"%s"`, k, strings.Repeat("v", 20)))
	}
	out := Fit("{"+strings.Join(kv, ",")+"}", Request{Budget: 3000})
	if len(out) > 3000 || !strings.Contains(out, "more keys") {
		t.Errorf("outline: %d bytes\n%s", len(out), out)
	}
}

// At the default budget many more outline keys fit, so a wrong size estimate shows.
func TestOutlineAtDefaultBudget(t *testing.T) {
	var kv []string
	for k := 0; k < 4000; k++ {
		kv = append(kv, fmt.Sprintf(`"key%d":"%s"`, k, strings.Repeat("v", 20)))
	}
	obj := "{" + strings.Join(kv, ",") + "}"
	for _, out := range []string{
		Fit(obj, Request{Budget: 40000}),
		Fit("["+obj+"]", Request{Budget: 40000}),
	} {
		if len(out) > 40000 || !json.Valid([]byte(out)) || !strings.Contains(out, "more keys") {
			t.Errorf("%d bytes, valid %t", len(out), json.Valid([]byte(out)))
		}
	}
}

// A long note must count toward the budget.
func TestLongNoteStaysUnderBudget(t *testing.T) {
	for _, keys := range []int{50, 100, 150} {
		var kv []string
		for k := 0; k < keys; k++ {
			kv = append(kv, fmt.Sprintf(`"k%d":%d`, k, k))
		}
		item := "{" + strings.Join(kv, ",") + "}"
		src := "[" + strings.Repeat(item+",", 9) + item + "]"
		for _, n := range []int{600, 900} {
			out := Fit(src, Request{Budget: 5000, Note: strings.Repeat("n", n)})
			if len(out) > 5000 || !json.Valid([]byte(out)) {
				t.Errorf("keys %d, note %d: %d bytes", keys, n, len(out))
			}
		}
	}
}

// A path under another given path keeps the whole value, in either order, and does not
// change the input.
func TestCoveredPathKeepsTheWholeValue(t *testing.T) {
	// The array mixes a number and an object: pick must not write into it.
	src := `[{"d":{"c":[1,{"v":1,"w":2}],"x":3}}]`
	want := src
	for _, f := range [][]string{{"d", "d.c.v"}, {"d.c.v", "d"}} {
		var v any
		_ = json.Unmarshal([]byte(src), &v)
		got, _ := Project(v, f)
		if b, _ := json.Marshal(got); string(b) != want {
			t.Errorf("%v: got %s", f, b)
		}
		if b, _ := json.Marshal(v); string(b) != want {
			t.Errorf("%v: input changed to %s", f, b)
		}
	}
}

func TestCutTextKeepsUTF8(t *testing.T) {
	out := CutText("a"+strings.Repeat("\u00e9", 3000), 2000)
	if !utf8.ValidString(out) {
		t.Error("cut split a character")
	}
}

func TestWrongFieldOnObjectHasNote(t *testing.T) {
	out := Fit(`{"name":"u1","uuid":"x"}`, Request{Fields: []string{"nmae"}, Budget: 5000})
	var v map[string]any
	if err := json.Unmarshal([]byte(out), &v); err != nil ||
		!strings.Contains(out, "no item has the field(s) nmae") {
		t.Errorf("%v\n%s", err, out)
	}
}

func TestEmptyArrayWithLimit(t *testing.T) {
	out := Fit("[]", Request{Limit: 10, Budget: 5000})
	if strings.Contains(out, "past the last item") || !strings.Contains(out, `"total": 0`) {
		t.Errorf("empty result:\n%s", out)
	}
}

// The first guess leaves room for a full note; one item that fits must still be returned.
func TestItemNearBudgetIsReturned(t *testing.T) {
	item := `{"pad":"` + strings.Repeat("x", 3700) + `"}`
	out := Fit("["+item+","+item+"]", Request{Budget: 5000,
		Note: strings.Repeat("n", 900)})
	if !strings.Contains(out, `"returned": 1`) {
		t.Errorf("want one item:\n%.300s", out)
	}
}

// Field names from the model can be characters that JSON writes as six bytes. The note is
// bounded by its JSON size, so even the unmeasured returns stay in the budget.
func TestEscapedNoteStaysInBudget(t *testing.T) {
	fields := []string{strings.Repeat("<", 990)}
	for _, req := range []Request{
		{Offset: 5, Fields: fields, Budget: MinBudget},
		{Fields: fields, Budget: MinBudget},
	} {
		out := `[{"a":"` + strings.Repeat("x", 3*MinBudget) + `"}]`
		if s := Fit(out, req); len(s) > MinBudget {
			t.Errorf("offset %d: %d bytes, budget %d", req.Offset, len(s), MinBudget)
		}
	}
}

func TestPageReturnsOutputID(t *testing.T) {
	out := "[" + strings.Repeat(`{"a":"`+strings.Repeat("x", 500)+`"},`, 20) + "1]"
	s, more := FitPage(out, Request{Budget: MinBudget, OutputID: "abc"})
	if !more || !strings.Contains(s, `"output_id": "abc"`) ||
		!strings.Contains(s, "this output_id") {
		t.Errorf("more=%t\n%s", more, s)
	}
	s, _ = FitPage(out, Request{Budget: 1 << 20, Offset: 1, OutputID: "abc"})
	if strings.Contains(s, "output_id") {
		t.Errorf("a last page has no later pages, so no output_id:\n%s", s)
	}
}

// An item over the budget comes back as an outline, and next_offset moves past it. The note
// must say how to get that item, or a model that follows next_offset skips it for good.
func TestOversizedItemNoteNamesItsOffset(t *testing.T) {
	big := `{"a":"` + strings.Repeat("x", 3*MinBudget) + `"}`
	s, more := FitPage("[1,"+big+",2]", Request{Offset: 1, Budget: MinBudget, OutputID: "id1"})
	if !more || !strings.Contains(s, "next_offset skips it") ||
		!strings.Contains(s, "call again with offset 1 and this output_id and 'fields'") {
		t.Errorf("more=%t\n%s", more, s)
	}
	// As the last item there is no next_offset, so the note does not mention one. The note
	// still asks for a call on this output, so the output is kept.
	s, more = FitPage("[1,"+big+"]", Request{Offset: 1, Budget: MinBudget, OutputID: "id1"})
	if !more || strings.Contains(s, "next_offset") ||
		!strings.Contains(s, "call again with offset 1 and this output_id and 'fields'") {
		t.Errorf("last item: more=%t\n%s", more, s)
	}
}

// Text that is not JSON keeps the note, such as a CLI warning, and stays in the budget.
func TestTextKeepsNote(t *testing.T) {
	out := strings.Repeat("plain text line\n", 1000)
	note := "the CLI also printed: " + strings.Repeat("w", 900)
	s, _ := FitPage(out, Request{Budget: MinBudget, Note: note})
	if !strings.HasPrefix(s, "[note: the CLI also printed: ") || len(s) > MinBudget ||
		!strings.Contains(s, "[cut: showing") {
		t.Errorf("len %d\n%s", len(s), s)
	}
	if s, _ := FitPage("short text", Request{Budget: MinBudget, Note: "n1"}); s !=
		"[note: n1]\nshort text" {
		t.Errorf("short text: %q", s)
	}
}

// The note counts against the budget. An item or object that fits alone but not with the
// note gets an outline, and the note must not say that it alone is over the budget.
func TestNoteCanPushResultOverBudget(t *testing.T) {
	big := `{"pad":"` + strings.Repeat("x", 4400) + `"}`
	note := strings.Repeat("n", 900)
	for _, src := range []string{"[" + big + "]", big} {
		if len(Fit(src, Request{Budget: 5000})) > 5000 {
			t.Fatalf("the input must fit without the note")
		}
		out := Fit(src, Request{Budget: 5000, Note: note})
		if strings.Contains(out, "alone") || strings.Contains(out, "is over the") ||
			!strings.Contains(out, "does not fit in the response budget") {
			t.Errorf("%.40s: wrong note:\n%.200s", src, out[len(out)-min(len(out), 400):])
		}
	}
}
