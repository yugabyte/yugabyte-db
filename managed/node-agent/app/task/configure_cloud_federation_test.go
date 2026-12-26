// Copyright (c) YugabyteDB, Inc.

package task

import (
	"context"
	"node-agent/app/task/module"
	pb "node-agent/generated/service"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"testing"
)

func gcsHandler(audience string) *ConfigureCloudFederation {
	return &ConfigureCloudFederation{
		param: &pb.ConfigureCloudFederationInput{
			SourceCloud: pb.ConfigureCloudFederationInput_AWS,
			TargetCloud: pb.ConfigureCloudFederationInput_GCP,
			Config: &pb.ConfigureCloudFederationInput_Gcs{
				Gcs: &pb.GcsConfig{Audience: audience},
			},
		},
	}
}

// The stamp/no-op decision hinges on desiredStateHash being stable for identical inputs and
// sensitive to every input that changes an on-node artifact — otherwise we'd either restart YBC
// on every backup or fail to restart after a real config change.
func TestDesiredStateHash(t *testing.T) {
	mustHash := func(h *ConfigureCloudFederation, ybHome string) string {
		t.Helper()
		s, err := h.desiredStateHash(ybHome)
		if err != nil {
			t.Fatalf("unexpected error: %v", err)
		}
		return s
	}

	audA := "//iam.googleapis.com/projects/1/locations/global/workloadIdentityPools/p/providers/a"
	audB := "//iam.googleapis.com/projects/1/locations/global/workloadIdentityPools/p/providers/b"
	gcs1 := mustHash(gcsHandler(audA), "/home/yugabyte")
	gcs1b := mustHash(gcsHandler(audA), "/home/yugabyte")
	if gcs1 != gcs1b {
		t.Errorf("hash not stable for identical inputs: %s vs %s", gcs1, gcs1b)
	}
	if gcs2 := mustHash(gcsHandler(audB), "/home/yugabyte"); gcs1 == gcs2 {
		t.Error("hash must change when the audience changes")
	}
	if gcsHome := mustHash(gcsHandler(audA), "/other/home"); gcs1 == gcsHome {
		t.Error("hash must change when ybHome changes")
	}

	// Missing required inputs must error, not silently hash.
	if _, err := gcsHandler("").desiredStateHash("/h"); err == nil {
		t.Error("expected error for empty audience")
	}
}

func s3Handler(roleArn, audience, profile string) *ConfigureCloudFederation {
	return &ConfigureCloudFederation{
		param: &pb.ConfigureCloudFederationInput{
			SourceCloud: pb.ConfigureCloudFederationInput_GCP,
			TargetCloud: pb.ConfigureCloudFederationInput_AWS,
			Config: &pb.ConfigureCloudFederationInput_S3{
				S3: &pb.S3Config{
					RoleArn:     roleArn,
					Audience:    audience,
					ProfileName: profile,
				},
			},
		},
	}
}

// S3-on-GCP mirror of TestDesiredStateHash: stable for identical inputs, sensitive to every field
// that changes an on-node artifact (roleArn / audience / profileName / ybHome).
func TestDesiredStateHashS3(t *testing.T) {
	mustHash := func(h *ConfigureCloudFederation, ybHome string) string {
		t.Helper()
		s, err := h.desiredStateHash(ybHome)
		if err != nil {
			t.Fatalf("unexpected error: %v", err)
		}
		return s
	}

	roleA := "arn:aws:iam::123456789012:role/yb-federation"
	roleB := "arn:aws:iam::123456789012:role/yb-other"
	aud := "//iam.googleapis.com/projects/1/locations/global/workloadIdentityPools/p/providers/a"
	prof := "yb-cross-cloud-federation"

	base := mustHash(s3Handler(roleA, aud, prof), "/home/yugabyte")
	if again := mustHash(s3Handler(roleA, aud, prof), "/home/yugabyte"); base != again {
		t.Errorf("hash not stable for identical inputs: %s vs %s", base, again)
	}
	if h := mustHash(s3Handler(roleB, aud, prof), "/home/yugabyte"); base == h {
		t.Error("hash must change when roleArn changes")
	}
	if h := mustHash(s3Handler(roleA, aud+"b", prof), "/home/yugabyte"); base == h {
		t.Error("hash must change when audience changes")
	}
	if h := mustHash(s3Handler(roleA, aud, prof+"2"), "/home/yugabyte"); base == h {
		t.Error("hash must change when profileName changes")
	}
	if h := mustHash(s3Handler(roleA, aud, prof), "/other/home"); base == h {
		t.Error("hash must change when ybHome changes")
	}
}

