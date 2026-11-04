// Copyright (c) YugabyteDB, Inc.

package db

import (
	"testing"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/config"
)

func TestConnString(t *testing.T) {
	got := connString(config.DBConfig{
		Hosts:       []string{"yb-tserver-0.yb:5433", "yb-tserver-1.yb", "[::1]:5434"},
		Name:        "yb_drain_guard",
		User:        "drain_guard",
		SSLMode:     "verify-full",
		SSLRootCert: "/opt/certs/ca.crt",
	})
	want := "host='yb-tserver-0.yb,yb-tserver-1.yb,::1' port='5433,5433,5434' dbname='yb_drain_guard' " +
		"user='drain_guard' sslmode='verify-full' application_name=drain-guard sslrootcert='/opt/certs/ca.crt'"
	if got != want {
		t.Fatalf("got  %s\nwant %s", got, want)
	}

	got = connString(
		config.DBConfig{
			Hosts:       []string{"h"},
			Name:        "d",
			User:        "u",
			SSLMode:     "disable",
			SSLRootCert: "/x",
		},
	)
	if want := "host='h' port='5433' dbname='d' user='u' sslmode='disable' application_name=drain-guard"; got != want {
		t.Fatalf("got  %s\nwant %s", got, want)
	}
}
