// Copyright (c) YugabyteDB, Inc.

package db

import (
	"crypto/tls"
	"testing"

	"github.com/jackc/pgx/v5"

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

func TestUseClientCert(t *testing.T) {
	want := &tls.Certificate{}
	get := func(*tls.CertificateRequestInfo) (*tls.Certificate, error) { return want, nil }

	cc, err := pgx.ParseConfig("host='h1,h2,h3' port='5433,5433,5433' user='u' sslmode='require'")
	if err != nil {
		t.Fatal(err)
	}
	if err := useClientCert(cc, get); err != nil {
		t.Fatal(err)
	}
	tlsConfigs := []*tls.Config{cc.TLSConfig}
	for _, fb := range cc.Fallbacks {
		tlsConfigs = append(tlsConfigs, fb.TLSConfig)
	}
	for i, tc := range tlsConfigs {
		if tc == nil || tc.GetClientCertificate == nil {
			t.Fatalf("TLS config %d has no client certificate", i)
		}
		if got, _ := tc.GetClientCertificate(nil); got != want {
			t.Errorf("TLS config %d returns another certificate", i)
		}
	}

	cc, err = pgx.ParseConfig("host='h' user='u' sslmode='disable'")
	if err != nil {
		t.Fatal(err)
	}
	if err := useClientCert(cc, get); err == nil {
		t.Error("expected an error without TLS")
	}
}
