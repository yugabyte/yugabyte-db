// Copyright (c) YugabyteDB, Inc.

package dbclient

import (
	"context"
	"net/http"
	"net/http/httptest"
	"slices"
	"sort"
	"strings"
	"testing"
	"time"
)

// Responses captured from a 2025.2 universe.
const (
	tserversJSON = `{"a7c7e001-ab2b-438e-b48e-b00142e3118c":{` +
		`"10.9.68.77:9000":{"time_since_hb":"0.6s","time_since_hb_sec":0.55,"status":"ALIVE","uptime_seconds":14813,"permanent_uuid":"4b546d3ddb7945669080acc27b57db5f"},` +
		`"10.9.198.28:9000":{"time_since_hb":"75.0s","time_since_hb_sec":75.0,"status":"DEAD","uptime_seconds":0,"permanent_uuid":"66B0D7AEB344481D9BEF5BCE01D0A66E"}}}`
	mastersJSON = `{"masters":[` +
		`{"instance_id":{"permanent_uuid":"ab8a36a8e1634195acf0d102d295f252","instance_seqno":1794852938830157,"start_time_us":1794852938830157},` +
		`"registration":{"private_rpc_addresses":[{"host":"10.8.0.12","port":7100}],"broadcast_addresses":[{"host":"yb-master-1.yb-masters.yb.svc.cluster.local","port":7100}],"http_addresses":[{"host":"10.8.0.12","port":7000}]},"role":"FOLLOWER"},` +
		`{"instance_id":{"permanent_uuid":"a702fba2310c4a3a98116a6f43943979","instance_seqno":1794852938797846,"start_time_us":1794852938797846},` +
		`"registration":{"private_rpc_addresses":[{"host":"10.9.68.77","port":7100}]},"error":{"code":"UNKNOWN_ERROR","status":{"code":"NETWORK_ERROR"}}},` +
		`{"instance_id":{"permanent_uuid":"","instance_seqno":0},"error":{"code":"UNKNOWN_ERROR"}}]}`
)

func serve(t *testing.T, routes map[string]string) *httptest.Server {
	t.Helper()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		body, ok := routes[r.URL.Path]
		if !ok {
			http.NotFound(w, r)
			return
		}
		_, _ = w.Write([]byte(body))
	}))
	t.Cleanup(srv.Close)
	return srv
}

func client(srvs ...*httptest.Server) *MasterAPI {
	c := &MasterAPI{HTTP: http.DefaultClient}
	for _, s := range srvs {
		c.BaseURLs = append(c.BaseURLs, s.URL)
	}
	return c
}

func TestListTabletServers(t *testing.T) {
	srv := serve(t, map[string]string{"/api/v1/tablet-servers": tserversJSON})
	ts, err := client(srv).ListTabletServers(context.Background())
	if err != nil || len(ts) != 2 {
		t.Fatalf("tservers=%+v err=%v", ts, err)
	}
	sort.Slice(ts, func(i, j int) bool { return ts[i].UUID < ts[j].UUID })
	alive, dead := ts[0], ts[1]
	if alive.UUID != "4b546d3ddb7945669080acc27b57db5f" || !alive.Alive ||
		len(alive.Hosts) != 1 || alive.Hosts[0] != "10.9.68.77" ||
		alive.Uptime != 14813*time.Second || alive.Seqno != 0 ||
		alive.HeartbeatAge != 550*time.Millisecond {
		t.Fatalf("alive tserver = %+v", alive)
	}
	// Lower-cased UUID; a DEAD tserver has no uptime.
	if dead.UUID != "66b0d7aeb344481d9bef5bce01d0a66e" || dead.Alive || dead.Uptime != 0 ||
		dead.HeartbeatAge != 75*time.Second {
		t.Fatalf("dead tserver = %+v", dead)
	}
}

