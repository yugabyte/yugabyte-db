/*
 * Copyright (c) YugabyteDB, Inc.
 */

package earutil

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"strings"
	"testing"

	"github.com/spf13/cobra"
	"github.com/spf13/viper"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	"github.com/yugabyte/yugabyte-db/managed/yba-cli/cmd/util"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

func kmsConfig(
	uuid, name, provider string, creds map[string]interface{},
) ybav2client.KmsConfiguration {
	return ybav2client.KmsConfiguration{
		Spec: &ybav2client.KmsConfigurationSpec{
			Name: &name, Provider: &provider, Credentials: creds,
		},
		Info: &ybav2client.KmsConfigurationInfo{Uuid: &uuid, InUse: ybav2client.PtrBool(true)},
	}
}

// fakeKMSServer serves configs in pages and records each request
type fakeKMSServer struct {
	configs  []ybav2client.KmsConfiguration
	requests []ybav2client.KmsConfigPagedQuerySpec
}

func (f *fakeKMSServer) page(
	spec ybav2client.KmsConfigPagedQuerySpec,
) (*ybav2client.KmsConfigPagedResp, error) {
	f.requests = append(f.requests, spec)
	offset, limit := int(spec.GetOffset()), int(spec.GetLimit())
	r := &ybav2client.KmsConfigPagedResp{}
	for i := offset; i < offset+limit && i < len(f.configs); i++ {
		r.Entities = append(r.Entities, f.configs[i])
	}
	r.SetHasNext(offset+limit < len(f.configs))
	return r, nil
}

// The v2 config must convert to what the v1 list gives for the same config
func TestToV1KMSConfigMatchesV1(t *testing.T) {
	creds := map[string]interface{}{
		util.AWSAccessKeyEnv: "AK**", util.AWSRegionEnv: "us-west-2", util.AWSCMKIDField: "k1",
	}
	got, ok, err := toV1KMSConfig(kmsConfig("u1", "n1", util.AWSEARType, creds))
	if err != nil || !ok {
		t.Fatalf("got ok %v, err %v", ok, err)
	}
	want, err := util.ConvertToKMSConfig(map[string]interface{}{
		"credentials": creds,
		"metadata": map[string]interface{}{
			"configUUID": "u1", "provider": util.AWSEARType, "in_use": true, "name": "n1",
		},
	})
	if err != nil {
		t.Fatal(err)
	}
	g, _ := json.Marshal(got)
	w, _ := json.Marshal(want)
	if string(g) != string(w) || got.AWS == nil || got.AWS.Region != "us-west-2" {
		t.Fatalf("got  %s\nwant %s", g, w)
	}
	if _, ok, _ := toV1KMSConfig(kmsConfig("u2", "n2", util.AWSEARType, nil)); ok {
		t.Fatal("a config with no credentials is left out by v1, got it kept")
	}
}

func collectKMS(
	f *fakeKMSServer, o util.PageOptions, name, code string,
) ([]util.KMSConfig, int, error) {
	o.FilteredFetch = true
	return util.CollectPages(o, kmsConfigPages(name, code, f.page), kmsConfigID)
}

func configNames(cs []util.KMSConfig) string {
	names := []string{}
	for _, c := range cs {
		names = append(names, c.Name)
	}
	return fmt.Sprint(names)
}

// Rows the client drops must not move the offset: it moves by the page size
func TestKMSConfigPagesFiltersOnClient(t *testing.T) {
	creds := map[string]interface{}{"k": "v"}
	f := &fakeKMSServer{}
	for i := 0; i < 7; i++ {
		provider := util.AWSEARType
		if i%2 == 1 {
			provider = util.GCPEARType
		}
		f.configs = append(f.configs,
			kmsConfig(fmt.Sprintf("u%d", i), fmt.Sprintf("n%d", i), provider, creds))
	}
	f.configs[2].Spec.Credentials = nil
	got, _, err := collectKMS(f, util.PageOptions{PageSize: 3}, "", "AWS")
	if err != nil {
		t.Fatalf("unexpected error: %v", err)
	}
	if want := "[n0 n4 n6]"; configNames(got) != want {
		t.Fatalf("got %v; want %s", configNames(got), want)
	}
	for i, r := range f.requests {
		if r.GetOffset() != int32(3*i) || r.GetLimit() != 3 {
			t.Errorf("request %d: offset %d limit %d; want %d 3", i, r.GetOffset(),
				r.GetLimit(), 3*i)
		}
	}
}

