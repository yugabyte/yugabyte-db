// Copyright (c) YugabyteDB, Inc.

package nodeagent

import (
	"context"
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"node-agent/model"
	"os"
	"path/filepath"
	"reflect"
	"strconv"
	"strings"
	"testing"
)

func TestGenerateProviderPayload(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"provider_name":             "onprem-provider",
		"customer_uuid":             "customer-123",
		"provider_region_name":      "region-a",
		"provider_region_zone_name": "zone-a",
	}

	provider, err := m.generateProviderPayload(values)
	if err != nil {
		t.Fatalf("generateProviderPayload() error = %v", err)
	}

	want := &model.Provider{
		BasicInfo: model.BasicInfo{
			Name: "onprem-provider",
			Code: "onprem",
		},
		Cuuid: "customer-123",
		Details: model.ProviderDetails{
			SkipProvisioning:    true,
			InstallNodeExporter: true,
			NodeExporterPort:    9300,
			CloudInfo: model.CloudInfo{
				Onprem: model.OnPremCloudInfo{
					YbHomeDir:          "/home/yugabyte",
					UseClockbound:      false,
					EnableMultiTenancy: true,
					YnpManaged:         true,
				},
			},
		},
		Regions: []model.Region{
			{
				BasicInfo: model.BasicInfo{
					Name: "region-a",
					Code: "region-a",
				},
				Zones: []model.Zone{
					{
						BasicInfo: model.BasicInfo{
							Name: "zone-a",
							Code: "zone-a",
						},
					},
				},
			},
		},
	}
	if !reflect.DeepEqual(provider, want) {
		t.Fatalf("generateProviderPayload() = %#v, want %#v", provider, want)
	}
}

func TestGenerateProviderUpdatePayloadAddZone(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"provider_region_name":      "region-a",
		"provider_region_zone_name": "zone-b",
		"configure_cgroup":          false,
	}
	provider := &model.Provider{
		Regions: []model.Region{
			{
				BasicInfo: model.BasicInfo{Name: "region-a", Code: "region-a"},
				Zones: []model.Zone{
					{BasicInfo: model.BasicInfo{Name: "zone-a", Code: "zone-a"}},
				},
			},
		},
	}

	updated := m.generateProviderUpdatePayload(values, provider)
	if updated.Details.CloudInfo.Onprem.EnableMultiTenancy {
		t.Fatalf("EnableMultiTenancy = true, want false")
	}
	if len(updated.Regions) != 1 {
		t.Fatalf("Regions length = %d, want 1", len(updated.Regions))
	}
	if len(updated.Regions[0].Zones) != 2 {
		t.Fatalf("Zones length = %d, want 2", len(updated.Regions[0].Zones))
	}
	if updated.Regions[0].Zones[1].Code != "zone-b" {
		t.Fatalf("added zone code = %q, want zone-b", updated.Regions[0].Zones[1].Code)
	}
}

func TestGenerateProviderUpdatePayload_AddRegion(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"provider_region_name":      "region-b",
		"provider_region_zone_name": "zone-b",
	}
	provider := &model.Provider{
		Regions: []model.Region{
			{
				BasicInfo: model.BasicInfo{Name: "region-a", Code: "region-a"},
				Zones: []model.Zone{
					{BasicInfo: model.BasicInfo{Name: "zone-a", Code: "zone-a"}},
				},
			},
		},
	}

	updated := m.generateProviderUpdatePayload(values, provider)
	if len(updated.Regions) != 2 {
		t.Fatalf("Regions length = %d, want 2", len(updated.Regions))
	}
	newRegion := updated.Regions[1]
	if newRegion.Code != "region-b" || len(newRegion.Zones) != 1 ||
		newRegion.Zones[0].Code != "zone-b" {
		t.Fatalf("unexpected new region: %#v", newRegion)
	}
}

func TestGenerateInstanceTypePayloadSuccess(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"instance_type_name":         "c5.large",
		"instance_type_cores":        8.0,
		"instance_type_memory_size":  32.0,
		"instance_type_volume_size":  250.0,
		"instance_type_mount_points": "['/mnt/d0', '/mnt/d1']",
	}

	instanceType, err := m.generateInstanceTypePayload(values)
	if err != nil {
		t.Fatalf("generateInstanceTypePayload() error = %v", err)
	}

	want := &model.NodeInstanceType{
		IDKey: model.InstanceTypeKey{
			InstanceTypeCode: "c5.large",
		},
		Active:       true,
		ProviderUuid: "$provider_id",
		NumCores:     8.0,
		MemSizeGB:    32.0,
		Details: model.NodeInstanceTypeDetails{
			VolumeDetailsList: []model.VolumeDetails{
				{VolumeType: "SSD", VolumeSize: 250.0, MountPath: "/mnt/d0"},
				{VolumeType: "SSD", VolumeSize: 250.0, MountPath: "/mnt/d1"},
			},
		},
	}
	if !reflect.DeepEqual(instanceType, want) {
		t.Fatalf("generateInstanceTypePayload() = %#v, want %#v", instanceType, want)
	}
}

