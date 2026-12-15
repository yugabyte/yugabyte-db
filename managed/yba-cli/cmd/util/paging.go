/*
 * Copyright (c) YugabyteDB, Inc.
 */

package util

import (
	"errors"
	"fmt"
	"math"
	"strings"

	"github.com/spf13/cobra"
	"github.com/spf13/pflag"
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

// PageOptions holds the paging flags of a list command
type PageOptions struct {
	Offset   int32
	Limit    int // 0 lists all items
	PageSize int32
}

// HelpVersion drops the build number from a YugabyteDB Anywhere version, for help text
func HelpVersion(version string) string {
	return strings.SplitN(version, "-", 2)[0]
}

// NewPagingFlags returns --offset, --limit and, with pageSize, --page-size. noun is the
// plural name of the items. defaultLimit is the default of --limit; 0 lists all items.
// note is added to each description.
func NewPagingFlags(noun string, defaultLimit int, note string, pageSize bool) *pflag.FlagSet {
	flags := pflag.NewFlagSet("paging", pflag.ContinueOnError)
	flags.SortFlags = false
	flags.Int32("offset", 0,
		fmt.Sprintf("[Optional] Number of %s to skip from the start of the list. "+
			"For example, --offset 200 --limit 100 lists %s 201 to 300.", noun, noun)+note)
	limitHelp := fmt.Sprintf("[Optional] Maximum number of %s to list. ", noun)
	if defaultLimit == DefaultListLimit {
		limitHelp += "The default is the default cap of the older list API. "
	}
	flags.Int("limit", defaultLimit, limitHelp+fmt.Sprintf("0 lists all %s.", noun)+note)
	if pageSize {
		flags.Int32("page-size", DefaultPageSize,
			fmt.Sprintf("[Optional] Number of %s in one request to YugabyteDB Anywhere, "+
				"from 1 to %d.", noun, MaxPageSize)+note)
	}
	return flags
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
	for {
		page, hasNext, err := fetch(offset, pageSize)
		if err != nil {
			return err
		}
		if len(page) > 0 {
			if err := emit(page); err != nil {
				if errors.Is(err, ErrStopPaging) {
					return nil
				}
				return err
			}
		}
		if !hasNext {
			return nil
		}
		if offset > math.MaxInt32-pageSize {
			return fmt.Errorf("list offset is over %d", math.MaxInt32)
		}
		offset += pageSize
	}
}

// CollectPages reads pages until the last one, or until o.Limit items are read. An item
// whose id was already read is dropped, because a row added while the pages are read moves
// the later rows down.
func CollectPages[T any](o PageOptions, fetch FetchPage[T], id func(T) string) ([]T, error) {
	pageSize := o.PageSize
	if o.Limit > 0 && o.Limit < int(pageSize) {
		pageSize = int32(o.Limit)
	}
	items := make([]T, 0)
	seen := map[string]bool{}
	err := PageEach(o.Offset, pageSize, fetch, func(page []T) error {
		for _, item := range page {
			if k := id(item); !seen[k] {
				seen[k] = true
				items = append(items, item)
			}
		}
		if o.Limit > 0 && len(items) >= o.Limit {
			items = items[:o.Limit]
			return ErrStopPaging
		}
		return nil
	})
	return items, err
}
