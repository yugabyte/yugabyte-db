// Copyright (c) YugabyteDB, Inc.

package util

import (
	"context"
	"crypto/tls"
	"fmt"
	"slices"
	"strings"
)

// DefaultTLSCipherSuites returns the cipher suites the server accepts when none are configured: all
// the suites Go considers secure.
func DefaultTLSCipherSuites() []uint16 {
	ids := []uint16{}
	for _, suite := range tls.CipherSuites() {
		// CipherSuites() leaves out the insecure ones. The check is only to be cautious.
		if !suite.Insecure {
			ids = append(ids, suite.ID)
		}
	}
	return ids
}

// ParseTLSCipherSuites validates the IANA names of TLS 1.2 cipher suites, such as
// TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, and IDs, names.
func ParseTLSCipherSuites(names []string) ([]uint16, []string, error) {
	secure := map[string]*tls.CipherSuite{}
	for _, suite := range tls.CipherSuites() {
		secure[suite.Name] = suite
	}
	insecure := map[string]struct{}{}
	for _, suite := range tls.InsecureCipherSuites() {
		insecure[suite.Name] = struct{}{}
	}
	ids := []uint16{}
	distinctNames := []string{}
	for _, name := range names {
		name = strings.TrimSpace(name)
		if name == "" || slices.Contains(distinctNames, name) {
			continue
		}
		if _, yes := insecure[name]; yes {
			return ids, distinctNames, fmt.Errorf("TLS cipher suite %s is insecure", name)
		}
		suite, ok := secure[name]
		if !ok {
			return ids, distinctNames, fmt.Errorf("Unsupported TLS cipher suite %s", name)
		}
		if !slices.Contains(suite.SupportedVersions, tls.VersionTLS12) {
			return ids, distinctNames, fmt.Errorf(
				"TLS cipher suite %s is for TLS 1.3, whose suites are not configurable", name)
		}
		ids = append(ids, suite.ID)
		distinctNames = append(distinctNames, suite.Name)
	}
	return ids, distinctNames, nil
}

// ConfiguredTLSCipherSuites returns the cipher suite names stored in the config. Empty means the
// default.
func ConfiguredTLSCipherSuites(config *Config) []string {
	_, names, err := ParseTLSCipherSuites(config.StringSlice(NodeAgentTLSCipherSuitesKey))
	if err != nil {
		return []string{}
	}
	return names
}

// ServerTLSCipherSuites returns the IDs of the cipher suites the server accepts. It falls back to
// the default secure suites if the saved value is invalid, rather than refusing every handshake.
func ServerTLSCipherSuites(ctx context.Context, config *Config) []uint16 {
	names := config.StringSlice(NodeAgentTLSCipherSuitesKey)
	ids, _, err := ParseTLSCipherSuites(names)
	if err != nil {
		FileLogger().Errorf(ctx, "Invalid %s %q, using the default - %s",
			NodeAgentTLSCipherSuitesKey, names, err.Error())
		ids = nil
	}
	if len(ids) == 0 {
		ids = DefaultTLSCipherSuites()
	}
	return ids
}
