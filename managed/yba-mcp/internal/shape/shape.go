/*
 * Copyright (c) YugabyteDB, Inc.
 */

// Package shape fits CLI output into the response budget of a tool result. It cuts JSON only
// at whole array items, so JSON output stays valid JSON. It cuts other text at a line end when
// it has one. A marker or note always says what was left out.
package shape

import (
	"encoding/json"
	"fmt"
	"io"
	"sort"
	"strings"
	"unicode/utf8"
)

// MinBudget is the smallest response budget. Fit and CutText raise a smaller one to it.
const MinBudget = 2000

// Request says which part of the output the model wants.
type Request struct {
	Fields []string // dot paths to keep in each item; empty keeps everything
	Offset int      // first array item to return
	Limit  int      // max array items to return; 0 means no limit
	Budget int      // max size of the result text, in bytes
	Note   string   // added to the note of the result, or put before text that is not JSON
	// OutputID names the CLI output. A result that asks for another call on the same output
	// (later pages, or an item over the budget) returns it, and the caller passes it back.
	OutputID string
	// Text cuts the output as plain text, also when it is JSON, for a caller that cannot
	// page.
	Text bool
}

// Page is the result for an array that did not fit, or for a request with an offset.
type Page struct {
	Items      []any  `json:"items"`
	Returned   int    `json:"returned"`
	Total      int    `json:"total"`
	Offset     int    `json:"offset"`
	NextOffset int    `json:"next_offset,omitempty"`
	OutputID   string `json:"output_id,omitempty"`
	Truncated  bool   `json:"truncated"`
	Note       string `json:"note,omitempty"`
}

// maxNote bounds the JSON size of the note, which can quote field names from the request.
const maxNote = 1000

// capNote cuts the note until its JSON form fits maxNote. JSON writes some characters, such as
// "<", as six bytes, so the raw length is not enough.
func capNote(note string) string {
	if len(marshalCompact(note)) <= maxNote {
		return note
	}
	note = strings.ToValidUTF8(note[:min(len(note), maxNote)], "")
	for len(marshalCompact(note+"... ")) > maxNote {
		note = strings.ToValidUTF8(note[:len(note)*3/4], "")
	}
	return note + "... "
}

// Fit returns the text to send to the model for the CLI output out. The text is never over
// the budget.
func Fit(out string, req Request) string {
	s, _ := FitPage(out, req)
	return s
}

// DecodeAll decodes every top-level JSON value of out: a describe that matches several objects
// prints one value for each.
func DecodeAll(out string) ([]any, error) {
	var vals []any
	dec := json.NewDecoder(strings.NewReader(out))
	dec.UseNumber()
	for {
		var v any
		if err := dec.Decode(&v); err == io.EOF {
			return vals, nil
		} else if err != nil {
			return nil, err
		}
		vals = append(vals, v)
	}
}

// decodeAll decodes out as JSON. Several top-level values become one array, so fields and
// paging work on them.
func decodeAll(out string) (any, bool) {
	vals, err := DecodeAll(out)
	switch {
	case err != nil || len(vals) == 0:
		return nil, false
	case len(vals) == 1:
		return vals[0], true
	}
	return vals, true
}

// FitPage is Fit, and also reports whether the text asks the model to call again with its
// output_id: a page with later pages, or an item over the budget.
func FitPage(out string, req Request) (string, bool) {
	if req.Budget < MinBudget {
		req.Budget = MinBudget
	}
	v, ok := decodeAll(out)
	if !ok || req.Text {
		if note := strings.TrimSpace(capNote(req.Note)); note != "" {
			head := "[note: " + note + "]\n"
			return head + cutText(out, req.Budget-len(head)), false
		}
		return CutText(out, req.Budget), false
	}
	var missing []string
	if len(req.Fields) > 0 {
		v, missing = Project(v, req.Fields)
	}
	note := req.Note
	if len(missing) > 0 {
		note += fmt.Sprintf("no item has the field(s) %s; check the names in an unfiltered "+
			"result. ", strings.Join(missing, ", "))
	}
	note = capNote(note)
	if arr, ok := v.([]any); ok {
		return fitArray(arr, req, note)
	}
	// A single object carries the note next to it, so that a wrong field name is reported.
	whole := any(v)
	if note != "" {
		whole = map[string]any{"note": strings.TrimSpace(note), "result": v}
	}
	if s := marshal(whole); len(s) <= req.Budget {
		return s, false
	}
	return withOutline(Outline(v), req.Budget, func(o any) string {
		return marshal(map[string]any{
			"truncated": true,
			"note": note + "the object does not fit in the response budget. Pass " +
				"'fields' with the paths you need. The outline lists the top-level keys and their sizes.",
			"outline": o,
		})
	}), false
}

