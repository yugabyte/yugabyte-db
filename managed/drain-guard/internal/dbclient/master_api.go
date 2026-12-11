// Copyright (c) YugabyteDB, Inc.

package dbclient

import (
	"context"
	"crypto/tls"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"strings"
	"time"
)

// maxResponseBytes bounds a response body; a large universe's tserver list is well below it.
const maxResponseBytes = 16 << 20

// DefaultAttemptTimeout bounds the request to one master, so a master on a node that is down
// or partitioned, or a follower stuck forwarding to the leader, leaves time for the others.
const DefaultAttemptTimeout = 5 * time.Second

// Server is one tserver or master as listed by YB-Master.
type Server struct {
	UUID string
	// Hosts are the server's hosts, without ports, that a pod's address is matched against.
	// For a tserver it is the one host /api/v1/tablet-servers keys it by: its broadcast host
	// if it has one, else its HTTP host. For a master it is every private RPC, broadcast and
	// HTTP host it registered.
	Hosts []string
	// Alive is whether YB-Master reports the server ALIVE. A master is alive unless the
	// master that answered /api/v1/masters could not reach it. That endpoint is not
	// redirected to the leader, so this is the view of the first master in BaseURLs that
	// answers, which need not be the leader.
	Alive bool
	// Seqno changes on every start of the process; 0 when unknown. For a master it is the
	// instance sequence number. For a tserver it is the process start time in microseconds
	// (start_time_us), which /api/v1/tablet-servers reports from 2026.2.
	Seqno int64
	// Uptime is the tserver's process uptime as of its last metrics heartbeat, the fallback
	// when Seqno is 0. It is 0 when not reported: for masters, for DEAD tservers, and until
	// the master leader has had a metrics heartbeat from the tserver, e.g. after a leader
	// change.
	Uptime time.Duration
	// HeartbeatAge is the time since the tserver's last heartbeat to the master leader. It
	// is 0 for masters.
	HeartbeatAge time.Duration
}

// UnderReplicatedTablet is a tablet with fewer RUNNING or UNKNOWN replicas than one of its
// placements, live or read replica, requires. The master counts UNKNOWN as running, since a
// config change puts a replica in UNKNOWN until it heartbeats.
type UnderReplicatedTablet struct {
	TableUUID  string
	TabletUUID string
}

// MasterAPI lists the universe's tservers and masters from YB-Master's JSON web endpoints,
// /api/v1/tablet-servers and /api/v1/masters.
type MasterAPI struct {
	// BaseURLs are the masters' web server URLs, e.g. https://yb-master-0.yb-masters:7000.
	// They are tried in order until one answers. /api/v1/tablet-servers is served by the
	// leader; a follower forwards the request to it.
	BaseURLs []string
	HTTP     *http.Client
	// AttemptTimeout bounds the request to each master; 0 leaves only the caller's deadline.
	AttemptTimeout time.Duration
}

// NewMasterAPI returns a MasterAPI for the masters' web servers at addresses. An address is
// host:port, used over HTTP, or a URL starting with http:// or https://. A master web server
// with TLS answers plain HTTP with a redirect to HTTPS only when
// webserver_redirect_http_to_https is set, which is off by default; otherwise its address
// must be given as https://host:port.
func NewMasterAPI(addresses []string) (*MasterAPI, error) {
	transport := http.DefaultTransport.(*http.Transport).Clone()
	// The master's certificate is not verified, so anything able to intercept these
	// connections could change what the safety checks see: ALIVE servers, under-replicated
	// tablets and the restarts Settled releases a passed row on. The node-to-node root CA
	// in --yb-admin-certs-dir could verify it; until then this is a known limitation.
	transport.TLSClientConfig = &tls.Config{MinVersion: tls.VersionTLS12, InsecureSkipVerify: true}
	c := &MasterAPI{HTTP: &http.Client{Transport: transport}, AttemptTimeout: DefaultAttemptTimeout}
	for _, a := range addresses {
		lower := strings.ToLower(a)
		if !strings.HasPrefix(lower, "http://") && !strings.HasPrefix(lower, "https://") {
			a = "http://" + a
		}
		c.BaseURLs = append(c.BaseURLs, strings.TrimSuffix(a, "/"))
	}
	if len(c.BaseURLs) == 0 {
		return nil, errors.New("no master web addresses")
	}
	return c, nil
}

