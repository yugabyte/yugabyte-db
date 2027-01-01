// Copyright (c) YugabyteDB, Inc.

package guard

import (
	"context"
	"errors"
	"regexp"
	"strings"
	"testing"
	"time"

	corev1 "k8s.io/api/core/v1"
	metav1 "k8s.io/apimachinery/pkg/apis/meta/v1"
	"k8s.io/apimachinery/pkg/types"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/dbclient"
	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock"
)

type fakeDB struct {
	tservers []dbclient.Server
	masters  []dbclient.Server
	safe     bool
	detail   string
	err      error
	asked    []string
	// underReplicated and underReplicatedErr answer ListUnderReplicatedTablets.
	underReplicated    []dbclient.UnderReplicatedTablet
	underReplicatedErr error
}

func (f *fakeDB) ListTabletServers(context.Context) ([]dbclient.Server, error) {
	return f.tservers, nil
}

func (f *fakeDB) ListMasters(context.Context) ([]dbclient.Server, error) {
	return f.masters, nil
}

func (f *fakeDB) ListUnderReplicatedTablets(
	context.Context,
) ([]dbclient.UnderReplicatedTablet, error) {
	return f.underReplicated, f.underReplicatedErr
}

func (f *fakeDB) AreNodesSafeToTakeDown(
	_ context.Context,
	uuids []string,
	_ time.Duration,
) (bool, string, error) {
	f.asked = uuids
	return f.safe, f.detail, f.err
}

func TestCheckerUsesServerUUIDForPodHost(t *testing.T) {
	db := &fakeDB{
		tservers: []dbclient.Server{
			{
				UUID:   "aaaa",
				Hosts:  []string{"yb-tserver-0.yb-tservers.yb.svc.cluster.local"},
				Alive:  true,
				Uptime: time.Hour,
			},
			{
				UUID:   "bbbb",
				Hosts:  []string{"YB-TSERVER-1.yb-tservers.yb.svc.cluster.local"},
				Alive:  true,
				Seqno:  7,
				Uptime: time.Hour,
			},
		},
		masters: []dbclient.Server{
			{
				UUID:  "mmmm",
				Hosts: []string{"yb-master-1.yb-masters.yb.svc.cluster.local"},
				Alive: true,
			},
		},
		safe: true,
	}
	c := &DBClusterChecker{
		DB:                  db,
		FollowerLagBound:    1000 * time.Millisecond,
		TServerMinAvailable: 1,
	}

	res, err := c.Check(context.Background(), Target{
		Namespace: "yb", Name: "yb-tserver-1", Type: TServer,
		Host: "yb-tserver-1.yb-tservers.yb.svc.cluster.local",
	})
	if err != nil || !res.Safe || res.ServerUUID != "bbbb" || res.ServerSeqno != 7 ||
		len(db.asked) != 1 || db.asked[0] != "bbbb" {
		t.Fatalf("tserver: res=%+v err=%v asked=%v", res, err, db.asked)
	}

	_, err = c.Check(context.Background(), Target{
		Namespace: "yb", Name: "yb-master-1", Type: Master,
		Host: "yb-master-1.yb-masters.yb.svc.cluster.local",
	})
	if err != nil || db.asked[0] != "mmmm" {
		t.Fatalf("master: err=%v asked=%v", err, db.asked)
	}
}

func TestCheckerUnknownHostIsAnError(t *testing.T) {
	db := &fakeDB{safe: true}
	c := &DBClusterChecker{DB: db}
	_, err := c.Check(context.Background(), Target{
		Namespace: "yb", Name: "yb-tserver-9", Type: TServer, Host: "nowhere",
	})
	if err == nil || !strings.Contains(err.Error(), "No tserver registered with host nowhere") {
		t.Fatalf("err = %v", err)
	}
}

func TestCheckerUnsafeReportsLastLine(t *testing.T) {
	db := &fakeDB{
		tservers: []dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}}},
		detail:   "I1021 some log line\nUnable to check if nodes are safe to take down: Illegal state: 2 tablets would be under-replicated",
	}
	c := &DBClusterChecker{DB: db}
	res, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"})
	if err != nil || res.Safe || !strings.HasPrefix(res.Reason, "Unable to check") {
		t.Fatalf("res=%+v err=%v", res, err)
	}

	db.err = errors.New("timed out")
	if _, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"}); err == nil {
		t.Fatal("expected error")
	}
}