// From 2026.2 a tserver is listed with its process start time, which becomes its Seqno.
func TestListTabletServersStartTime(t *testing.T) {
	body := `{"p":{"10.9.68.77:9000":{"time_since_hb_sec":0.5,"status":"ALIVE",` +
		`"uptime_seconds":60,"start_time_us":1794852938830157,"permanent_uuid":"aaaa"}}}`
	srv := serve(t, map[string]string{"/api/v1/tablet-servers": body})
	ts, err := client(srv).ListTabletServers(context.Background())
	if err != nil || len(ts) != 1 || ts[0].Seqno != 1794852938830157 {
		t.Fatalf("tservers=%+v err=%v", ts, err)
	}
}

func TestListUnderReplicatedTablets(t *testing.T) {
	want := []UnderReplicatedTablet{
		{TableUUID: "t1", TabletUUID: "tab1"},
		{TableUUID: "t1", TabletUUID: "tab2"},
	}
	// Every listed tablet counts, read replicas included: tab1 misses a live replica,
	// tab2 only a read replica.
	bodies := map[string]string{
		"2026.2+": `{"underreplicated_tablets":[` +
			`{"table_uuid":"t1","tablet_uuid":"tab1","expected_num_replicas":3,"underreplicated_placements":["p"],` +
			`"missing_replicas":[{"placement_uuid":"p","is_live":true,"missing_replicas":1,"placement_blocks":[]}]},` +
			`{"table_uuid":"t1","tablet_uuid":"tab2","expected_num_replicas":4,"underreplicated_placements":["rr"],` +
			`"missing_replicas":[{"placement_uuid":"rr","is_live":false,"missing_replicas":1,"placement_blocks":[]}]}]}`,
		// Before 2026.2 there is no missing_replicas.
		"before 2026.2": `{"underreplicated_tablets":[` +
			`{"table_uuid":"t1","tablet_uuid":"tab1","underreplicated_placements":["p"]},` +
			`{"table_uuid":"t1","tablet_uuid":"tab2","underreplicated_placements":["rr"]}]}`,
	}
	for name, body := range bodies {
		srv := serve(t, map[string]string{"/api/v1/tablet-under-replication": body})
		tablets, err := client(srv).ListUnderReplicatedTablets(context.Background())
		if err != nil || !slices.Equal(tablets, want) {
			t.Fatalf("%s: tablets=%+v err=%v", name, tablets, err)
		}
	}

	srv := serve(
		t,
		map[string]string{"/api/v1/tablet-under-replication": `{"underreplicated_tablets":[]}`},
	)
	if tablets, err := client(srv).ListUnderReplicatedTablets(context.Background()); err != nil ||
		len(tablets) != 0 {
		t.Fatalf("none: tablets=%+v err=%v", tablets, err)
	}
	srv = serve(
		t,
		map[string]string{"/api/v1/tablet-under-replication": `{"error":"Not the leader"}`},
	)
	if _, err := client(srv).ListUnderReplicatedTablets(context.Background()); err == nil ||
		!strings.Contains(err.Error(), "Not the leader") {
		t.Fatalf("error: err = %v", err)
	}
}

func TestListTabletServersError(t *testing.T) {
	srv := serve(t, map[string]string{"/api/v1/tablet-servers": `{"error":"Not the leader"}`})
	if _, err := client(srv).ListTabletServers(context.Background()); err == nil ||
		!strings.Contains(err.Error(), "Not the leader") {
		t.Fatalf("err = %v", err)
	}
	srv = serve(
		t,
		map[string]string{"/api/v1/tablet-servers": `{"p":{"h:9000":{"status":"ALIVE"}}}`},
	)
	if _, err := client(srv).ListTabletServers(context.Background()); err == nil ||
		!strings.Contains(err.Error(), "no permanent_uuid") {
		t.Fatalf("missing UUID: err = %v", err)
	}
}

