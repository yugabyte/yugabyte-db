// Copyright (c) YugabyteDB, Inc.

package guard

import (
	"context"
	"fmt"
	"regexp"
	"strings"
	"time"

	corev1 "k8s.io/api/core/v1"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/dbclient"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock"
)

// DBClient lists the universe's servers and runs the database safety check.
type DBClient interface {
	ListTabletServers(ctx context.Context) ([]dbclient.Server, error)
	ListMasters(ctx context.Context) ([]dbclient.Server, error)
	ListUnderReplicatedTablets(ctx context.Context) ([]dbclient.UnderReplicatedTablet, error)
	AreNodesSafeToTakeDown(
		ctx context.Context,
		uuids []string,
		followerLagBound time.Duration,
	) (bool, string, error)
}

// PodLister lists the pods in a namespace.
type PodLister interface {
	ListPods(ctx context.Context, namespace string) ([]corev1.Pod, error)
}

// DBClusterChecker uses DB to check the DB cluster state, and Pods to check the universe's
// other pods.
type DBClusterChecker struct {
	DB               DBClient
	FollowerLagBound time.Duration
	// TServerMinAvailable and MasterMinAvailable are how many other servers of that type
	// must stay ALIVE when one is taken down; 0 skips the check.
	TServerMinAvailable int
	MasterMinAvailable  int
	// HeartbeatTimeout is the oldest a tserver's last heartbeat can be for it to count as
	// available. The master marks a tserver DEAD only after tserver_unresponsive_timeout_ms
	// (60s); this notices one that stopped heartbeating sooner. 0 skips it.
	HeartbeatTimeout time.Duration
	// UptimeReportLag is how much more than its heartbeat age a tserver's reported uptime
	// can be behind the real one: the uptime is sent only with the metrics heartbeat
	// (tserver_heartbeat_metrics_interval_ms, 5s by default) and truncated to whole
	// seconds. It applies only when the listing has no start time (before 2026.2); see
	// Settled.
	UptimeReportLag time.Duration
	// Pods lists the universe's pods. Pods in other Kubernetes clusters are not visible.
	Pods PodLister
	// GuardedPodNameRegex selects the universe's master and tserver pods.
	GuardedPodNameRegex *regexp.Regexp
}

// Check implements Checker and returns success or failure with the message.
func (c *DBClusterChecker) Check(ctx context.Context, t Target) (CheckResult, error) {
	minAvailable := c.TServerMinAvailable
	if t.Type == Master {
		minAvailable = c.MasterMinAvailable
	}
	// First level check to ensure all the other pods are READY in the same namespace.
	// Any terminating pods will be caught or starting pod is caught here.
	reason, err := c.otherPodDisrupted(ctx, t)
	if err != nil {
		return CheckResult{}, err
	}
	if reason != "" {
		return CheckResult{Reason: reason}, nil
	}
	servers, err := c.listServers(ctx, t.Type)
	if err != nil {
		return CheckResult{}, err
	}
	target := findServer(servers, t.Host)
	if target == nil {
		// The pod address template may not match how the universe registers its servers.
		return CheckResult{}, fmt.Errorf(
			"No %s registered with host %s for pod %s",
			t.Type,
			t.Host,
			t.FullName(),
		)
	}
	// are_nodes_safe_to_take_down only looks at tablet replicas, so it misses a server
	// that is down or not yet registered while it hosts no tablets.
	if ok, reason := checkMinAvailable(servers, target.UUID, minAvailable, c.HeartbeatTimeout, t.Type); !ok {
		return CheckResult{Reason: reason}, nil
	}
	// Verified that at least minAvailable servers are running.
	// These ALIVE servers are actually alive, overriding the
	// follower_unavailable_considered_failed_sec for tservers.
	if t.Type == TServer {
		// The under-replicated list below can still hold a restarted tserver's tablet
		// states from before the restart, so it is trusted only once every ALIVE
		// tserver has heartbeated since it started.
		if reason := heartbeatBeforeStart(servers); reason != "" {
			return CheckResult{Reason: reason}, nil
		}
		// An ALIVE tserver can still be bootstrapping.
		// Check for under-replicated tablets.
		tablets, err := c.DB.ListUnderReplicatedTablets(ctx)
		if err != nil {
			return CheckResult{}, err
		}
		if len(tablets) > 0 {
			return CheckResult{
				Reason: fmt.Sprintf("%d tablet(s) under-replicated, e.g. tablet %s of table %s",
					len(tablets), tablets[0].TabletUUID, tablets[0].TableUUID),
			}, nil
		}
	}
	// No under-replicated tablets from the master leader's point of view.
	// Run the real check involving the tservers.
	safe, detail, err := c.DB.AreNodesSafeToTakeDown(ctx, []string{target.UUID}, c.FollowerLagBound)
	if err != nil {
		return CheckResult{}, err
	}
	if !safe {
		return CheckResult{Reason: lastLine(detail)}, nil
	}
	return CheckResult{Safe: true, ServerUUID: target.UUID, ServerSeqno: target.Seqno}, nil
}

