// Copyright (c) YugabyteDB, Inc.

package util

import (
	"context"
	"crypto/fips140"
	"crypto/tls"
	"fmt"
	"slices"
	"strings"
	"sync/atomic"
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

var loadedTLSCipherSuites atomic.Pointer[TLSCipherSuitesInUse]

// TLSCipherSuitesInUse is what the server accepts, so YBA can compare it with what it configured.
type TLSCipherSuitesInUse struct {
	// IANA names of the TLS 1.2 suites.
	Names []string
	// IsDefault is true when no saved name is usable.
	IsDefault bool
}

// DefaultTLSCipherSuites returns the IDs and names of the TLS 1.2 cipher suites the server accepts
// when none are configured: all the ones Go considers secure, or in FIPS mode fipsTLS12Suites, as Go
// narrows them. Go ignores the list for TLS 1.3.
func DefaultTLSCipherSuites() ([]uint16, []string) {
	ids, names := []uint16{}, []string{}
	for _, suite := range tls.CipherSuites() {
		if !slices.Contains(suite.SupportedVersions, tls.VersionTLS12) {
			continue
		}
		if fips140.Enabled() && !slices.Contains(fipsTLS12Suites, suite.ID) {
			continue
		}
		ids = append(ids, suite.ID)
		names = append(names, suite.Name)
	}
	return ids, names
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
// logged, and the default is used only when none is left. The server never accepts more than was
// configured.
func ServerTLSCipherSuites(ctx context.Context, config *Config) []uint16 {
	ids, names, errs := usableTLSCipherSuites(config.StringSlice(NodeAgentTLSCipherSuitesKey))
	for _, err := range errs {
		FileLogger().Errorf(ctx, "Ignoring %s entry - %s", NodeAgentTLSCipherSuitesKey, err.Error())
	}
	isDefault := len(ids) == 0
	if isDefault {
		ids, names = DefaultTLSCipherSuites()
	}
	loadedTLSCipherSuites.Store(&TLSCipherSuitesInUse{Names: names, IsDefault: isDefault})
	return ids
}

// LoadedTLSCipherSuites returns the suites from the last ServerTLSCipherSuites call, or nil if
// the server has not built its TLS config.
func LoadedTLSCipherSuites() *TLSCipherSuitesInUse {
	return loadedTLSCipherSuites.Load()
}