func TestGenerateInstanceTypePayloadMissingMountPoints(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"instance_type_name": "c5.large",
	}

	_, err := m.generateInstanceTypePayload(values)
	if err == nil {
		t.Fatalf("generateInstanceTypePayload() error = nil, want error")
	}
}

func TestGenerateInstanceTypePayloadRootMountPoint(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"instance_type_name":         "c5.large",
		"instance_type_cores":        8.0,
		"instance_type_memory_size":  32.0,
		"instance_type_volume_size":  250.0,
		"instance_type_mount_points": "['/', '/mnt']",
	}

	_, err := m.generateInstanceTypePayload(values)
	if err == nil {
		t.Fatalf("generateInstanceTypePayload() error = nil, want error for root mount point")
	}
}

func TestGenerateAddNodePayload(t *testing.T) {
	m := &InstallNodeAgent{}
	values := map[string]any{
		"node_external_fqdn":        "node.example.com",
		"provider_region_name":      "region-a",
		"provider_region_zone_name": "zone-a",
		"instance_type_name":        "c5.large",
		"node_name":                 "node-1",
	}

	payload := m.generateAddNodePayload(values)
	want := &model.NodeInstances{
		Nodes: []model.NodeDetails{
			{
				IP:           "node.example.com",
				Region:       "region-a",
				Zone:         "zone-a",
				InstanceType: "c5.large",
				InstanceName: "node-1",
			},
		},
	}
	if !reflect.DeepEqual(payload, want) {
		t.Fatalf("generateAddNodePayload() = %#v, want %#v", payload, want)
	}
}

func TestRenderTemplatesCloudSkips(t *testing.T) {
	m := NewInstallNodeAgent("/opt/ynp").(*InstallNodeAgent)
	values := map[string]any{"is_cloud": true}

	rendered, err := m.RenderTemplates(context.Background(), values)
	if err != nil {
		t.Fatalf("RenderTemplates() error = %v", err)
	}
	if rendered != nil {
		t.Fatalf("RenderTemplates() = %#v, want nil", rendered)
	}
}

