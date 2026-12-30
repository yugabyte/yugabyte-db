/*
 * Copyright (c) YugabyteDB, Inc.
 */

package universe

import (
	"testing"

	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

func TestDefaultReleaseVersion(t *testing.T) {
	rel := func(version, state string) ybaclient.ResponseRelease {
		return ybaclient.ResponseRelease{Version: version, State: state}
	}
	cases := []struct {
		name         string
		providerType string
		releases     []ybaclient.ResponseRelease
		want         string
		wantErr      bool
	}{
		{"none", util.AWSProviderType, nil, "", true},
		{"newest active", util.AWSProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.3.1-b6", "ACTIVE"), rel("2026.1.4.0-b90", "ACTIVE")},
			"2026.1.4.0-b90", false},
		{"newest disabled", util.AWSProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.3.1-b6", "ACTIVE"), rel("2026.1.4.0-b90", "DISABLED")},
			"2026.1.3.1-b6", false},
		{"newest deleted", util.AWSProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.3.1-b6", "ACTIVE"), rel("2026.1.4.0-b90", "DELETED")},
			"2026.1.3.1-b6", false},
		{"newest incomplete on VM", util.AWSProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.3.1-b6", "ACTIVE"), rel("2026.1.4.0-b90", "INCOMPLETE")},
			"2026.1.3.1-b6", false},
		{"only incomplete on VM", util.OnpremProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.4.0-b90", "INCOMPLETE")},
			"", true},
		{"newest incomplete on Kubernetes", util.K8sProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.3.1-b6", "ACTIVE"), rel("2026.1.4.0-b90", "INCOMPLETE")},
			"2026.1.4.0-b90", false},
		{"all disabled", util.K8sProviderType, []ybaclient.ResponseRelease{
			rel("2026.1.3.1-b6", "DISABLED"), rel("2026.1.4.0-b90", "DISABLED")},
			"", true},
	}
	for _, c := range cases {
		got, err := defaultReleaseVersion(c.releases, c.providerType)
		if (err != nil) != c.wantErr {
			t.Errorf("%s: got error %v, want error %v", c.name, err, c.wantErr)
		}
		if got != c.want {
			t.Errorf("%s: got %q, want %q", c.name, got, c.want)
		}
	}
}
