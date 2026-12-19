/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"cmp"
	"errors"
	"fmt"
	"io"
	"math"
	"os"
	"slices"
	"strings"

	"github.com/sirupsen/logrus"
	"github.com/spf13/cobra"
	"github.com/spf13/pflag"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/formatter"
)

const (
	// MaxPageSize is the largest page that the paged list APIs accept
	MaxPageSize = 500
	// DefaultPageSize is the number of items in one request to YugabyteDB Anywhere
	DefaultPageSize = 100
	// DefaultListLimit is the default --limit of the task list: the cap of the older task list
	// API
	DefaultListLimit = 2000
)

// ErrStopPaging from an emit function ends PageEach without an error
var ErrStopPaging = errors.New("stop paging")

// PagingFlags are the flags that AddPreviewPagingFlags adds
var PagingFlags = []string{"offset", "limit", "page-size"}

// PageOptions holds the paging flags of a list command
type PageOptions struct {
	Offset   int32
	Limit    int // 0 lists all items
	PageSize int32
	// FilteredFetch is true when fetch drops items on the client. CollectPages then reads the
	// server from the start and skips Offset matched items, and keeps the full page size.
	FilteredFetch bool
}

// HelpVersion drops the build number from a YugabyteDB Anywhere version, for help text
func HelpVersion(version string) string {
	return strings.SplitN(version, "-", 2)[0]
}

// NewPagingFlags returns --offset, --limit and, with pageSize, --page-size. noun is the
// plural name of the items. defaultLimit is the default of --limit; 0 lists all items.
// limitNote says why --limit has that default. note is added to each description.
func NewPagingFlags(
	noun string,
	defaultLimit int,
	limitNote string,
	note string,
	pageSize bool,
) *pflag.FlagSet {
	flags := pflag.NewFlagSet("paging", pflag.ContinueOnError)
	flags.SortFlags = false
	flags.Int32("offset", 0,
		fmt.Sprintf("[Optional] Number of %s to skip from the start of the list. "+
			"For example, --offset 200 --limit 100 lists %s 201 to 300.", noun, noun)+note)
	limitHelp := fmt.Sprintf("[Optional] Maximum number of %s to list. ", noun) + limitNote
	if defaultLimit == 0 {
		limitHelp += fmt.Sprintf("The default, 0, lists all %s.", noun)
	} else {
		limitHelp += fmt.Sprintf("0 lists all %s.", noun)
	}
	flags.Int("limit", defaultLimit, limitHelp+note)
	if pageSize {
		flags.Int32("page-size", DefaultPageSize,
			fmt.Sprintf("[Optional] Number of %s in one request to YugabyteDB Anywhere, "+
				"from 1 to %d.", noun, MaxPageSize)+note)
	}
	return flags
}

// LogEmptyList prints msg for table output and an empty JSON list for the other formats.
func LogEmptyList(msg string) {
	if IsOutputType(formatter.TableFormatKey) {
		logrus.Info(msg)
	} else {
		logrus.Info("[]\n")
	}
}

// AddPreviewPagingFlags adds the paging flags as preview flags when the PREVIEW feature flag
// is on. --limit lists all items by default, so that the list stays complete. It then checks
// the flags in PreRun, and notes in the --force help that the paged list has no prompt.
// pageSize is false for a list that is paged on the client.
func AddPreviewPagingFlags(cmd *cobra.Command, noun, note string, pageSize bool) {
	if !IsFeatureFlagEnabled(PREVIEW) {
		return
	}
	PreviewFlag(cmd, NewPagingFlags(noun, 0, "", note, pageSize), PagingFlags)
	CheckPagingFlagsInPreRun(cmd)
	// Not MarkDeprecated: that hides --force from the help and the docs
	if f := cmd.Flags().Lookup("force"); f != nil {
		f.Usage += " With paging, all pages are listed without a prompt, " +
			"and this flag is ignored."
	}
}

