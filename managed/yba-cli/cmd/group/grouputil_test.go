/*
 * Copyright (c) YugabyteDB, Inc.
 */

package group

import (
	"encoding/json"
	"fmt"
	"net/http"
	"net/http/httptest"
	"net/url"
	"reflect"
	"strings"
	"testing"
	"time"

	"github.com/sirupsen/logrus"
	"github.com/spf13/viper"
	ybav2client "github.com/yugabyte/platform-go-client/v2"
	ybaAuthClient "github.com/yugabyte/yugabyte-db/managed/yba-cli/internal/client"
)

var testGroups = []ybav2client.AuthGroupToRolesMapping{
	*ybav2client.NewAuthGroupToRolesMapping("dba-team", "OIDC", nil),
	*ybav2client.NewAuthGroupToRolesMapping("cn=ops,dc=example,dc=com", "LDAP", nil),
	*ybav2client.NewAuthGroupToRolesMapping("Admins", "LDAP", nil),
	*ybav2client.NewAuthGroupToRolesMapping("admins", "OIDC", nil),
}

func identifiers(groups []ybav2client.AuthGroupToRolesMapping) []string {
	ids := []string{}
	for _, g := range groups {
		ids = append(ids, g.GetGroupIdentifier())
	}
	return ids
}

func TestFilterGroups(t *testing.T) {
	tests := []struct {
		code, name string
		want       []string
	}{
		{"", "DBA-TEAM", []string{"dba-team"}},
		{"ldap", "CN=OPS,DC=EXAMPLE,DC=COM", []string{"cn=ops,dc=example,dc=com"}},
		{"", "admins", []string{"Admins", "admins"}},
		{"LDAP", "dba-team", []string{}},
		{"", "dba", []string{}},
	}
	for _, tc := range tests {
		t.Run(tc.code+"/"+tc.name, func(t *testing.T) {
			got := identifiers(filterGroups(testGroups, tc.code, tc.name))
			if !reflect.DeepEqual(got, tc.want) {
				t.Errorf("got %v, want %v", got, tc.want)
			}
		})
	}
}

func TestPickOneGroup(t *testing.T) {
	tests := []struct {
		name, wantID    string
		preferExactCase bool
		wantErr         bool
	}{
		{name: "DBA-TEAM", wantID: "dba-team"},
		{name: "admins", wantID: "admins", preferExactCase: true},
		{name: "admins", wantErr: true},
		{name: "ADMINS", preferExactCase: true, wantErr: true},
		{name: "nope", preferExactCase: true, wantErr: true},
	}
	for _, tc := range tests {
		t.Run(fmt.Sprintf("%s/prefer=%t", tc.name, tc.preferExactCase), func(t *testing.T) {
			got, err := pickOneGroup(
				filterGroups(testGroups, "", tc.name), tc.name, tc.preferExactCase)
			if (err != nil) != tc.wantErr || (err == nil && got.GetGroupIdentifier() != tc.wantID) {
				t.Errorf("got %q, %v; want %q, error %v",
					got.GetGroupIdentifier(), err, tc.wantID, tc.wantErr)
			}
		})
	}
}

// fakeGroupServer serves groups as the group list, role "sys" as a system role and every other
// role as custom, and records each group update request.
func fakeGroupServer(
	t *testing.T,
	groups []ybav2client.AuthGroupToRolesMapping,
) (*ybaAuthClient.AuthAPIClient, func() [][]ybav2client.AuthGroupToRolesMapping) {
	t.Helper()
	var puts [][]ybav2client.AuthGroupToRolesMapping
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		switch {
		case strings.HasSuffix(r.URL.Path, "/customers/c1/auth/group-mappings"):
			if r.Method == http.MethodGet {
				_ = json.NewEncoder(w).Encode(groups)
				return
			}
			var body []ybav2client.AuthGroupToRolesMapping
			if err := json.NewDecoder(r.Body).Decode(&body); err != nil {
				t.Errorf("decode update: %v", err)
			}
			puts = append(puts, body)
		case strings.Contains(r.URL.Path, "/customers/c1/rbac/role/"):
			roleType := "Custom"
			if strings.HasSuffix(r.URL.Path, "/sys") {
				roleType = "System"
			}
			_ = json.NewEncoder(w).Encode(map[string]string{"roleType": roleType})
		default:
			t.Errorf("unexpected request %s %s", r.Method, r.URL.Path)
			http.NotFound(w, r)
		}
	}))
	t.Cleanup(srv.Close)
	u, _ := url.Parse(srv.URL)
	insecure := viper.Get("insecure")
	t.Cleanup(func() { viper.Set("insecure", insecure) })
	viper.Set("insecure", true)
	c, err := ybaAuthClient.NewAuthAPIClientInitialize(u, "token")
	if err != nil {
		t.Fatal(err)
	}
	c.CustomerUUID = "c1"
	return c, func() [][]ybav2client.AuthGroupToRolesMapping { return puts }
}