func TestRenderTemplatesExistingProviderValidation(t *testing.T) {
	tests := []struct {
		name     string
		provider model.Provider
		wantErr  string
	}{
		{
			name: "sudo onprem rejected",
			provider: model.Provider{
				BasicInfo: model.BasicInfo{
					Name: "onprem-provider",
					Code: "onprem",
					Uuid: "provider-123",
				},
				Details: model.ProviderDetails{
					SkipProvisioning: false,
					CloudInfo: model.CloudInfo{
						Onprem: model.OnPremCloudInfo{YbHomeDir: "/home/yugabyte"},
					},
				},
				Regions: []model.Region{
					{
						BasicInfo: model.BasicInfo{Name: "region-a", Code: "region-a"},
						Zones: []model.Zone{
							{BasicInfo: model.BasicInfo{Name: "zone-a", Code: "zone-a"}},
						},
					},
				},
			},
			wantErr: "sudo provisioning",
		},
		{
			name: "non-onprem rejected",
			provider: model.Provider{
				BasicInfo: model.BasicInfo{
					Name: "aws-provider",
					Code: "aws",
					Uuid: "provider-123",
				},
				Details: model.ProviderDetails{SkipProvisioning: true},
			},
			wantErr: "not an on-prem",
		},
		{
			name: "node exporter port mismatch rejected",
			provider: model.Provider{
				BasicInfo: model.BasicInfo{
					Name: "onprem-provider",
					Code: "onprem",
					Uuid: "provider-123",
				},
				Details: model.ProviderDetails{
					SkipProvisioning: true,
					NodeExporterPort: 9301,
					CloudInfo: model.CloudInfo{
						Onprem: model.OnPremCloudInfo{
							YbHomeDir:          "/home/yugabyte",
							EnableMultiTenancy: true,
						},
					},
				},
				Regions: []model.Region{
					{
						BasicInfo: model.BasicInfo{Name: "region-a", Code: "region-a"},
						Zones: []model.Zone{
							{BasicInfo: model.BasicInfo{Name: "zone-a", Code: "zone-a"}},
						},
					},
				},
			},
			wantErr: "node exporter port (9301) does not match the configured value (9300)",
		},
		{
			name: "matching node exporter port accepted",
			provider: model.Provider{
				BasicInfo: model.BasicInfo{
					Name: "onprem-provider",
					Code: "onprem",
					Uuid: "provider-123",
				},
				Details: model.ProviderDetails{
					SkipProvisioning: true,
					NodeExporterPort: 9300,
					CloudInfo: model.CloudInfo{
						Onprem: model.OnPremCloudInfo{
							YbHomeDir:          "/home/yugabyte",
							EnableMultiTenancy: true,
						},
					},
				},
				Regions: []model.Region{
					{
						BasicInfo: model.BasicInfo{Name: "region-a", Code: "region-a"},
						Zones: []model.Zone{
							{BasicInfo: model.BasicInfo{Name: "zone-a", Code: "zone-a"}},
						},
					},
				},
			},
		},
		{
			name: "manual onprem accepted",
			provider: model.Provider{
				BasicInfo: model.BasicInfo{
					Name: "onprem-provider",
					Code: "onprem",
					Uuid: "provider-123",
				},
				Details: model.ProviderDetails{
					SkipProvisioning: true,
					CloudInfo: model.CloudInfo{
						Onprem: model.OnPremCloudInfo{
							YbHomeDir:          "/home/yugabyte",
							EnableMultiTenancy: true,
						},
					},
				},
				Regions: []model.Region{
					{
						BasicInfo: model.BasicInfo{Name: "region-a", Code: "region-a"},
						Zones: []model.Zone{
							{BasicInfo: model.BasicInfo{Name: "zone-a", Code: "zone-a"}},
						},
					},
				},
			},
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			server := httptest.NewServer(
				http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
					switch {
					case strings.Contains(r.URL.RawQuery, "name="):
						if err := json.NewEncoder(w).Encode([]model.Provider{tt.provider}); err != nil {
							t.Errorf("failed to encode provider: %v", err)
						}
					case strings.Contains(r.URL.Path, "/instance_types/"):
						if err := json.NewEncoder(w).Encode(model.NodeInstanceType{
							InstanceTypeCode: "c5.large",
							Details: model.NodeInstanceTypeDetails{
								VolumeDetailsList: []model.VolumeDetails{
									{MountPath: "/mnt/d0"},
								},
							},
						}); err != nil {
							t.Errorf("failed to encode instance type: %v", err)
						}
					case strings.HasSuffix(r.URL.Path, "/nodes/list"):
						if err := json.NewEncoder(w).Encode([]model.NodeInstance{}); err != nil {
							t.Errorf("failed to encode node instances: %v", err)
						}
					default:
						http.NotFound(w, r)
					}
				}),
			)
			defer server.Close()

			tmpDir := t.TempDir()
			m := NewInstallNodeAgent(tmpDir).(*InstallNodeAgent)
			values := map[string]any{
				"url":                        server.URL,
				"api_key":                    "test-api-key",
				"customer_uuid":              "customer-123",
				"provider_name":              tt.provider.Name(),
				"yb_home_dir":                "/home/yugabyte",
				"provider_region_name":       "region-a",
				"provider_region_zone_name":  "zone-a",
				"configure_cgroup":           true,
				"instance_type_name":         "c5.large",
				"instance_type_mount_points": "['/mnt/d0']",
				"tmp_directory":              tmpDir,
				"yb_user_id":                 "1000",
				"node_external_fqdn":         "10.0.0.1",
				"node_name":                  "node-1",
			}

			_, err := m.RenderTemplates(context.Background(), values)
			if tt.wantErr != "" {
				if err == nil || !strings.Contains(err.Error(), tt.wantErr) {
					t.Fatalf(
						"RenderTemplates() error = %v, want error containing %q",
						err,
						tt.wantErr,
					)
				}
				return
			}
			if err != nil {
				t.Fatalf("RenderTemplates() error = %v", err)
			}
		})
	}
}