func TestCheckerMinAvailable(t *testing.T) {
	db := &fakeDB{
		tservers: []dbclient.Server{
			{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour},
			{UUID: "bbbb", Hosts: []string{"h2"}},
			{UUID: "cccc", Hosts: []string{"h3"}, Alive: true, Uptime: time.Hour},
		},
		masters: []dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true}},
		safe:    true,
	}
	check := func(c *DBClusterChecker, tg Target) (bool, string) {
		t.Helper()
		db.asked = nil
		res, err := c.Check(context.Background(), tg)
		if err != nil {
			t.Fatal(err)
		}
		return res.Safe, res.Reason
	}
	tserver, master := Target{Type: TServer, Host: "h"}, Target{Type: Master, Host: "m"}

	// 0 skips the check.
	c := &DBClusterChecker{DB: db}
	if safe, _ := check(c, tserver); !safe {
		t.Fatal("tserver refused with min available 0")
	}

	// Only ALIVE servers other than the target count; the DEAD tserver bbbb does not.
	c = &DBClusterChecker{DB: db, TServerMinAvailable: 1, MasterMinAvailable: 2}
	if safe, reason := check(c, tserver); !safe {
		t.Fatalf("tserver refused with cccc ALIVE: %s", reason)
	}
	if safe, reason := check(c, master); safe ||
		reason != "only 0 other master(s) available; at least 2 must stay available" ||
		db.asked != nil {
		t.Fatalf("master: safe=%v reason=%q asked=%v", safe, reason, db.asked)
	}
	c.TServerMinAvailable = 2
	if safe, reason := check(c, tserver); safe ||
		reason != "only 1 other tserver(s) available; at least 2 must stay available" {
		t.Fatalf("tserver: safe=%v reason=%q", safe, reason)
	}
	// Taking down the DEAD tserver leaves both ALIVE ones up.
	if safe, reason := check(c, Target{Type: TServer, Host: "h2"}); !safe {
		t.Fatalf("dead target refused: %s", reason)
	}
}

// An ALIVE tserver whose last heartbeat is older than HeartbeatTimeout is not available.
func TestCheckerMinAvailableHeartbeatAge(t *testing.T) {
	db := &fakeDB{
		tservers: []dbclient.Server{
			{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour},
			{
				UUID: "bbbb", Hosts: []string{"h2"}, Alive: true, Uptime: time.Hour,
				HeartbeatAge: 20 * time.Second,
			},
			{
				UUID: "cccc", Hosts: []string{"h3"}, Alive: true, Uptime: time.Hour,
				HeartbeatAge: time.Second,
			},
		},
		safe: true,
	}
	c := &DBClusterChecker{DB: db, TServerMinAvailable: 2, HeartbeatTimeout: 15 * time.Second}
	res, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"})
	if err != nil || res.Safe ||
		res.Reason != "only 1 other tserver(s) available; at least 2 must stay available" {
		t.Fatalf("aged heartbeat: res=%+v err=%v", res, err)
	}
	// 0 counts every ALIVE tserver.
	c.HeartbeatTimeout = 0
	if res, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"}); err != nil ||
		!res.Safe {
		t.Fatalf("no timeout: res=%+v err=%v", res, err)
	}
}

// Any under-replicated tablet refuses a tserver eviction, whatever the minimum, before
// are_nodes_safe_to_take_down is asked. Master evictions do not look at it.
func TestCheckerRefusesWhileUnderReplicated(t *testing.T) {
	db := &fakeDB{
		tservers: []dbclient.Server{
			{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour},
		},
		masters: []dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true}},
		underReplicated: []dbclient.UnderReplicatedTablet{
			{TableUUID: "t1", TabletUUID: "tab1"}, {TableUUID: "t1", TabletUUID: "tab2"},
		},
		safe: true,
	}
	c := &DBClusterChecker{DB: db}
	res, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"})
	if err != nil || res.Safe ||
		res.Reason != "2 tablet(s) under-replicated, e.g. tablet tab1 of table t1" ||
		db.asked != nil {
		t.Fatalf("tserver: res=%+v err=%v asked=%v", res, err, db.asked)
	}
	if res, err := c.Check(context.Background(), Target{Type: Master, Host: "m"}); err != nil ||
		!res.Safe {
		t.Fatalf("master: res=%+v err=%v", res, err)
	}

	db.underReplicated, db.underReplicatedErr = nil, errors.New("404 Not Found")
	if _, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"}); err == nil {
		t.Fatal("listing error: want an error")
	}
}

