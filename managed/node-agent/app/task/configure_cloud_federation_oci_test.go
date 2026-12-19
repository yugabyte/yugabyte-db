// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"encoding/base64"
	"encoding/json"
	"fmt"
	"node-agent/app/task/module"
	pb "node-agent/generated/service"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

const (
	testAudience = "//iam.googleapis.com/projects/1/locations/global/" +
		"workloadIdentityPools/p/providers/a"
	testDomain    = "https://idcs-abc123.identity.oraclecloud.com"
	testRoleArn   = "arn:aws:iam::123456789012:role/r"
	testHome      = "/home/yugabyte"
	testBin       = testHome + "/node-agent/pkg/bin/node-agent"
	testTokenFile = testHome + "/.yugabyte/federation/oci-identity-token.jwt"
)

func ociHandler(audience, domain string) *ConfigureCloudFederation {
	h := gcsHandler(audience)
	h.param.SourceCloud = pb.ConfigureCloudFederationInput_OCI
	if domain != "" {
		h.param.OciSource = &pb.OciSourceConfig{IdentityDomainUrl: domain}
	}
	return h
}

func TestDesiredStateHashOciSource(t *testing.T) {
	// Stamped on every node federated from AWS: a change would restart YBC on all of them.
	const aws = "cb1a04e5aa9ed3bd9c7db93f72f1500c72ebe049a6397987fb1b5bdff4fe311a"
	if got, err := gcsHandler(testAudience).desiredStateHash(testHome); err != nil || got != aws {
		t.Errorf("AWS-source hash changed: %s, %v", got, err)
	}
	hash := func(audience, domain, home string) string {
		got, err := ociHandler(audience, domain).desiredStateHash(home)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	base := hash(testAudience, testDomain, testHome)
	if base != hash(testAudience, testDomain, testHome) || base == aws ||
		base == hash(testAudience+"x", testDomain, testHome) ||
		base == hash(testAudience, "https://idcs-x.identity.oraclecloud.com", testHome) ||
		base == hash(testAudience, testDomain, "/home/other") {
		t.Error("the hash must be stable and change with the source, audience, domain and home")
	}
	for want, h := range map[string]*ConfigureCloudFederation{
		"ociSource config is required": ociHandler(testAudience, ""),
		"invalid identity domain":      ociHandler(testAudience, "http://insecure.example.com"),
		"audience":                     ociHandler("not a valid audience!!", testDomain),
		"unsupported federation":       {param: &pb.ConfigureCloudFederationInput{}},
		"is not supported":             awsToAws(),
	} {
		if _, err := h.desiredStateHash(testHome); !strings.Contains(fmt.Sprint(err), want) {
			t.Errorf("want an error with %q, got %v", want, err)
		}
	}
}

func awsToAws() *ConfigureCloudFederation {
	h := s3Handler(testRoleArn, testAudience, "p")
	h.param.SourceCloud = pb.ConfigureCloudFederationInput_AWS
	return h
}

func ociS3Handler(audience, domain string) *ConfigureCloudFederation {
	h := s3Handler(testRoleArn, audience, "p")
	h.param.SourceCloud = pb.ConfigureCloudFederationInput_OCI
	if domain != "" {
		h.param.OciSource = &pb.OciSourceConfig{IdentityDomainUrl: domain}
	}
	return h
}

func TestDesiredStateHashOciToS3(t *testing.T) {
	hash := func(h *ConfigureCloudFederation, home string) string {
		got, err := h.desiredStateHash(home)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	base := hash(ociS3Handler(testAudience, testDomain), testHome)
	gcpSource := s3Handler(testRoleArn, testAudience, "p")
	other := ociS3Handler(testAudience, "https://idcs-x.identity.oraclecloud.com")
	roleB := ociS3Handler(testAudience, testDomain)
	roleB.param.GetS3().RoleArn = "arn:aws:iam::123456789012:role/other"
	if base != hash(ociS3Handler(testAudience, testDomain), testHome) ||
		base == hash(gcpSource, testHome) || base == hash(other, testHome) ||
		base == hash(roleB, testHome) || base == hash(ociS3Handler(testAudience, testDomain), "/h") {
		t.Error("the hash must be stable and change with the source, domain, role and home")
	}
	// The audience is not used on the node, so changing it must not restart YBC.
	if base != hash(ociS3Handler(testAudience+"x", testDomain), testHome) {
		t.Error("the audience must not change the OCI -> S3 hash")
	}
	for want, h := range map[string]*ConfigureCloudFederation{
		"ociSource config is required": ociS3Handler(testAudience, ""),
		"invalid identity domain":      ociS3Handler(testAudience, "http://insecure.example.com"),
	} {
		if _, err := h.desiredStateHash(testHome); !strings.Contains(fmt.Sprint(err), want) {
			t.Errorf("want an error with %q, got %v", want, err)
		}
	}
}

// The OCI variant reads the refresher's token file and never the GCE metadata server.
func TestAwsCredentialProcessTemplateOci(t *testing.T) {
	render := func(tokenFile string) string {
		path := filepath.Join("../../resources/templates/server", awsCredentialProcessTemplate)
		out, err := module.ResolveTemplateStrict(context.Background(), map[string]any{
			"audience": testAudience, "role_arn": testRoleArn, "token_file": tokenFile,
		}, path, true)
		if err != nil {
			t.Fatal(err)
		}
		return out
	}
	oci, gce := render(testTokenFile), render("")
	for _, want := range []string{`jwt=$(cat "` + testTokenFile + `"`, "AssumeRoleWithWebIdentity"} {
		if !strings.Contains(oci, want) {
			t.Errorf("missing %q in the OCI script:\n%s", want, oci)
		}
	}
	if strings.Contains(oci, "metadata.google.internal") || strings.Contains(oci, "AUDIENCE") {
		t.Errorf("the OCI script must not use the GCE metadata server:\n%s", oci)
	}
	if !strings.Contains(gce, "metadata.google.internal") || strings.Contains(gce, "cat ") {
		t.Errorf("the GCE script changed:\n%s", gce)
	}
}

// These paths go into a systemd unit, where a quote, newline, % or $ is syntax.
func TestValidateUnitPath(t *testing.T) {
	for p, ok := range map[string]bool{
		testBin: true, testTokenFile: true, "/opt/yb_data+1/x@y": true, "": false,
		"rel/path": false, `/home/y"ugabyte`: false, "/home/a;b": false, "/home/a'b": false,
		"/home/yugabyte\nExecStartPre=/bin/evil": false, "/home/yugabyte/%h": false,
		"/home/$USER/x": false, "/home/with space/x": false, `/home/a\b`: false,
	} {
		if err := validateUnitPath("path", p); (err == nil) != ok {
			t.Errorf("%q: want accepted=%t, got %v", p, ok, err)
		}
	}
}

func TestOciTemplates(t *testing.T) {
	render := func(name string, values map[string]any) string { // strictly, as setup does
		t.Helper()
		path := filepath.Join("../../resources/templates/server", name)
		out, err := module.ResolveTemplateStrict(context.Background(), values, path, true)
		if err != nil {
			t.Fatalf("rendering %s: %v", name, err)
		}
		return out
	}
	var creds map[string]any
	out := render(gcpFedCredsOciTemplate,
		map[string]any{"audience": testAudience, "token_file": testTokenFile})
	err := json.Unmarshal([]byte(out), &creds)
	if want := map[string]any{
		"universe_domain": "googleapis.com", "type": "external_account", "audience": testAudience,
		"subject_token_type": "urn:ietf:params:oauth:token-type:jwt",
		"token_url":          "https://sts.googleapis.com/v1/token",
		"credential_source":  map[string]any{"file": testTokenFile},
		"token_info_url":     "https://sts.googleapis.com/v1/introspect",
	}; err != nil || !reflect.DeepEqual(creds, want) {
		t.Errorf("unexpected credential (%v):\n%s", err, out)
	}
	unit := func(name string, system bool) string {
		return render(name, map[string]any{
			"use_system_level_systemd": system, "user_name": "yugabyte", "node_agent_bin": testBin,
			"identity_domain_url": testDomain, "token_file": testTokenFile, "fips_enabled": "true",
		})
	}
	exec := fmt.Sprintf(`ExecStart="%s" federation oci-token --identity-domain-url "%s" `+
		`--output "%s" --fips_enabled=true`, testBin, testDomain, testTokenFile)
	user, system := unit(ociTokenServiceTemplate, false), unit(ociTokenServiceTemplate, true)
	if strings.Contains(user, "User=") {
		t.Errorf("a user-level unit already runs as the user:\n%s", user)
	}
	for got, want := range map[string][]string{
		user:   {"Type=oneshot", exec},
		system: {"Type=oneshot", exec, "User=yugabyte", "Group=yugabyte"},
		unit(ociTokenTimerTemplate, false): {
			"Unit=" + ociTokenServiceName, "OnUnitActiveSec=20min", "WantedBy=timers.target"},
	} {
		for _, w := range want {
			if !strings.Contains(got, w) {
				t.Errorf("missing %q in:\n%s", w, got)
			}
		}
	}
	// A token outlives the timer's 20 minutes and, just before the next run, still counts as fresh.
	if interval := 20 * time.Minute; ociTokenMinLifetime <= interval ||
		ociTokenMinLifetime-interval <= ociTokenMinRemaining {
		t.Errorf("min lifetime %s, refresh interval %s and min remaining %s do not fit",
			ociTokenMinLifetime, interval, ociTokenMinRemaining)
	}
}

// A stopped refresher must not look configured: the token's expiry decides, not the file's age.
func TestOciTokenFresh(t *testing.T) {
	token := filepath.Join(t.TempDir(), ociTokenFileName)
	if ociTokenFresh(token) {
		t.Error("a missing token file must not count as fresh")
	}
	for _, margin := range []time.Duration{time.Minute, -time.Minute} { // either side of the floor
		exp := time.Now().Add(ociTokenMinRemaining + margin).Unix()
		claims := []byte(fmt.Sprintf(`{"exp":%d}`, exp))
		jwt := "eyJhbGciOiJSUzI1NiJ9." + base64.RawURLEncoding.EncodeToString(claims) + ".c2ln"
		for _, age := range []time.Duration{0, 2 * time.Hour} {
			mtime := time.Now().Add(-age)
			if os.WriteFile(token, []byte(jwt), 0600) != nil ||
				os.Chtimes(token, mtime, mtime) != nil {
				t.Fatal("could not write the token file")
			}
			if got := ociTokenFresh(token); got != (margin > 0) {
				t.Errorf("%s past the floor, written %s ago: fresh = %t", margin, age, got)
			}
		}
	}
}

func TestDropStaleOciRefresher(t *testing.T) {
	for name, tc := range map[string]struct {
		handler *ConfigureCloudFederation
		removed bool
	}{
		"aws source removes the refresher": {gcsHandler(testAudience), true},
		"gcp source removes the refresher": {
			s3Handler("arn:aws:iam::123456789012:role/r", testAudience, "p"), true,
		},
		"oci source keeps the refresher": {ociHandler(testAudience, testDomain), false},
	} {
		t.Run(name, func(t *testing.T) {
			called := false
			err := tc.handler.dropStaleOciRefresher(context.Background(), func(context.Context) error {
				called = true
				return nil
			})
			if err != nil {
				t.Fatalf("unexpected error: %v", err)
			}
			if called != tc.removed {
				t.Errorf("remove called = %v, want %v", called, tc.removed)
			}
		})
	}
}