func TestCheckIfNodeInstanceAlreadyExists(t *testing.T) {
	tests := []struct {
		name      string
		instances []model.NodeInstance
		input     model.NodeDetails
		wantExist bool
		wantErr   string
	}{
		{
			name:      "no matching ip",
			instances: []model.NodeInstance{},
			input: model.NodeDetails{
				IP:           "10.0.0.1",
				Region:       "region-a",
				Zone:         "zone-a",
				InstanceType: "c5.large",
				InstanceName: "node-1",
			},
			wantExist: false,
		},
		{
			name: "matching node",
			instances: []model.NodeInstance{
				{
					InstanceName: "node-1",
					Details: model.NodeDetails{
						IP:           "10.0.0.1",
						Region:       "region-a",
						Zone:         "zone-a",
						InstanceType: "c5.large",
					},
				},
			},
			input: model.NodeDetails{
				IP:           "10.0.0.1",
				Region:       "region-a",
				Zone:         "zone-a",
				InstanceType: "c5.large",
				InstanceName: "node-1",
			},
			wantExist: true,
		},
		{
			name: "different region",
			instances: []model.NodeInstance{
				{
					InstanceName: "node-1",
					Details: model.NodeDetails{
						IP:           "10.0.0.1",
						Region:       "region-b",
						Zone:         "zone-a",
						InstanceType: "c5.large",
					},
				},
			},
			input: model.NodeDetails{
				IP:           "10.0.0.1",
				Region:       "region-a",
				Zone:         "zone-a",
				InstanceType: "c5.large",
				InstanceName: "node-1",
			},
			wantErr: "already exists in different region/zone",
		},
		{
			name: "different instance type",
			instances: []model.NodeInstance{
				{
					InstanceName: "node-1",
					Details: model.NodeDetails{
						IP:           "10.0.0.1",
						Region:       "region-a",
						Zone:         "zone-a",
						InstanceType: "m5.large",
					},
				},
			},
			input: model.NodeDetails{
				IP:           "10.0.0.1",
				Region:       "region-a",
				Zone:         "zone-a",
				InstanceType: "c5.large",
				InstanceName: "node-1",
			},
			wantErr: "already exists with different instance type",
		},
		{
			name: "different instance name",
			instances: []model.NodeInstance{
				{
					InstanceName: "node-old",
					Details: model.NodeDetails{
						IP:           "10.0.0.1",
						Region:       "region-a",
						Zone:         "zone-a",
						InstanceType: "c5.large",
					},
				},
			},
			input: model.NodeDetails{
				IP:           "10.0.0.1",
				Region:       "region-a",
				Zone:         "zone-a",
				InstanceType: "c5.large",
				InstanceName: "node-1",
			},
			wantErr: "already exists with different instance name",
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			server := httptest.NewServer(
				http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
					if err := json.NewEncoder(w).Encode(tt.instances); err != nil {
						t.Errorf("failed to encode response: %v", err)
					}
				}),
			)
			defer server.Close()

			m := &InstallNodeAgent{}
			values := map[string]any{
				"url":           server.URL,
				"api_key":       "test-api-key",
				"customer_uuid": "customer-123",
				"provider_id":   "provider-123",
			}

			exists, err := m.checkIfNodeInstanceAlreadyExists(
				context.Background(),
				values,
				&tt.input,
			)
			if tt.wantErr != "" {
				if err == nil || !strings.Contains(err.Error(), tt.wantErr) {
					t.Fatalf(
						"checkIfNodeInstanceAlreadyExists() error = %v, want error containing %q",
						err,
						tt.wantErr,
					)
				}
				return
			}
			if err != nil {
				t.Fatalf("checkIfNodeInstanceAlreadyExists() error = %v", err)
			}
			if exists != tt.wantExist {
				t.Fatalf("checkIfNodeInstanceAlreadyExists() = %v, want %v", exists, tt.wantExist)
			}
		})
	}
}