// A tserver eviction is refused, before the under-replicated list is read, while an ALIVE
// tserver has not reported its uptime or has not heartbeated since it started, since the
// master may still hold its tablet states from before a restart. DEAD tservers and master
// evictions are not affected.
func TestCheckerRefusesUntilHeartbeatAfterStart(t *testing.T) {
	db := &fakeDB{
		tservers: []dbclient.Server{
			{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour},
			{UUID: "bbbb", Hosts: []string{"h2"}, Alive: true},
			{UUID: "dddd", Hosts: []string{"h4"}},
		},
		masters:            []dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true}},
		underReplicatedErr: errors.New("must not be read"),
		safe:               true,
	}
	c := &DBClusterChecker{DB: db}
	tserver := Target{Type: TServer, Host: "h"}

	res, err := c.Check(context.Background(), tserver)
	if err != nil || res.Safe || res.Reason != "tserver bbbb has not reported its uptime yet" {
		t.Fatalf("uptime 0: res=%+v err=%v", res, err)
	}
	if res, err := c.Check(context.Background(), Target{Type: Master, Host: "m"}); err != nil ||
		!res.Safe {
		t.Fatalf("master: res=%+v err=%v", res, err)
	}

	// Started 10s ago, last heartbeat 12s ago: the heartbeat may be from the old process.
	db.tservers[1].Uptime, db.tservers[1].HeartbeatAge = 10*time.Second, 12*time.Second
	res, err = c.Check(context.Background(), tserver)
	if err != nil || res.Safe ||
		res.Reason != "tserver bbbb has not heartbeated since it started 10s ago" {
		t.Fatalf("old heartbeat: res=%+v err=%v", res, err)
	}

	// Heartbeated since it started; the DEAD tserver dddd is skipped.
	db.tservers[1].HeartbeatAge = time.Second
	db.underReplicatedErr = nil
	if res, err := c.Check(context.Background(), tserver); err != nil || !res.Safe {
		t.Fatalf("heartbeat after start: res=%+v err=%v", res, err)
	}
}

// Regression: with a PodDisruptionBudget's maxUnavailable, a pod being recreated hides its
// StatefulSet and lowers the expected count, so the last pod was allowed down too. A fixed
// minimum does not depend on which servers are registered.
func TestCheckerMinAvailableIgnoresMissingServer(t *testing.T) {
	db := &fakeDB{
		// tserver-1 is being recreated and not registered; only tserver-0 is listed.
		tservers: []dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true}},
		safe:     true,
	}
	c := &DBClusterChecker{DB: db, TServerMinAvailable: 1}
	res, err := c.Check(context.Background(), Target{Type: TServer, Host: "h"})
	if err != nil || res.Safe ||
		res.Reason != "only 0 other tserver(s) available; at least 1 must stay available" {
		t.Fatalf("res=%+v err=%v", res, err)
	}
}

