/*
 * Copyright (c) YugabyteDB, Inc.
 */

package group

import (
	"fmt"
	"reflect"
	"testing"

	ybav2client "github.com/yugabyte/platform-go-client/v2"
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
