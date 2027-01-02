/*
 * Copyright (c) YugabyteDB, Inc.
 */

package client

import (
	"context"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"

	ybaclient "github.com/yugabyte/platform-go-client"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
)

// YBA versions that match kept artifacts by file ID or URL delete an S3 or GCS artifact, which is
// listed with neither, so the update must not reach them.
func TestUpdateNewReleaseRestUnmatchableArtifact(t *testing.T) {
	s3 := util.UpdateReleaseArtifact{Platform: "LINUX", Architecture: "x86_64"}
	byURL := util.UpdateReleaseArtifact{Platform: "KUBERNETES", PackageURL: "https://example.com/yb"}
	for _, tc := range []struct {
		name, version string
		artifacts     []util.UpdateReleaseArtifact
		wantSent      bool
	}{
		{"old stable, S3", "2025.2.3.0-b10", []util.UpdateReleaseArtifact{byURL, s3}, false},
		{"old preview, S3", "2.29.0.0-b692", []util.UpdateReleaseArtifact{s3}, false},
		{"old stable, URL", "2025.2.3.0-b10", []util.UpdateReleaseArtifact{byURL}, true},
		{"new stable, S3", "2026.1.0.0-b2", []util.UpdateReleaseArtifact{s3}, true},
		{"new preview, S3", "2.29.0.0-b693", []util.UpdateReleaseArtifact{s3}, true},
	} {
		t.Run(tc.name, func(t *testing.T) {
			sent := false
			srv := httptest.NewServer(http.HandlerFunc(
				func(w http.ResponseWriter, r *http.Request) {
					w.Header().Set("Content-Type", "application/json")
					if r.Method == http.MethodPut {
						sent = true
						w.Write([]byte(`{"success":true}`))
						return
					}
					w.Write([]byte(`{"version":"` + tc.version + `"}`))
				}))
			defer srv.Close()
			u, err := url.Parse(srv.URL)
			if err != nil {
				t.Fatal(err)
			}
			cfg := ybaclient.NewConfiguration()
			cfg.Host, cfg.Scheme = u.Host, u.Scheme
			a := &AuthAPIClient{
				ctx:        context.Background(),
				APIClient:  ybaclient.NewAPIClient(cfg),
				RestClient: &RestAPIClient{Client: srv.Client(), Host: u.Host, Scheme: u.Scheme},
			}

			_, err = a.UpdateNewReleaseRest("uuid", util.UpdateReleaseRequest{Artifacts: tc.artifacts})
			if sent != tc.wantSent {
				t.Errorf("update sent: %t, want %t (error: %v)", sent, tc.wantSent, err)
			}
			if tc.wantSent && err != nil {
				t.Errorf("got error %v", err)
			}
			if !tc.wantSent && (err == nil || !strings.Contains(err.Error(), "would delete")) {
				t.Errorf("got error %v, want one that says the artifact would be deleted", err)
			}
		})
	}
}