func TestCheckerSettled(t *testing.T) {
	passed := func(serverType ServerType, uuid, host string, since time.Duration) *lock.Entry {
		return &lock.Entry{
			OwnerType: string(serverType), ServerUUID: uuid, ServerHost: host, SinceAllowed: since,
			Phase: lock.PhaseValidationPassed,
		}
	}
	passedSeqno := func(serverType ServerType, uuid, host string, seqno int64) *lock.Entry {
		row := passed(serverType, uuid, host, 2*time.Minute)
		row.ServerSeqno = seqno
		return row
	}
	cases := map[string]struct {
		servers []dbclient.Server
		row     *lock.Entry
		want    bool
	}{
		"tserver still up": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour}},
			passed(TServer, "aaaa", "h", time.Minute), false,
		},
		"tserver dead": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Uptime: time.Hour}},
			passed(TServer, "aaaa", "h", time.Minute), true,
		},
		// Not listed and nothing else at its host: wait for the settle timeout.
		"tserver not listed": {
			nil, passed(TServer, "aaaa", "h", time.Minute), false,
		},
		"tserver replaced": {
			[]dbclient.Server{{UUID: "bbbb", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour}},
			passed(TServer, "aaaa", "h", time.Minute), true,
		},
		"tserver replaced by a dead registration": {
			[]dbclient.Server{{UUID: "bbbb", Hosts: []string{"h"}}},
			passed(TServer, "aaaa", "h", time.Minute), false,
		},
		// The recorded host matches no listed server, e.g. a naming mismatch; the UUID
		// still finds the server, which is up.
		"tserver host mismatch, still up": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour}},
			passed(TServer, "aaaa", "other-name", time.Minute), false,
		},
		"tserver host mismatch, dead": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Uptime: time.Hour}},
			passed(TServer, "aaaa", "other-name", time.Minute), true,
		},
		"no server UUID recorded": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour}},
			passed(TServer, "", "h", time.Minute), false,
		},
		// Before 2026.2 (no start time): 20s + 1s heartbeat age + 6s < 2m.
		"tserver restarted": {
			[]dbclient.Server{{
				UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: 20 * time.Second,
				HeartbeatAge: time.Second,
			}},
			passed(TServer, "aaaa", "h", 2*time.Minute), true,
		},
		// Restarted soon after the eviction was allowed: 10s + 1s + 6s = 17s < 30s. With a
		// fixed worst-case lag (70s) this was never taken as a restart.
		"tserver fast restart": {
			[]dbclient.Server{{
				UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: 10 * time.Second,
				HeartbeatAge: time.Second,
			}},
			passed(TServer, "aaaa", "h", 30*time.Second), true,
		},
		// Started 3s before the eviction was allowed; 30s later its last reported uptime
		// (28s) is below SinceAllowed only because the report is behind: 28 + 1 + 6 >= 30.
		"tserver uptime lagging": {
			[]dbclient.Server{{
				UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: 28 * time.Second,
				HeartbeatAge: time.Second,
			}},
			passed(TServer, "aaaa", "h", 30*time.Second), false,
		},
		// Started 3s before the eviction was allowed and exited 10s after it; still listed
		// ALIVE with its last uptime (13s) frozen while its heartbeat age grows:
		// 13 + 47 + 6 >= 60.
		"tserver exited, uptime frozen": {
			[]dbclient.Server{{
				UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: 13 * time.Second,
				HeartbeatAge: 47 * time.Second,
			}},
			passed(TServer, "aaaa", "h", time.Minute), false,
		},
		// From 2026.2 a tserver's start time is its Seqno, which alone decides.
		"tserver restarted by start time": {
			[]dbclient.Server{{
				UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Hour, Seqno: 2000,
			}},
			passedSeqno(TServer, "aaaa", "h", 1000), true,
		},
		// Same start time: not restarted, even though uptime alone would say so.
		"tserver same start time": {
			[]dbclient.Server{{
				UUID: "aaaa", Hosts: []string{"h"}, Alive: true, Uptime: time.Second, Seqno: 1000,
			}},
			passedSeqno(TServer, "aaaa", "h", 1000), false,
		},
		"tserver uptime unknown": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true}},
			passed(TServer, "aaaa", "h", time.Minute), false,
		},
		// Uptime 0 is not reported yet, e.g. after a master leader change; it must not be
		// taken as a restart even though 0 + 6s is below 2m.
		"tserver uptime not reported yet": {
			[]dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true}},
			passed(TServer, "aaaa", "h", 2*time.Minute), false,
		},
		"master restarted by seqno": {
			[]dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true, Seqno: 2}},
			passedSeqno(Master, "mmmm", "m", 1), true,
		},
		"master same seqno": {
			[]dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true, Seqno: 1}},
			passedSeqno(Master, "mmmm", "m", 1), false,
		},
		// No seqno was recorded, e.g. the leader could not reach the master then.
		"master seqno unknown": {
			[]dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true, Seqno: 2}},
			passed(Master, "mmmm", "m", time.Minute), false,
		},
		"master still up": {
			[]dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}, Alive: true}},
			passed(Master, "mmmm", "m", time.Minute), false,
		},
		"master dead": {
			[]dbclient.Server{{UUID: "mmmm", Hosts: []string{"m"}}},
			passed(Master, "mmmm", "m", time.Minute), true,
		},
	}
	for name, tc := range cases {
		t.Run(name, func(t *testing.T) {
			db := &fakeDB{tservers: tc.servers, masters: tc.servers}
			c := &DBClusterChecker{DB: db, UptimeReportLag: 6 * time.Second}
			got, reason, err := c.Settled(context.Background(), tc.row)
			if err != nil || got != tc.want {
				t.Fatalf("settled=%v reason=%q err=%v, want %v", got, reason, err, tc.want)
			}
		})
	}
}

// With MCS the pod address template gives the FQDN, which yb-admin reports only as the
// broadcast host; the private RPC host is the pod IP.
func TestCheckerMatchesBroadcastHost(t *testing.T) {
	const fqdn = "yb-tserver-0.yb-asia-south1.yb-tservers.yb.svc.clusterset.local"
	db := &fakeDB{
		tservers: []dbclient.Server{
			{UUID: "aaaa", Hosts: []string{"10.8.0.12", fqdn}, Alive: true, Uptime: time.Hour},
			{UUID: "bbbb", Hosts: []string{"10.8.0.13", "other"}, Alive: true, Uptime: time.Hour},
		},
		safe: true,
	}
	c := &DBClusterChecker{DB: db}
	res, err := c.Check(context.Background(), Target{Type: TServer, Host: fqdn})
	if err != nil || !res.Safe || res.ServerUUID != "aaaa" {
		t.Fatalf("res=%+v err=%v", res, err)
	}

	// The settle wait must find the same server, not treat it as gone.
	row := &lock.Entry{
		OwnerType: string(TServer), ServerUUID: "aaaa", ServerHost: fqdn,
		SinceAllowed: time.Minute, Phase: lock.PhaseValidationPassed,
	}
	if settled, _, err := c.Settled(context.Background(), row); err != nil || settled {
		t.Fatalf("settled=%v err=%v, want still waiting", settled, err)
	}
}