// CheckPagingFlagsInPreRun checks the paging flags before the command calls any API
func CheckPagingFlagsInPreRun(cmd *cobra.Command) {
	preRun := cmd.PreRun
	cmd.PreRun = func(c *cobra.Command, args []string) {
		if _, err := GetPageOptions(c); err != nil {
			logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
		}
		if preRun != nil {
			preRun(c, args)
		}
	}
}

// GetPageOptions reads and checks the paging flags
func GetPageOptions(cmd *cobra.Command) (PageOptions, error) {
	o := PageOptions{PageSize: DefaultPageSize}
	var err error
	if o.Offset, err = cmd.Flags().GetInt32("offset"); err != nil {
		return o, err
	}
	if o.Limit, err = cmd.Flags().GetInt("limit"); err != nil {
		return o, err
	}
	if cmd.Flags().Lookup("page-size") != nil {
		if o.PageSize, err = cmd.Flags().GetInt32("page-size"); err != nil {
			return o, err
		}
	}
	if o.PageSize < 1 || o.PageSize > MaxPageSize {
		return o, fmt.Errorf("--page-size must be from 1 to %d", MaxPageSize)
	}
	if o.Offset < 0 || o.Limit < 0 || o.Limit > math.MaxInt32 {
		return o, fmt.Errorf("--limit and --offset must be from 0 to %d", math.MaxInt32)
	}
	return o, nil
}

// CheckNoPagingFlags fails when a paging flag is set on a YugabyteDB Anywhere older than the
// v2 paged list APIs, so that the flag is not silently ignored
func CheckNoPagingFlags(cmd *cobra.Command, version string) error {
	return CheckFlagsNeedVersion(cmd, PagingFlags, version, YBAAllowPagedListMinStableVersion,
		YBAAllowPagedListMinPreviewVersion)
}

// CheckFlagsNeedVersion fails when one of flags is set on a YugabyteDB Anywhere older than
// minStable or minPreview
func CheckFlagsNeedVersion(
	cmd *cobra.Command, flags []string, version, minStable, minPreview string,
) error {
	for _, f := range flags {
		if cmd.Flags().Changed(f) {
			return fmt.Errorf("--%s needs YugabyteDB Anywhere %s (stable) or %s (preview) "+
				"or later; this YugabyteDB Anywhere is %s", f, minStable, minPreview, version)
		}
	}
	return nil
}

// NoteLimit tells the user on w that --limit cut the list, so that a cut list is not
// mistaken for the full list. next is the --offset of the next items; 0 means no cut.
func NoteLimit(w io.Writer, noun string, listed, next int) {
	if next == 0 {
		return
	}
	fmt.Fprintf(w, "Listed %d %s, the --limit. More %s exist: use --limit 0 to list all, "+
		"or --offset %d to list the next ones.\n", listed, noun, noun, next)
}

// PageSlice applies o.Offset and o.Limit to a list read in one call. It also returns the
// --offset of the items that the limit left out, or 0 when it left none out.
func PageSlice[T any](items []T, o PageOptions) ([]T, int) {
	items = items[min(int(o.Offset), len(items)):]
	if o.Limit > 0 && len(items) > o.Limit {
		return items[:o.Limit], int(o.Offset) + o.Limit
	}
	return items, 0
}

// FetchPage reads the page that starts at offset, with at most limit items. It also returns
// whether more pages exist.
type FetchPage[T any] func(offset, limit int32) (items []T, hasNext bool, err error)

// PageEach reads the pages from offset and passes each page to emit, until the last page or
// until emit returns an error. ErrStopPaging from emit ends it without an error.
//
// The offset moves by the page size, not by the number of items returned: a server can drop
// rows from a page after it reads them, and counting the returned items then repeats rows.
// For the same reason, an empty page does not end the list.
func PageEach[T any](offset, pageSize int32, fetch FetchPage[T], emit func([]T) error) error {
	_, err := pageFrom(offset, func() int32 { return pageSize }, fetch, emit)
	return err
}