// tserverEntry is one tserver in /api/v1/tablet-servers. Newer fields are pointers so a
// missing one is told apart from zero.
type tserverEntry struct {
	PermanentUUID string  `json:"permanent_uuid"`
	Status        string  `json:"status"`
	UptimeSeconds *uint64 `json:"uptime_seconds"`
	// TimeSinceHBSec is reported by every supported DB version.
	TimeSinceHBSec float64 `json:"time_since_hb_sec"`
	// StartTimeUs is the process start time, which the master replaces when a restarted
	// tserver registers again. Reported from 2026.2.
	StartTimeUs *uint64 `json:"start_time_us"`
}

// ListTabletServers reads /api/v1/tablet-servers: an object keyed by placement UUID, each
// an object keyed by the tserver's public HTTP host:port.
func (c *MasterAPI) ListTabletServers(ctx context.Context) ([]Server, error) {
	var resp map[string]json.RawMessage
	if err := c.get(ctx, "/api/v1/tablet-servers", &resp); err != nil {
		return nil, err
	}
	if raw, ok := resp["error"]; ok {
		return nil, fmt.Errorf("/api/v1/tablet-servers: %s", strings.Trim(string(raw), `"`))
	}
	var servers []Server
	for placement, raw := range resp {
		var entries map[string]tserverEntry
		if err := json.Unmarshal(raw, &entries); err != nil {
			return nil, fmt.Errorf("/api/v1/tablet-servers: placement %s: %w", placement, err)
		}
		for hostPort, e := range entries {
			if e.PermanentUUID == "" {
				return nil, fmt.Errorf(
					"/api/v1/tablet-servers: tserver %s has no permanent_uuid",
					hostPort,
				)
			}
			alive := e.Status == "ALIVE"
			s := Server{
				UUID:         strings.ToLower(e.PermanentUUID),
				Hosts:        hosts(hostPort),
				Alive:        alive,
				HeartbeatAge: time.Duration(e.TimeSinceHBSec * float64(time.Second)),
			}
			// A DEAD tserver is listed with uptime 0.
			if alive && e.UptimeSeconds != nil {
				s.Uptime = time.Duration(*e.UptimeSeconds) * time.Second
			}
			if e.StartTimeUs != nil {
				s.Seqno = int64(*e.StartTimeUs)
			}
			servers = append(servers, s)
		}
	}
	return servers, nil
}

type hostPortPB struct {
	Host string `json:"host"`
}

// masterEntry is one ServerEntryPB in /api/v1/masters.
type masterEntry struct {
	InstanceID *struct {
		PermanentUUID string `json:"permanent_uuid"`
		InstanceSeqno int64  `json:"instance_seqno"`
	} `json:"instance_id"`
	Registration *struct {
		PrivateRPCAddresses []hostPortPB `json:"private_rpc_addresses"`
		BroadcastAddresses  []hostPortPB `json:"broadcast_addresses"`
		HTTPAddresses       []hostPortPB `json:"http_addresses"`
	} `json:"registration"`
	// Error is set when the master that answered could not reach this one.
	Error json.RawMessage `json:"error"`
}

// ListMasters reads /api/v1/masters, as answered by the first master in BaseURLs that
// replies (the endpoint is not redirected to the leader). That master lists every peer in
// its Raft config; one it could not reach is listed with the UUID from the config, an
// error and seqno 0, and so comes back with Alive false. An entry without a UUID is
// skipped. An empty list is an error: the endpoint returns an empty object when the master
// could not list them.
func (c *MasterAPI) ListMasters(ctx context.Context) ([]Server, error) {
	var resp struct {
		Masters []masterEntry `json:"masters"`
	}
	if err := c.get(ctx, "/api/v1/masters", &resp); err != nil {
		return nil, err
	}
	var servers []Server
	for _, m := range resp.Masters {
		if m.InstanceID == nil || m.InstanceID.PermanentUUID == "" {
			continue
		}
		// A master the answering master could not reach is listed with seqno 0.
		s := Server{UUID: strings.ToLower(m.InstanceID.PermanentUUID), Alive: len(m.Error) == 0,
			Seqno: m.InstanceID.InstanceSeqno}
		if r := m.Registration; r != nil {
			for _, list := range [][]hostPortPB{r.PrivateRPCAddresses, r.BroadcastAddresses, r.HTTPAddresses} {
				for _, hp := range list {
					if hp.Host != "" {
						s.Hosts = append(s.Hosts, hp.Host)
					}
				}
			}
		}
		servers = append(servers, s)
	}
	if len(servers) == 0 {
		return nil, errors.New("/api/v1/masters listed no masters")
	}
	return servers, nil
}