// --offset and --limit count matched configs, not server rows
func TestKMSConfigPagesOffsetCountsMatches(t *testing.T) {
	creds := map[string]interface{}{"k": "v"}
	f := &fakeKMSServer{}
	for _, n := range []string{"gcp-1", "gcp-2", "aws-1", "aws-2", "aws-3"} {
		provider := util.AWSEARType
		if n[:3] == "gcp" {
			provider = util.GCPEARType
		}
		f.configs = append(f.configs, kmsConfig("u-"+n, n, provider, creds))
	}
	o := util.PageOptions{Offset: 1, Limit: 1, PageSize: util.DefaultPageSize}
	got, next, err := collectKMS(f, o, "", "AWS")
	if err != nil || configNames(got) != "[aws-2]" || next != 2 {
		t.Fatalf("got %s next %d err %v; want [aws-2] 2", configNames(got), next, err)
	}
	if f.requests[0].GetOffset() != 0 || f.requests[0].GetLimit() != util.DefaultPageSize {
		t.Errorf("first request: offset %d limit %d; want 0 %d", f.requests[0].GetOffset(),
			f.requests[0].GetLimit(), util.DefaultPageSize)
	}
}

func TestListEARPagingFlagsNeedPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		cmd := &cobra.Command{}
		AddListPagingFlags(cmd)
		for _, f := range util.PagingFlags {
			if got := cmd.Flags().Lookup(f) != nil; got != (preview == "true") {
				t.Errorf("YBA_FF_PREVIEW=%q: --%s present = %v", preview, f, got)
			}
		}
	}
}

func TestListEARPagingFlagsNeedPagedAPI(t *testing.T) {
	t.Setenv("YBA_FF_PREVIEW", "true")
	cmd := &cobra.Command{}
	cmd.Flags().String("name", "", "")
	AddListPagingFlags(cmd)
	check := func() error {
		return util.CheckNoPagingFlags(cmd, "2025.2.0.0-b1")
	}
	if err := cmd.Flags().Set("name", "x"); err != nil {
		t.Fatal(err)
	}
	if err := check(); err != nil {
		t.Fatalf("--name works on v1: unexpected error: %v", err)
	}
	if err := cmd.Flags().Set("page-size", "10"); err != nil {
		t.Fatal(err)
	}
	if err := check(); err == nil {
		t.Fatal("--page-size on an old YBA: got no error")
	}
}

func TestListKMSConfigsUsesPagedAPIOnlyWithPreview(t *testing.T) {
	for _, preview := range []string{"", "true"} {
		t.Setenv("YBA_FF_PREVIEW", preview)
		var calls []string
		srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			calls = append(calls, r.Method+" "+r.URL.Path)
			w.Header().Set("Content-Type", "application/json")
			switch {
			case strings.HasSuffix(r.URL.Path, "/app_version"):
				_, _ = w.Write([]byte(`{"version":"2026.2.0.0-b1"}`))
			case strings.HasSuffix(r.URL.Path, "/kms_configs"):
				_, _ = w.Write([]byte(`[]`))
			case strings.HasSuffix(r.URL.Path, "/kms-configs/page"):
				_, _ = w.Write([]byte(`{"entities":[],"hasNext":false,"hasPrev":false}`))
			default:
				http.NotFound(w, r)
			}
		}))
		u, _ := url.Parse(srv.URL)
		insecure := viper.Get("insecure")
		viper.Set("insecure", true)
		c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
		viper.Set("insecure", insecure)
		if err != nil {
			t.Fatal(err)
		}
		c.CustomerUUID = "c1"
		cmd := &cobra.Command{}
		cmd.Flags().String("name", "", "")
		cmd.Flags().AddFlagSet(util.NewPagingFlags("configurations", 0, "", "", true))

		listKMSConfigs(cmd, c, "EAR", "")
		srv.Close()

		got := strings.Join(calls, ", ")
		usedPaged := strings.Contains(got, "/kms-configs/page")
		usedV1 := strings.Contains(got, "/kms_configs")
		if preview == "true" && (!usedPaged || usedV1) {
			t.Errorf("preview on: calls %q; want the paged API only", got)
		}
		if preview == "" && (usedPaged || !usedV1 || strings.Contains(got, "app_version")) {
			t.Errorf("preview off: calls %q; want only the v1 list", got)
		}
	}
}