type fakePodLister []corev1.Pod

func (f fakePodLister) ListPods(_ context.Context, namespace string) ([]corev1.Pod, error) {
	var pods []corev1.Pod
	for _, p := range f {
		if p.Namespace == namespace {
			pods = append(pods, p)
		}
	}
	return pods, nil
}

func readyPod(name string) corev1.Pod {
	return corev1.Pod{
		ObjectMeta: metav1.ObjectMeta{Name: name, Namespace: "yb", UID: types.UID("uid-" + name)},
		Status: corev1.PodStatus{Conditions: []corev1.PodCondition{
			{Type: corev1.PodReady, Status: corev1.ConditionTrue},
		}},
	}
}

func TestCheckerOtherPodDisrupted(t *testing.T) {
	terminating := readyPod("yb-tserver-1")
	terminating.DeletionTimestamp = &metav1.Time{Time: time.Now()}
	starting := readyPod("yb-master-0")
	starting.Status.Conditions = nil
	otherApp := readyPod("web-0")
	otherApp.Status.Conditions = nil
	self := readyPod("yb-tserver-0")
	self.Status.Conditions = nil
	target := Target{Namespace: "yb", Name: "yb-tserver-0", UID: "uid-yb-tserver-0", Type: TServer}

	cases := map[string]struct {
		other corev1.Pod
		want  string
	}{
		"terminating": {terminating, MsgOtherPodDisrupted + ": pod yb/yb-tserver-1 is terminating"},
		"not ready":   {starting, MsgOtherPodDisrupted + ": pod yb/yb-master-0 is not ready"},
		// Pods that are not guarded do not count, nor does the evicted pod itself.
		"unguarded": {otherApp, ""},
	}
	for name, tc := range cases {
		t.Run(name, func(t *testing.T) {
			c := &DBClusterChecker{
				Pods:                fakePodLister{self, tc.other},
				GuardedPodNameRegex: regexp.MustCompile(`^yb-(master|tserver)(-[0-9]+)?-[0-9]+$`),
			}
			got, err := c.otherPodDisrupted(context.Background(), target)
			if err != nil || got != tc.want {
				t.Fatalf("got %q err=%v, want %q", got, err, tc.want)
			}
		})
	}
}

// Another pod that is terminating or not Ready makes Check unsafe before the database is
// asked; an error listing pods fails the check.
func TestCheckerRefusesWhenOtherPodDisrupted(t *testing.T) {
	terminating := readyPod("yb-tserver-1")
	terminating.DeletionTimestamp = &metav1.Time{Time: time.Now()}
	db := &fakeDB{
		tservers: []dbclient.Server{{UUID: "aaaa", Hosts: []string{"h"}, Alive: true}},
		safe:     true,
	}
	c := &DBClusterChecker{
		DB:                  db,
		Pods:                fakePodLister{readyPod("yb-tserver-0"), terminating},
		GuardedPodNameRegex: regexp.MustCompile(`^yb-(master|tserver)(-[0-9]+)?-[0-9]+$`),
	}
	tg := Target{
		Namespace: "yb",
		Name:      "yb-tserver-0",
		UID:       "uid-yb-tserver-0",
		Type:      TServer,
		Host:      "h",
	}
	res, err := c.Check(context.Background(), tg)
	if err != nil || res.Safe ||
		res.Reason != MsgOtherPodDisrupted+": pod yb/yb-tserver-1 is terminating" ||
		db.asked != nil {
		t.Fatalf("res=%+v err=%v asked=%v", res, err, db.asked)
	}

	c.Pods = failingPodLister{}
	if _, err := c.Check(context.Background(), tg); err == nil ||
		!strings.Contains(err.Error(), "forbidden") {
		t.Fatalf("err = %v", err)
	}
}

type failingPodLister struct{}

func (failingPodLister) ListPods(context.Context, string) ([]corev1.Pod, error) {
	return nil, errors.New("forbidden")
}
