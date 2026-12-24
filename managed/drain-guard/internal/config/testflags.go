// Copyright (c) YugabyteDB, Inc.

//go:build !testpods

package config

import "github.com/spf13/pflag"

// bindTestFlags registers nothing: a release build has no test-only flags.
func (f *Flags) bindTestFlags(*pflag.FlagSet, func(string) string) {}