// underReplicatedEntry is one tablet in /api/v1/tablet-under-replication. Only the fields
// every supported DB version reports are read: which placement misses a replica is
// reported as missing_replicas[].is_live only from 2026.2.
type underReplicatedEntry struct {
	TableUUID  string `json:"table_uuid"`
	TabletUUID string `json:"tablet_uuid"`
}

// ListUnderReplicatedTablets reads /api/v1/tablet-under-replication and returns every
// tablet it lists: one missing a running replica in any placement, read replicas
// included. The master counts RUNNING and UNKNOWN replicas as running, so a replica a
// restarted tserver reports as bootstrapping makes its tablet under-replicated, but only
// once that tserver's tablet report has reached the master; until then the master still
// holds the states from before the restart. Tablets of system tables are not listed.
func (c *MasterAPI) ListUnderReplicatedTablets(
	ctx context.Context,
) ([]UnderReplicatedTablet, error) {
	var resp struct {
		Error   *string                `json:"error"`
		Tablets []underReplicatedEntry `json:"underreplicated_tablets"`
	}
	if err := c.get(ctx, "/api/v1/tablet-under-replication", &resp); err != nil {
		return nil, err
	}
	if resp.Error != nil {
		return nil, fmt.Errorf("/api/v1/tablet-under-replication: %s", *resp.Error)
	}
	tablets := make([]UnderReplicatedTablet, 0, len(resp.Tablets))
	for _, e := range resp.Tablets {
		tablets = append(
			tablets,
			UnderReplicatedTablet{TableUUID: e.TableUUID, TabletUUID: e.TabletUUID},
		)
	}
	return tablets, nil
}

// get decodes the JSON at path from the first master that answers it.
func (c *MasterAPI) get(ctx context.Context, path string, out any) error {
	var errs []error
	for _, base := range c.BaseURLs {
		err := c.getFromWithTimeout(ctx, base+path, out)
		if err == nil {
			return nil
		}
		errs = append(errs, err)
		if ctx.Err() != nil {
			break
		}
	}
	return errors.Join(errs...)
}

// getFromWithTimeout is getFrom bounded by AttemptTimeout.
func (c *MasterAPI) getFromWithTimeout(ctx context.Context, url string, out any) error {
	if c.AttemptTimeout <= 0 {
		return c.getFrom(ctx, url, out)
	}
	attemptCtx, cancel := context.WithTimeout(ctx, c.AttemptTimeout)
	defer cancel()
	return c.getFrom(attemptCtx, url, out)
}

func (c *MasterAPI) getFrom(ctx context.Context, url string, out any) error {
	req, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return err
	}
	resp, err := c.HTTP.Do(req)
	if err != nil {
		return fmt.Errorf("GET %s: %w", url, err)
	}
	defer resp.Body.Close()
	body, err := io.ReadAll(io.LimitReader(resp.Body, maxResponseBytes))
	if err != nil {
		return fmt.Errorf("GET %s: reading the response: %w", url, err)
	}
	if resp.StatusCode != http.StatusOK {
		return fmt.Errorf("GET %s: %s", url, resp.Status)
	}
	if err := json.Unmarshal(body, out); err != nil {
		return fmt.Errorf("GET %s: %w", url, err)
	}
	return nil
}

// hosts returns the host of hostPort as a one-element list, or nil when it is empty.
func hosts(hostPort string) []string {
	h := hostPort
	if host, _, err := net.SplitHostPort(hostPort); err == nil {
		h = host
	}
	if h == "" {
		return nil
	}
	return []string{h}
}