// Settled implements Checker. The server is found by its UUID, and is settled once it is
// not ALIVE or restarted after the eviction was allowed. If its UUID is not listed, it is
// settled only when a different ALIVE server is registered at its host, i.e. it was
// replaced. Anything else, such as a recorded host that matches no listed server, keeps
// the row until the settle timeout rather than releasing it early.
func (c *DBClusterChecker) Settled(ctx context.Context, row *lock.Entry) (bool, string, error) {
	if row.ServerUUID == "" {
		return false, "(no server UUID recorded)", nil
	}
	servers, err := c.listServers(ctx, ServerType(row.OwnerType))
	if err != nil {
		return false, "", err
	}
	s := findServerByUUID(servers, row.ServerUUID)
	if s == nil {
		// A missing UUID can still be ALIVE when master-leader failover happens
		// and heartbeat has not yet arrived. Find the host to narrow down.
		if other := findServer(servers, row.ServerHost); other != nil && other.Alive {
			return true, "", nil
		}
		// Cannot be determined at this time.
		return false, fmt.Sprintf("(server %s is not listed)", row.ServerUUID), nil
	}
	switch {
	case !s.Alive:
		return true, "", nil
	case row.ServerSeqno != 0 && s.Seqno != 0:
		// A master's instance sequence number or a tserver's start time changes on every
		// start of the process. When both are known (2026.2+) this alone decides.
		// It is a wall-clock timestamp from the tserver's clock.
		if s.Seqno != row.ServerSeqno {
			return true, "", nil
		}
	case s.Uptime > 0 && s.Uptime+s.HeartbeatAge+c.UptimeReportLag < row.SinceAllowed:
		// Tservers listed with no start time (before 2026.2). The listed uptime comes from
		// the last metrics heartbeat, so it is at most HeartbeatAge+UptimeReportLag behind.
		// Both sides grow at the same rate: a restart faster than that after the allow is
		// never seen here and waits for the settle timeout. Too small an UptimeReportLag
		// could take the old process for a new one. Uptime 0 is not reported yet.
		return true, "", nil
	}
	return false, fmt.Sprintf("(still ALIVE %s after the eviction was allowed)",
		row.SinceAllowed.Round(time.Second)), nil
}

// otherPodDisrupted returns why another guarded pod in t's namespace makes taking t down
// unsafe: it is terminating, or not Ready, such as a replacement still starting. Pods
// deleted directly or restarted by a rolling update never reach the webhook, and the
// database reports their servers healthy until they have shut down. A nil Pods skips it.
func (c *DBClusterChecker) otherPodDisrupted(ctx context.Context, t Target) (string, error) {
	if c.Pods == nil {
		return "", nil
	}
	// New-naming style. It looks only in one namespace.
	pods, err := c.Pods.ListPods(ctx, t.Namespace)
	if err != nil {
		return "", fmt.Errorf("listing pods in %s: %w", t.Namespace, err)
	}
	for i := range pods {
		p := &pods[i]
		if string(p.UID) == t.UID || !c.GuardedPodNameRegex.MatchString(p.Name) {
			continue
		}
		if p.DeletionTimestamp != nil {
			return fmt.Sprintf(
				"%s: pod %s/%s is terminating",
				MsgOtherPodDisrupted,
				p.Namespace,
				p.Name,
			), nil
		}
		if !podReady(p) {
			return fmt.Sprintf(
				"%s: pod %s/%s is not ready",
				MsgOtherPodDisrupted,
				p.Namespace,
				p.Name,
			), nil
		}
	}
	return "", nil
}

