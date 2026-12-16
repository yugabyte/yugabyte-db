// Copyright (c) YugabyteDB, Inc.

package federation

import (
	"encoding/json"
	"fmt"
	"node-agent/app/federation/ocitoken"
	"os"
	"path/filepath"
	"sort"
	"strings"
	"time"

	"github.com/spf13/cobra"
)

// tokenFileSuffix marks the files in the federation directory that a token refresher writes. YBA
// reads every one of them, so a new token source needs no change here.
const tokenFileSuffix = ".jwt"

var tokenExpiryCmd = &cobra.Command{
	Use:   "token-expiry",
	Short: "Print when each federation token file in a directory expires",
	Long: "Prints a JSON document with the expiry of every " + tokenFileSuffix + " file in the " +
		"directory. A file that holds no readable token is listed with an error. Read-only; " +
		"YBA runs it on a node before a backup to catch a token that stopped being refreshed.",
	Args: cobra.NoArgs,
	RunE: tokenExpiryHandler,
}

// tokenExpiry is one token file's state. ExpiresAt is unix seconds.
type tokenExpiry struct {
	File      string `json:"file"`
	ExpiresAt int64  `json:"expiresAt,omitempty"`
	Error     string `json:"error,omitempty"`
}

type tokenExpiryReport struct {
	Tokens []tokenExpiry `json:"tokens"`
}

func tokenExpiryHandler(cmd *cobra.Command, args []string) error {
	dir, err := cmd.Flags().GetString("dir")
	if err != nil {
		return err
	}
	report, err := readTokenExpiries(dir)
	if err != nil {
		return err
	}
	out, err := json.Marshal(report)
	if err != nil {
		return err
	}
	fmt.Fprintln(cmd.OutOrStdout(), string(out))
	return nil
}

// readTokenExpiries lists the token files in dir by name. A missing directory is not an error: a
// node that was never federated has none.
func readTokenExpiries(dir string) (tokenExpiryReport, error) {
	report := tokenExpiryReport{Tokens: []tokenExpiry{}}
	if !filepath.IsAbs(dir) {
		return report, fmt.Errorf("dir must be an absolute path")
	}
	entries, err := os.ReadDir(dir)
	if os.IsNotExist(err) {
		return report, nil
	}
	if err != nil {
		return report, err
	}
	for _, entry := range entries {
		if entry.IsDir() || !strings.HasSuffix(entry.Name(), tokenFileSuffix) {
			continue
		}
		item := tokenExpiry{File: entry.Name()}
		token, err := ocitoken.ReadTokenFile(filepath.Join(dir, entry.Name()))
		if err == nil {
			var exp time.Time
			if exp, err = ocitoken.ExpiresAt(token); err == nil {
				item.ExpiresAt = exp.Unix()
			}
		}
		if err != nil {
			item.Error = err.Error()
		}
		report.Tokens = append(report.Tokens, item)
	}
	sort.Slice(report.Tokens, func(i, j int) bool { return report.Tokens[i].File < report.Tokens[j].File })
	return report, nil
}