func TestCreateInstanceIfNotExists(t *testing.T) {
	tests := []struct {
		name         string
		instanceType *model.NodeInstanceType
		mountPoints  string
		wantCreate   bool
		wantErr      string
	}{
		{
			name: "existing instance type matching mounts",
			instanceType: &model.NodeInstanceType{
				InstanceTypeCode: "c5.large",
				Active:           true,
				Details: model.NodeInstanceTypeDetails{
					VolumeDetailsList: []model.VolumeDetails{
						{MountPath: "/mnt/d0"},
						{MountPath: "/mnt/d1"},
					},
				},
			},
			mountPoints: "['/mnt/d0', '/mnt/d1']",
		},
		{
			name: "existing instance type mismatched mounts",
			instanceType: &model.NodeInstanceType{
				InstanceTypeCode: "c5.large",
				Active:           true,
				Details: model.NodeInstanceTypeDetails{
					VolumeDetailsList: []model.VolumeDetails{
						{MountPath: "/mnt/d0"},
					},
				},
			},
			mountPoints: "['/mnt/d0', '/mnt/d1']",
			wantErr:     "mount paths",
		},
		{
			name: "existing instance type mounts different order",
			instanceType: &model.NodeInstanceType{
				InstanceTypeCode: "c5.large",
				Active:           true,
				Details: model.NodeInstanceTypeDetails{
					VolumeDetailsList: []model.VolumeDetails{
						{MountPath: "/mnt/d0"},
						{MountPath: "/mnt/d1"},
					},
				},
			},
			mountPoints: "['/mnt/d1', '/mnt/d0']",
			wantErr:     "mount paths",
		},
		{
			// Inactive types are not listed by the installer, so they are recreated and their
			// old mounts are not enforced.
			name: "inactive instance type creates payload",
			instanceType: &model.NodeInstanceType{
				InstanceTypeCode: "c5.large",
				Details: model.NodeInstanceTypeDetails{
					VolumeDetailsList: []model.VolumeDetails{
						{MountPath: "/mnt/d0"},
					},
				},
			},
			mountPoints: "['/mnt/d0', '/mnt/d1']",
			wantCreate:  true,
		},
		{
			name:        "instance type missing creates payload",
			mountPoints: "['/mnt/d0']",
			wantCreate:  true,
		},
	}

	for _, tt := range tests {
		t.Run(tt.name, func(t *testing.T) {
			server := httptest.NewServer(
				http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
					if tt.instanceType == nil {
						http.NotFound(w, r)
						return
					}
					if err := json.NewEncoder(w).Encode(tt.instanceType); err != nil {
						t.Errorf("failed to encode instance type: %v", err)
					}
				}),
			)
			defer server.Close()

			tmpDir := t.TempDir()
			m := &InstallNodeAgent{}
			values := map[string]any{
				"url":                        server.URL,
				"api_key":                    "test-api-key",
				"customer_uuid":              "customer-123",
				"instance_type_name":         "c5.large",
				"instance_type_cores":        8.0,
				"instance_type_memory_size":  32.0,
				"instance_type_volume_size":  250.0,
				"instance_type_mount_points": tt.mountPoints,
				"tmp_directory":              tmpDir,
				"yb_user_id":                 "1000",
			}
			provider := &model.Provider{BasicInfo: model.BasicInfo{Uuid: "provider-123"}}

			err := m.createInstanceIfNotExists(context.Background(), values, provider)
			if tt.wantErr != "" {
				if err == nil || !strings.Contains(err.Error(), tt.wantErr) {
					t.Fatalf(
						"createInstanceIfNotExists() error = %v, want error containing %q",
						err,
						tt.wantErr,
					)
				}
				return
			}
			if err != nil {
				t.Fatalf("createInstanceIfNotExists() error = %v", err)
			}
			payloadPath := filepath.Join(
				tmpDir,
				"ynp-node-agent-"+strconv.Itoa(os.Geteuid()),
				"create_instance.json",
			)
			_, statErr := os.Stat(payloadPath)
			if tt.wantCreate {
				if statErr != nil {
					t.Fatalf("expected create_instance.json, stat error = %v", statErr)
				}
			} else if statErr == nil {
				t.Fatalf("create_instance.json was created, want none")
			}
		})
	}
}

func TestYbaPayloadDirUsesEffectiveUser(t *testing.T) {
	tmpDir := t.TempDir()
	m := &InstallNodeAgent{}
	// yb_user_id names the yb user, which may not be the user running YNP. A root run and a
	// --noroot run must not share the directory.
	values := map[string]any{"tmp_directory": tmpDir, "yb_user_id": "1994"}
	want := filepath.Join(tmpDir, "ynp-node-agent-"+strconv.Itoa(os.Geteuid()))
	if got := m.ybaPayloadDir(values); got != want {
		t.Fatalf("ybaPayloadDir() = %s, want %s", got, want)
	}
}

func TestCleanupRemovesStalePayloadFiles(t *testing.T) {
	tmpDir := t.TempDir()
	m := &InstallNodeAgent{}
	values := map[string]any{"tmp_directory": tmpDir}
	dir := m.ybaPayloadDir(values)
	if err := os.Mkdir(dir, 0750); err != nil {
		t.Fatal(err)
	}
	stale := filepath.Join(dir, "add_node_to_provider.json")
	if err := os.WriteFile(stale, []byte("{}"), 0640); err != nil {
		t.Fatal(err)
	}
	if err := m.cleanup(values); err != nil {
		t.Fatalf("cleanup() error = %v", err)
	}
	if _, err := os.Stat(stale); !os.IsNotExist(err) {
		t.Fatalf("stale payload file still present, stat error = %v", err)
	}
}