// validateS3Inputs is the shell-injection guard: every field is interpolated into a rendered
// shell script / ~/.aws/config block, so metacharacter-bearing inputs must be rejected.
func TestValidateS3Inputs(t *testing.T) {
	roleA := "arn:aws:iam::123456789012:role/yb-federation"
	aud := "//iam.googleapis.com/projects/1/locations/global/workloadIdentityPools/p/providers/a"
	prof := "yb-cross-cloud-federation"

	if err := validateS3Inputs(s3Handler(roleA, aud, prof).param.GetS3()); err != nil {
		t.Errorf("valid inputs rejected: %v", err)
	}
	bad := []struct {
		name               string
		role, aud, profile string
	}{
		{"empty roleArn", "", aud, prof},
		{"malformed roleArn", "not-an-arn", aud, prof},
		{"roleArn injection", "arn:aws:iam::123456789012:role/x'; rm -rf /", aud, prof},
		{"empty audience", roleA, "", prof},
		{"audience injection", roleA, "aud\"; rm -rf /", prof},
		{"audience space", roleA, "aud with space", prof},
		{"empty profile", roleA, aud, ""},
		{"profile injection", roleA, aud, "p'; rm -rf /"},
	}
	for _, tc := range bad {
		if err := validateS3Inputs(&pb.S3Config{
			RoleArn: tc.role, Audience: tc.aud, ProfileName: tc.profile,
		}); err == nil {
			t.Errorf("%s: expected validation error, got nil", tc.name)
		}
	}
}

func TestDesiredStateHashTargets(t *testing.T) {
	gcp := &pb.FederationTarget{
		TargetCloud: pb.ConfigureCloudFederationInput_GCP,
		Config:      &pb.FederationTarget_Gcs{Gcs: &pb.GcsConfig{Audience: testAudience}},
	}
	aws := &pb.FederationTarget{
		TargetCloud: pb.ConfigureCloudFederationInput_AWS,
		Config:      &pb.FederationTarget_S3{S3: s3Handler(testRoleArn, testAudience, "p").param.GetS3()},
	}
	hash := func(h *ConfigureCloudFederation) string {
		got, err := h.desiredStateHash(testHome)
		if err != nil {
			t.Fatal(err)
		}
		return got
	}
	of := func(targets ...*pb.FederationTarget) string {
		return hash(&ConfigureCloudFederation{
			param: &pb.ConfigureCloudFederationInput{Targets: targets}})
	}
	legacy := gcsHandler(testAudience)
	legacy.param.SourceCloud = pb.ConfigureCloudFederationInput_CLOUD_PROVIDER_UNSPECIFIED
	if of(gcp) != hash(legacy) {
		t.Error("one target must hash like the single-target fields, or YBC is restarted")
	}
	if of(gcp, aws) != of(aws, gcp) || of(gcp, aws) == of(gcp) || of(gcp, aws) == of(aws) {
		t.Error("the hash must depend on which targets are set, not on their order")
	}
	bad := &ConfigureCloudFederation{param: &pb.ConfigureCloudFederationInput{
		Targets: []*pb.FederationTarget{gcp, {TargetCloud: pb.ConfigureCloudFederationInput_AWS}}}}
	if _, err := bad.desiredStateHash(testHome); err == nil {
		t.Error("expected an error for a target without settings")
	}
}

func TestTargetFilesPresent(t *testing.T) {
	home := t.TempDir()
	h := &ConfigureCloudFederation{param: &pb.ConfigureCloudFederationInput{
		Targets: []*pb.FederationTarget{
			{TargetCloud: pb.ConfigureCloudFederationInput_GCP},
			{TargetCloud: pb.ConfigureCloudFederationInput_AWS},
		}}}
	write := func(path, content string) {
		if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(path, []byte(content), 0600); err != nil {
			t.Fatal(err)
		}
	}
	write(filepath.Join(federationDir(home), gcpFedCredsFileName), "{}")
	if h.targetFilesPresent(home) {
		t.Error("want false with only the GCS file")
	}
	write(filepath.Join(federationDir(home), awsCredentialProcessScriptName), "")
	write(filepath.Join(home, ".aws", "config"), awsConfigBlockBegin)
	if !h.targetFilesPresent(home) {
		t.Error("want true with both targets' files")
	}
}