func fitArray(arr []any, req Request, note string) (string, bool) {
	if req.Offset == 0 && req.Limit == 0 && note == "" {
		if s := marshal(arr); len(s) <= req.Budget {
			return s, false
		}
	}
	p := Page{Items: []any{}, Total: len(arr), Offset: req.Offset}
	if len(arr) == 0 {
		p.Note = strings.TrimSpace(note)
		return marshal(p), false
	}
	if req.Offset >= len(arr) {
		p.Note = note + fmt.Sprintf("offset %d is past the last item", req.Offset)
		return marshal(p), false
	}
	// A first guess from the item sizes; the loop below measures the real page.
	room := req.Budget - len(marshal(Page{Total: len(arr), Offset: req.Offset,
		NextOffset: len(arr), OutputID: req.OutputID, Truncated: true, Note: note})) - 400
	used, n := 0, 0
	for i := req.Offset; i < len(arr); i++ {
		if req.Limit > 0 && n >= req.Limit {
			break
		}
		size := len(marshal(arr[i])) + 4
		if used+size > room {
			break
		}
		used += size
		n++
	}
	// Measure the whole page, note included, and drop items until it fits. The items get a
	// deeper indent inside the page than in the guess.
	// Measure at least one item: the guess is rough, and one item may still fit.
	for n = max(n, 1); n > 0; n-- {
		if s := page(arr, req.Offset, n, note, req.OutputID); len(s) <= req.Budget {
			return s, req.Offset+n < len(arr)
		}
	}
	// The note asks for a call on this output, so it is kept even for the last item.
	return withOutline(Outline(arr[req.Offset]), req.Budget, func(o any) string {
		p.NextOffset, p.Truncated = req.Offset+1, req.Offset+1 < len(arr)
		p.OutputID = req.OutputID
		if !p.Truncated {
			p.NextOffset = 0
		}
		// A next_offset skips this item, so the note says how to get it.
		skip, how := "", fmt.Sprintf("call again with offset %d", req.Offset)
		if p.Truncated {
			skip = ", and next_offset skips it"
		}
		if req.OutputID != "" {
			how += " and this output_id"
		}
		p.Note = note + fmt.Sprintf("item %d does not fit in the response budget%s. To get it, "+
			"%s and 'fields' with the paths you need. Outline of the item: %s", req.Offset,
			skip, how, marshalCompact(o))
		return marshal(p)
	}), true
}

// page builds the page of the n items from offset on. id is the output_id of a page with
// later pages.
func page(arr []any, offset, n int, note, id string) string {
	end := offset + n
	p := Page{Items: arr[offset:end], Returned: n, Total: len(arr), Offset: offset}
	if end < len(arr) {
		p.NextOffset, p.OutputID, p.Truncated = end, id, true
		with := ""
		if id != "" {
			with = " and this output_id"
		}
		p.Note = note + fmt.Sprintf("showing items %d to %d of %d. Call again with offset "+
			"%d%s for more, or pass 'fields' to get more items per call.", offset, end-1,
			len(arr), end, with)
	} else {
		p.Note = strings.TrimSpace(note)
	}
	return marshal(p)
}

// withOutline returns build(outline) with the outline made smaller until the result fits
// the budget.
func withOutline(o any, budget int, build func(any) string) string {
	for max := budget; max > 200; max = max * 3 / 4 {
		if s := build(capOutline(o, max)); len(s) <= budget {
			return s
		}
	}
	return build("the outline does not fit in the response budget")
}

// Project keeps only the given dot paths of v. A path goes through arrays: on an array, the
// rest of the path applies to each element. It also returns the paths that matched nothing.
func Project(v any, paths []string) (any, []string) {
	paths = dropCovered(paths)
	var missing []string
	if arr, ok := v.([]any); ok {
		hit := map[string]bool{}
		out := make([]any, len(arr))
		for i, e := range arr {
			obj := map[string]any{}
			for _, p := range paths {
				if pick(e, strings.Split(p, "."), obj) {
					hit[p] = true
				}
			}
			out[i] = obj
		}
		for _, p := range paths {
			if !hit[p] && len(arr) > 0 {
				missing = append(missing, p)
			}
		}
		return out, missing
	}
	obj := map[string]any{}
	for _, p := range paths {
		if !pick(v, strings.Split(p, "."), obj) {
			missing = append(missing, p)
		}
	}
	return obj, missing
}