func TestListMasters(t *testing.T) {
	srv := serve(t, map[string]string{"/api/v1/masters": mastersJSON})
	ms, err := client(srv).ListMasters(context.Background())
	// The master without a UUID is skipped.
	if err != nil || len(ms) != 2 {
		t.Fatalf("masters=%+v err=%v", ms, err)
	}
	up, down := ms[0], ms[1]
	if !up.Alive ||
		strings.Join(
			up.Hosts,
			",",
		) != "10.8.0.12,yb-master-1.yb-masters.yb.svc.cluster.local,10.8.0.12" ||
		up.Seqno != 1794852938830157 {
		t.Fatalf("reachable master = %+v", up)
	}
	if down.Alive || strings.Join(down.Hosts, ",") != "10.9.68.77" {
		t.Fatalf("unreachable master = %+v", down)
	}

	// The endpoint answers {} when the master could not list them.
	srv = serve(t, map[string]string{"/api/v1/masters": `{}`})
	if _, err := client(srv).ListMasters(context.Background()); err == nil {
		t.Fatal("empty list: want an error")
	}
}

func TestFallsBackToNextMaster(t *testing.T) {
	down := serve(t, nil)
	up := serve(t, map[string]string{"/api/v1/masters": mastersJSON})
	if ms, err := client(down, up).ListMasters(context.Background()); err != nil || len(ms) != 2 {
		t.Fatalf("masters=%+v err=%v", ms, err)
	}
	if _, err := client(down).ListMasters(context.Background()); err == nil ||
		!strings.Contains(err.Error(), "404") {
		t.Fatalf("all down: err = %v", err)
	}
}

// A master that never answers costs at most AttemptTimeout before the next one is tried.
func TestHungMasterTimesOut(t *testing.T) {
	release := make(chan struct{})
	hung := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		select {
		case <-release:
		case <-r.Context().Done():
		}
	}))
	t.Cleanup(hung.Close)
	t.Cleanup(func() { close(release) })
	up := serve(t, map[string]string{"/api/v1/masters": mastersJSON})

	c := client(hung, up)
	c.AttemptTimeout = 200 * time.Millisecond
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	start := time.Now()
	ms, err := c.ListMasters(ctx)
	if err != nil || len(ms) != 2 {
		t.Fatalf("masters=%+v err=%v", ms, err)
	}
	if took := time.Since(start); took > 2*time.Second {
		t.Fatalf("took %v, want about the attempt timeout", took)
	}
}

// A redirect to HTTPS is followed, and the self-signed certificate is accepted.
func TestNewMasterAPIRedirectToTLS(t *testing.T) {
	tlsSrv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write([]byte(mastersJSON))
	}))
	defer tlsSrv.Close()
	srv := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		http.Redirect(w, r, tlsSrv.URL+r.URL.Path, http.StatusMovedPermanently)
	}))
	defer srv.Close()
	addr := strings.TrimPrefix(srv.URL, "http://")

	c, err := NewMasterAPI([]string{addr})
	if err != nil || c.BaseURLs[0] != "http://"+addr {
		t.Fatalf("client=%+v err=%v", c, err)
	}
	if _, err := c.ListMasters(context.Background()); err != nil {
		t.Fatalf("redirected to TLS: %v", err)
	}
	if _, err := NewMasterAPI(nil); err == nil {
		t.Fatal("no addresses: want an error")
	}
}

// A TLS master web server without webserver_redirect_http_to_https is reached by giving its
// address as https://host:port.
func TestNewMasterAPIHTTPS(t *testing.T) {
	tlsSrv := httptest.NewTLSServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		_, _ = w.Write([]byte(mastersJSON))
	}))
	defer tlsSrv.Close()

	c, err := NewMasterAPI([]string{tlsSrv.URL + "/", "m1:7000", "HTTP://m2:7000"})
	if err != nil {
		t.Fatal(err)
	}
	want := []string{tlsSrv.URL, "http://m1:7000", "HTTP://m2:7000"}
	if strings.Join(c.BaseURLs, ",") != strings.Join(want, ",") {
		t.Fatalf("BaseURLs = %v, want %v", c.BaseURLs, want)
	}
	if ms, err := c.ListMasters(context.Background()); err != nil || len(ms) != 2 {
		t.Fatalf("masters=%+v err=%v", ms, err)
	}
}