// pageFrom is PageEach with the size of each page from size. It returns the server offset
// after the last page read.
func pageFrom[T any](
	offset int32, size func() int32, fetch FetchPage[T], emit func([]T) error,
) (int, error) {
	for {
		n := size()
		page, hasNext, err := fetch(offset, n)
		if err != nil {
			return 0, err
		}
		next := int(offset) + int(n)
		if len(page) > 0 {
			if err := emit(page); err != nil {
				if errors.Is(err, ErrStopPaging) {
					return next, nil
				}
				return 0, err
			}
		}
		if !hasNext {
			return next, nil
		}
		if next > math.MaxInt32 {
			return 0, fmt.Errorf("list offset is over %d", math.MaxInt32)
		}
		offset = int32(next)
	}
}

// CollectPages reads pages until the last one, or until o.Limit items are read. It also
// returns the --offset of the items that the limit left out, or 0 when it left none out.
// An item whose id was already read is dropped, because a row added while the pages are read
// moves the later rows down. id may be nil when the items have no id.
func CollectPages[T any](
	o PageOptions, fetch FetchPage[T], id func(T) string,
) ([]T, int, error) {
	start, skip := o.Offset, 0
	if o.FilteredFetch {
		start, skip = 0, int(o.Offset)
	}
	items := make([]T, 0)
	seen := map[string]bool{}
	more, hasNext := false, false
	// A page asks for no more than the limit needs, so the limit ends the list at a page end.
	// The next server offset is then known, even when the server dropped or repeated rows.
	size := func() int32 {
		if !o.FilteredFetch && o.Limit > 0 && o.Limit-len(items) < int(o.PageSize) {
			return int32(o.Limit - len(items))
		}
		return o.PageSize
	}
	read := func(offset, limit int32) (page []T, _ bool, err error) {
		page, hasNext, err = fetch(offset, limit)
		return page, hasNext, err
	}
	next, err := pageFrom(start, size, read, func(page []T) error {
		for _, item := range page {
			if id != nil {
				k := id(item)
				if seen[k] {
					continue
				}
				seen[k] = true
			}
			if skip > 0 {
				skip--
				continue
			}
			if o.Limit > 0 && len(items) >= o.Limit {
				more = true
				return ErrStopPaging
			}
			items = append(items, item)
		}
		// For a filtered fetch, hasNext does not mean that one more item matches.
		if !o.FilteredFetch && o.Limit > 0 && len(items) >= o.Limit {
			more = hasNext
			return ErrStopPaging
		}
		return nil
	})
	if err != nil || !more {
		return items, 0, err
	}
	if o.FilteredFetch {
		// The offset counts the matched items, not the server rows.
		next = int(o.Offset) + len(items)
	}
	return items, next, nil
}

// ListPages reads the list of a command with its paging flags. It exits on an error, and
// notes on stderr when --limit cut the list. filtered is PageOptions.FilteredFetch.
func ListPages[T any](
	cmd *cobra.Command, noun string, filtered bool, fetch FetchPage[T], id func(T) string,
) []T {
	o, err := GetPageOptions(cmd)
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	o.FilteredFetch = filtered
	items, next, err := CollectPages(o, fetch, id)
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	NoteLimit(os.Stderr, noun, len(items), next)
	return items
}

// SortByName sorts a list that YugabyteDB Anywhere returns in no fixed order by name, then by
// id, so that --offset and --limit select the same items on each run
func SortByName[T any](items []T, name, id func(*T) string) {
	slices.SortStableFunc(items, func(a, b T) int {
		return cmp.Or(strings.Compare(name(&a), name(&b)), strings.Compare(id(&a), id(&b)))
	})
}

// ListSlice applies the paging flags of a command to a list read in one call, and notes on
// stderr when --limit cut the list
func ListSlice[T any](cmd *cobra.Command, noun string, items []T) []T {
	o, err := GetPageOptions(cmd)
	if err != nil {
		logrus.Fatal(formatter.Colorize(err.Error()+"\n", formatter.RedColor))
	}
	items, next := PageSlice(items, o)
	NoteLimit(os.Stderr, noun, len(items), next)
	return items
}