// newGroup gives every role a resource group and the group a creation date, so a test can see
// whether update keeps or clears them.
func newGroup(name, authCode, uuid string, roles ...string) ybav2client.AuthGroupToRolesMapping {
	defs := make([]ybav2client.RoleResourceDefinition, 0, len(roles))
	for _, r := range roles {
		def := *ybav2client.NewRoleResourceDefinition(r)
		def.SetResourceGroup(*ybav2client.NewResourceGroup([]ybav2client.ResourceDefinition{
			*ybav2client.NewResourceDefinition("UNIVERSE", true),
		}))
		defs = append(defs, def)
	}
	g := *ybav2client.NewAuthGroupToRolesMapping(name, authCode, defs)
	g.SetUuid(uuid)
	g.SetCreationDate(time.Date(2026, 1, 1, 0, 0, 0, 0, time.UTC))
	return g
}

func TestUpdateGroupSendsOnlyTheNamedGroup(t *testing.T) {
	authAPI, puts := fakeGroupServer(t, []ybav2client.AuthGroupToRolesMapping{
		newGroup("dba-team", "OIDC", "g1", "r1", "r2", "sys"),
		newGroup("ops", "LDAP", "g2", "r1"),
	})
	updateGroup(authAPI, UpdateParams{groupName: "DBA-TEAM", removeRoles: []string{"r1"}})
	sent := puts()
	if len(sent) != 1 || len(sent[0]) != 1 {
		t.Fatalf("want one update with one group, got %+v", sent)
	}
	got := sent[0][0]
	if got.GetGroupIdentifier() != "dba-team" || got.GetUuid() != "g1" || got.GetType() != "OIDC" {
		t.Errorf("sent %s/%s/%s, want dba-team/g1/OIDC",
			got.GetGroupIdentifier(), got.GetUuid(), got.GetType())
	}
	if got.CreationDate != nil {
		t.Errorf("sent creation date %v, want none", got.CreationDate)
	}
	roles := got.GetRoleResourceDefinitions()
	if len(roles) != 2 || roles[0].GetRoleUuid() != "r2" || roles[1].GetRoleUuid() != "sys" {
		t.Fatalf("sent roles %+v, want r2 and sys", roles)
	}
	if !roles[0].HasResourceGroup() || roles[1].HasResourceGroup() {
		t.Errorf("want r2 to keep its resource group and sys to have none, got %+v", roles)
	}
}

func TestUpdateGroupRefusesNameOfTwoGroups(t *testing.T) {
	authAPI, puts := fakeGroupServer(t, []ybav2client.AuthGroupToRolesMapping{
		newGroup("Admins", "LDAP", "g1", "r1"),
		newGroup("admins", "OIDC", "g2", "r1"),
	})
	type exited struct{}
	logger := logrus.StandardLogger()
	exitFunc := logger.ExitFunc
	t.Cleanup(func() { logger.ExitFunc = exitFunc })
	logger.ExitFunc = func(int) { panic(exited{}) }
	defer func() {
		if _, ok := recover().(exited); !ok {
			t.Error("update did not exit")
		}
		if sent := puts(); len(sent) != 0 {
			t.Errorf("update sent %+v, want nothing", sent)
		}
	}()
	updateGroup(authAPI, UpdateParams{groupName: "admins", removeRoles: []string{"r1"}})
}