func podReady(pod *corev1.Pod) bool {
	for _, c := range pod.Status.Conditions {
		if c.Type == corev1.PodReady {
			return c.Status == corev1.ConditionTrue
		}
	}
	return false
}

func (c *DBClusterChecker) listServers(
	ctx context.Context,
	serverType ServerType,
) ([]dbclient.Server, error) {
	if serverType == Master {
		return c.DB.ListMasters(ctx)
	}
	return c.DB.ListTabletServers(ctx)
}

// findServer returns the server with host among its hosts, or nil. With MCS, Istio or a
// service per pod, the private RPC host is the pod IP and the pod address template's FQDN
// is only the broadcast host, which is the host tservers are listed by.
func findServer(servers []dbclient.Server, host string) *dbclient.Server {
	for i := range servers {
		for _, h := range servers[i].Hosts {
			if strings.EqualFold(h, host) {
				return &servers[i]
			}
		}
	}
	return nil
}

func findServerByUUID(servers []dbclient.Server, uuid string) *dbclient.Server {
	for i := range servers {
		if strings.EqualFold(servers[i].UUID, uuid) {
			return &servers[i]
		}
	}
	return nil
}

// checkMinAvailable returns whether at least minAvailable servers other than the one with
// uuid are available, with the reason when they are not. A server is available when it is
// ALIVE and, with a non-zero heartbeatTimeout, its last heartbeat is no older than that.
func checkMinAvailable(
	servers []dbclient.Server, uuid string, minAvailable int, heartbeatTimeout time.Duration,
	serverType ServerType,
) (bool, string) {
	othersAvailable := 0
	for _, s := range servers {
		if s.UUID == uuid || !s.Alive {
			// Self or DEAD is not counted.
			continue
		}
		// The master reports a server ALIVE until tserver_unresponsive_timeout_ms (60s).
		// Use a custom smaller value to check.
		if heartbeatTimeout > 0 && s.HeartbeatAge > heartbeatTimeout {
			// The actual heartbeat is too old. It is considered DEAD.
			continue
		}
		othersAvailable++
	}
	if othersAvailable < minAvailable {
		return false, fmt.Sprintf("only %d other %s(s) available; at least %d must stay available",
			othersAvailable, serverType, minAvailable)
	}
	return true, ""
}

// heartbeatBeforeStart returns why an ALIVE tserver's last heartbeat can't be shown to be
// after its process started, or "" if every ALIVE tserver has heartbeated since it started.
// The start time is now minus its uptime. The uptime is as of an earlier metrics heartbeat,
// so a heartbeat age below the uptime is enough, though not required, for the heartbeat to
// be after the start. An uptime of 0 is not reported yet, e.g. after a master leader
// change, and refuses.
func heartbeatBeforeStart(servers []dbclient.Server) string {
	for _, s := range servers {
		if !s.Alive {
			continue
		}
		if s.Uptime == 0 {
			return fmt.Sprintf("tserver %s has not reported its uptime yet", s.UUID)
		}
		if s.HeartbeatAge >= s.Uptime {
			return fmt.Sprintf("tserver %s has not heartbeated since it started %s ago",
				s.UUID, s.Uptime.Round(time.Second))
		}
	}
	return ""
}

func lastLine(s string) string {
	s = strings.TrimSpace(s)
	if i := strings.LastIndexByte(s, '\n'); i >= 0 {
		return s[i+1:]
	}
	return s
}
