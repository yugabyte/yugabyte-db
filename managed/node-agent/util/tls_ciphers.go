// Copyright (c) YugabyteDB, Inc.

package util

import (
	"context"
	"crypto/fips140"
	"crypto/tls"
	"fmt"
	"slices"
	"strings"
)

// fipsTLS12Suites are the TLS 1.2 suites that are both in tls.CipherSuites() and allowed by Go in
// FIPS 140-3 mode. Go drops the others at handshake time without an error. TestFipsTLS12Suites
// checks this list against Go.
var fipsTLS12Suites = []uint16{
	tls.TLS_ECDHE_ECDSA_WITH_AES_128_GCM_SHA256,
	tls.TLS_ECDHE_ECDSA_WITH_AES_256_GCM_SHA384,
	tls.TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256,
	tls.TLS_ECDHE_RSA_WITH_AES_256_GCM_SHA384,
}

// DefaultTLSCipherSuites returns the cipher suites the server accepts when none are configured: all
// the suites Go considers secure. In FIPS mode Go narrows them to fipsTLS12Suites.
func DefaultTLSCipherSuites() []uint16 {
	ids := []uint16{}
	for _, suite := range tls.CipherSuites() {
		ids = append(ids, suite.ID)
	}
	return ids
}

func parseTLSCipherSuite(name string) (uint16, string, error) {
	for _, suite := range tls.CipherSuites() {
		if suite.Name != name {
			continue
		}
		if !slices.Contains(suite.SupportedVersions, tls.VersionTLS12) {
			return 0, "", fmt.Errorf(
				"TLS cipher suite %s is for TLS 1.3, whose suites are not configurable", name)
		}
		if fips140.Enabled() && !slices.Contains(fipsTLS12Suites, suite.ID) {
			return 0, "", fmt.Errorf("TLS cipher suite %s is not allowed in FIPS mode", name)
		}
		return suite.ID, suite.Name, nil
	}
	for _, suite := range tls.InsecureCipherSuites() {
		if suite.Name == name {
			return 0, "", fmt.Errorf("TLS cipher suite %s is insecure", name)
		}
	}
	return 0, "", fmt.Errorf("Unsupported TLS cipher suite %s", name)
}

// usableTLSCipherSuites returns the IDs and names of the valid suites, and the errors for the
// others.
func usableTLSCipherSuites(names []string) ([]uint16, []string, []error) {
	ids, valid, errs := []uint16{}, []string{}, []error{}
	for _, name := range names {
		name = strings.TrimSpace(name)
		if name == "" || slices.Contains(valid, name) {
			continue
		}
		id, canonical, err := parseTLSCipherSuite(name)
		if err != nil {
			errs = append(errs, err)
			continue
		}
		ids = append(ids, id)
		valid = append(valid, canonical)
	}
	return ids, valid, errs
}

// ParseTLSCipherSuites validates the IANA names of TLS 1.2 cipher suites, such as
// TLS_ECDHE_RSA_WITH_AES_128_GCM_SHA256, and fails on any invalid one. It is for values being set.
func ParseTLSCipherSuites(names []string) ([]uint16, []string, error) {
	ids, valid, errs := usableTLSCipherSuites(names)
	if len(errs) > 0 {
		return ids, valid, errs[0]
	}
	return ids, valid, nil
}

// ConfiguredTLSCipherSuites returns the saved names the server uses. Empty means the default.
func ConfiguredTLSCipherSuites(config *Config) []string {
	_, valid, _ := usableTLSCipherSuites(config.StringSlice(NodeAgentTLSCipherSuitesKey))
	return valid
}

// ServerTLSCipherSuites returns the IDs of the cipher suites the server accepts. A saved list can
// go invalid without an edit, after a Go upgrade or in FIPS mode, so invalid names are dropped and
// logged, and the default is used only when none is left. As long as a valid entry is present, default
// is not used. This does not loosen the security.
func ServerTLSCipherSuites(ctx context.Context, config *Config) []uint16 {
	ids, _, errs := usableTLSCipherSuites(config.StringSlice(NodeAgentTLSCipherSuitesKey))
	for _, err := range errs {
		FileLogger().Errorf(ctx, "Ignoring %s entry - %s", NodeAgentTLSCipherSuitesKey, err.Error())
	}
	if len(ids) == 0 {
		return DefaultTLSCipherSuites()
	}
	return ids
}