// dropCovered drops a path that a shorter path in the list already keeps whole, and repeats.
// pick then never walks into a value that it copied from the source.
func dropCovered(paths []string) []string {
	var out []string
	for i, p := range paths {
		covered := false
		for j, q := range paths {
			if (q == p && j < i) || strings.HasPrefix(p, q+".") {
				covered = true
				break
			}
		}
		if !covered {
			out = append(out, p)
		}
	}
	return out
}

// pick copies the value at path in src into dst, keeping the nesting. It reports a match.
func pick(src any, path []string, dst map[string]any) bool {
	m, ok := src.(map[string]any)
	if !ok || len(path) == 0 {
		return false
	}
	val, ok := m[path[0]]
	if !ok {
		return false
	}
	if len(path) == 1 {
		dst[path[0]] = val
		return true
	}
	switch child := val.(type) {
	case map[string]any:
		sub, _ := dst[path[0]].(map[string]any)
		if sub == nil {
			sub = map[string]any{}
		}
		if !pick(child, path[1:], sub) {
			return false
		}
		dst[path[0]] = sub
		return true
	case []any:
		subs, _ := dst[path[0]].([]any)
		if len(subs) != len(child) {
			subs = make([]any, len(child))
		}
		found := false
		for i, e := range child {
			sub, _ := subs[i].(map[string]any)
			if sub == nil {
				sub = map[string]any{}
			}
			if pick(e, path[1:], sub) {
				found = true
			}
			subs[i] = sub
		}
		if found {
			dst[path[0]] = subs
		}
		return found
	}
	return false
}

// Outline describes v without its data: the keys of an object with the type and size of
// each value, and the length of an array with the outline of its first item.
func Outline(v any) any {
	switch t := v.(type) {
	case map[string]any:
		keys := make([]string, 0, len(t))
		for k := range t {
			keys = append(keys, k)
		}
		sort.Strings(keys)
		out := map[string]string{}
		for _, k := range keys {
			out[k] = describe(t[k])
		}
		return out
	case []any:
		o := map[string]any{"type": "array", "items": len(t)}
		if len(t) > 0 {
			o["first_item"] = Outline(t[0])
		}
		return o
	}
	return describe(v)
}

// capOutline shrinks an outline to at most max bytes. It keeps the first keys in sorted
// order and counts the rest.
func capOutline(o any, max int) any {
	if len(marshal(o)) <= max {
		return o
	}
	switch t := o.(type) {
	case map[string]string:
		keys := make([]string, 0, len(t))
		for k := range t {
			keys = append(keys, k)
		}
		sort.Strings(keys)
		out := map[string]string{}
		size := 2
		for i, k := range keys {
			// One indented line: quotes, colon, comma and indent are under 12 bytes.
			if size += len(k) + len(t[k]) + 12; size > max-100 {
				out["~more"] = fmt.Sprintf("%d more keys", len(keys)-i)
				break
			}
			out[k] = t[k]
		}
		return out
	case map[string]any:
		if first, ok := t["first_item"]; ok {
			return map[string]any{"type": t["type"], "items": t["items"],
				"first_item": capOutline(first, max-100)}
		}
	}
	return "outline is over the response budget"
}

func describe(v any) string {
	n := len(marshalCompact(v))
	switch t := v.(type) {
	case map[string]any:
		return fmt.Sprintf("object, %d keys, %d bytes", len(t), n)
	case []any:
		return fmt.Sprintf("array, %d items, %d bytes", len(t), n)
	case string:
		return fmt.Sprintf("string, %d bytes", n)
	case nil:
		return "null"
	case bool:
		return "bool"
	case json.Number:
		return "number"
	}
	return fmt.Sprintf("%T", v)
}

// CutText cuts plain text at the last line end that fits the budget and says so.
func CutText(s string, budget int) string {
	return cutText(s, max(budget, MinBudget))
}

// cutText is CutText with no minimum budget. The budget must be over 200.
func cutText(s string, budget int) string {
	if len(s) <= budget {
		return s
	}
	keep := s[:budget-200]
	if i := strings.LastIndexByte(keep, '\n'); i > 0 {
		keep = keep[:i+1]
	} else {
		// No line end: do not split a multi-byte character.
		for len(keep) > 0 && !utf8.RuneStart(s[len(keep)]) {
			keep = keep[:len(keep)-1]
		}
	}
	return keep + fmt.Sprintf("\n[cut: showing %d of %d bytes. Use filter flags to get less.]",
		len(keep), len(s))
}

func marshal(v any) string {
	b, _ := json.MarshalIndent(v, "", " ")
	return string(b)
}

func marshalCompact(v any) string {
	b, _ := json.Marshal(v)
	return string(b)
}