func TestDroppedTargetSteps(t *testing.T) {
	const userProfile = "[default]\nregion = us-west-2\n"
	block := awsConfigBlockBegin + "\n[profile p]\n" + awsConfigBlockEnd + "\n"
	for name, tc := range map[string]struct {
		handler         *ConfigureCloudFederation
		gcsKept, s3Kept bool
	}{
		"gcs only": {gcsHandler(testAudience), true, false},
		"s3 only":  {s3Handler(testRoleArn, testAudience, "p"), false, true},
	} {
		t.Run(name, func(t *testing.T) {
			home := t.TempDir()
			gcs := filepath.Join(federationDir(home), gcpFedCredsFileName)
			script := filepath.Join(federationDir(home), awsCredentialProcessScriptName)
			awsConfig := filepath.Join(home, ".aws", "config")
			for path, content := range map[string]string{
				gcs: "{}", script: "", awsConfig: userProfile + block,
			} {
				if err := os.MkdirAll(filepath.Dir(path), 0700); err != nil {
					t.Fatal(err)
				}
				if err := os.WriteFile(path, []byte(content), 0600); err != nil {
					t.Fatal(err)
				}
			}
			for _, step := range tc.handler.droppedTargetSteps(home) {
				if out, err := exec.Command("sh", "-c", step.Cmd).CombinedOutput(); err != nil {
					t.Fatalf("%s: %v %s", step.Desc, err, out)
				}
			}
			want := userProfile
			if tc.s3Kept {
				want += block
			}
			got, err := os.ReadFile(awsConfig)
			if err != nil || string(got) != want {
				t.Errorf("aws config: want %q, got %q (%v)", want, got, err)
			}
			if federationPathExists(gcs) != tc.gcsKept || federationPathExists(script) != tc.s3Kept {
				t.Errorf("gcs creds %t, s3 script %t",
					federationPathExists(gcs), federationPathExists(script))
			}
		})
	}
}

func TestFederationEnvTemplate(t *testing.T) {
	const gcs = "GOOGLE_APPLICATION_CREDENTIALS=/c.json"
	const s3 = "AWS_PROFILE=p\nAWS_CONFIG_FILE=/config"
	path := filepath.Join("../../resources/templates/server", federationEnvTemplate)
	for _, c := range []struct {
		values map[string]any
		want   string
	}{
		{map[string]any{"gcp_creds_path": "/c.json"}, gcs},
		{map[string]any{"aws_profile": "p", "aws_config_path": "/config"}, s3},
		{map[string]any{
			"gcp_creds_path": "/c.json", "aws_profile": "p", "aws_config_path": "/config",
		}, gcs + "\n" + s3},
	} {
		// Strictly, as setup does.
		got, err := module.ResolveTemplateStrict(context.Background(), c.values, path, true)
		if err != nil || strings.TrimSpace(got) != c.want {
			t.Errorf("want %q, got %q (%v)", c.want, got, err)
		}
	}
}

// Every (source, target) pair: a node configured for any other would get credentials that cannot
// work.
func TestValidateFederationDirection(t *testing.T) {
	const none, aws, gcp, oci = pb.ConfigureCloudFederationInput_CLOUD_PROVIDER_UNSPECIFIED,
		pb.ConfigureCloudFederationInput_AWS, pb.ConfigureCloudFederationInput_GCP,
		pb.ConfigureCloudFederationInput_OCI
	for pair, ok := range map[[2]pb.ConfigureCloudFederationInput_CloudProvider]bool{
		{aws, gcp}: true, {gcp, aws}: true, {oci, gcp}: true, {none, gcp}: true, {none, aws}: true,
		{aws, aws}: false, {gcp, gcp}: false, {aws, none}: false, {gcp, none}: false,
		{oci, aws}: false, {aws, oci}: false, {gcp, oci}: false, {oci, oci}: false,
	} {
		if err := validateFederationDirection(pair[0], pair[1]); (err == nil) != ok {
			t.Errorf("%s -> %s: want supported=%t, got %v", pair[0], pair[1], ok, err)
		}
	}
	// The check runs before any artifact is rendered.
	h := gcsHandler("//iam.googleapis.com/projects/1/providers/a")
	h.param.SourceCloud = gcp
	if _, err := h.desiredStateHash("/home/yugabyte"); err == nil {
		t.Error("GCP -> GCS hashed, want an unsupported-direction error")
	}
}

// System-level installs run only the sudo commands earlier releases ran, never sudo bash -c, so a
// node whose sudoers allows just mkdir, cp and chmod keeps working after an upgrade.
func TestSystemLevelInstallStepsUseOnlyMkdirCpChmod(t *testing.T) {
	var sudoCmds []string
	for _, step := range systemLevelInstallSteps("/h/.staged-u", "/etc/systemd/system/x.d", "u", "u") {
		for _, cmd := range strings.Split(step.Cmd, " && ") {
			if strings.HasPrefix(cmd, "sudo ") {
				sudoCmds = append(sudoCmds, strings.Fields(cmd)[1])
			}
		}
	}
	if got := strings.Join(sudoCmds, ","); got != "mkdir,cp,chmod" {
		t.Errorf("sudo runs %s, want mkdir,cp,chmod", got)
	}
}
