// Copyright (c) YugabyteDB, Inc.

package guard

import (
	"context"
	"errors"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock"
)

// fakeStore is an in-memory drain_lock with a controllable clock.
type fakeStore struct {
	mu        sync.Mutex
	ttl       time.Duration
	settleTTL time.Duration
	offset    time.Duration
	row       *lock.Entry
	allowedAt time.Time
	tryErr    error
	updateErr error
	locks     int
	results   []lock.Phase
	released  int
}

func (s *fakeStore) now() time.Time { return time.Now().Add(s.offset) }

func (s *fakeStore) advance(d time.Duration) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.offset += d
}

func (s *fakeStore) TryLock(_ context.Context, req lock.Request) (lock.Token, bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.tryErr != nil {
		return lock.Token{}, false, s.tryErr
	}
	now := s.now()
	stalePass := s.row != nil && s.row.OwnerUID == req.PodUID &&
		s.row.Phase == lock.PhaseValidationPassed && now.Sub(s.allowedAt) >= s.ttl
	if s.row != nil && s.row.ExpiresAt.After(now) && !stalePass {
		return lock.Token{}, false, nil
	}
	s.locks++
	s.row = &lock.Entry{
		Cluster: req.Cluster, Pod: req.Pod, OwnerUID: req.PodUID, OwnerType: req.OwnerType,
		Phase: lock.PhaseValidating, CreatedAt: now, ExpiresAt: now.Add(s.ttl),
	}
	return lock.Token{UniverseID: req.UniverseID, OwnerUID: req.PodUID, CreatedAt: now}, true, nil
}

func (s *fakeStore) Get(context.Context, string) (*lock.Entry, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if s.row == nil {
		return nil, nil
	}
	r := *s.row
	r.Live = r.ExpiresAt.After(s.now())
	if r.Phase == lock.PhaseValidationPassed {
		r.SinceAllowed = s.now().Sub(s.allowedAt)
	}
	return &r, nil
}

func (s *fakeStore) Update(_ context.Context, tok lock.Token, res lock.Result) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.results = append(s.results, res.Phase)
	if s.updateErr != nil {
		return false, s.updateErr
	}
	if !s.holds(tok) || s.row.Phase != lock.PhaseValidating {
		return false, nil
	}
	s.row.Phase, s.row.Reason = res.Phase, res.Reason
	s.row.ServerUUID, s.row.ServerHost = res.ServerUUID, res.ServerHost
	if res.Phase == lock.PhaseValidationPassed {
		s.allowedAt = s.now()
		s.row.ExpiresAt = s.allowedAt.Add(s.settleTTL)
	}
	return true, nil
}

func (s *fakeStore) Release(_ context.Context, tok lock.Token) (bool, error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	if !s.holds(tok) {
		return false, nil
	}
	s.released++
	s.row.ExpiresAt = s.now()
	return true, nil
}

func (s *fakeStore) holds(tok lock.Token) bool {
	return s.row != nil && s.row.OwnerUID == tok.OwnerUID && s.row.CreatedAt.Equal(tok.CreatedAt)
}

func (s *fakeStore) current() lock.Entry {
	s.mu.Lock()
	defer s.mu.Unlock()
	return *s.row
}

// fakeChecker returns a fixed result, optionally after release is closed. settled is the
// answer for whether the previously allowed server has gone down.
type fakeChecker struct {
	mu      sync.Mutex
	safe    bool
	reason  string
	err     error
	release chan struct{}
	checked []string
	settled bool
	asked   []*lock.Entry
}

func (c *fakeChecker) Check(ctx context.Context, t Target) (CheckResult, error) {
	c.mu.Lock()
	c.checked = append(c.checked, t.FullName())
	release := c.release
	c.mu.Unlock()
	if release != nil {
		select {
		case <-release:
		case <-ctx.Done():
			return CheckResult{}, ctx.Err()
		}
	}
	return CheckResult{Safe: c.safe, Reason: c.reason, ServerUUID: "uuid-" + t.Name}, c.err
}

func (c *fakeChecker) Settled(_ context.Context, row *lock.Entry) (bool, string, error) {
	c.mu.Lock()
	defer c.mu.Unlock()
	c.asked = append(c.asked, row)
	return c.settled, "(still ALIVE)", nil
}

func newGuard(store *fakeStore, checker *fakeChecker) *Guard {
	return New(Options{
		UniverseID:     "u1",
		Cluster:        "aws-london",
		ValidationWait: 200 * time.Millisecond,
		CheckTimeout:   5 * time.Second,
	}, store, checker)
}

func pod(name string) Target {
	return Target{
		Namespace: "yb",
		Name:      name,
		UID:       "uid-" + name,
		Type:      TServer,
		Host:      name + ".yb-tservers.yb.svc.cluster.local",
	}
}

func TestSafeEvictionIsAllowedAndCached(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true}
	g := newGuard(store, checker)

	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("first eviction denied: %s", d.Message)
	}
	if got := store.current().Phase; got != lock.PhaseValidationPassed {
		t.Fatalf("phase = %s, want %s", got, lock.PhaseValidationPassed)
	}
	// A retry of the same eviction is answered from the row, without a new check.
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("retry denied: %s", d.Message)
	}
	if len(checker.checked) != 1 {
		t.Fatalf("checks = %d, want 1", len(checker.checked))
	}
}

// A retry later than --lock-ttl after the pass, e.g. after a PDB denied the eviction, runs
// the check again instead of trusting a stale result.
func TestStalePassIsRechecked(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true}
	g := newGuard(store, checker)

	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("first eviction denied: %s", d.Message)
	}
	store.advance(30 * time.Second)
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed ||
		len(checker.checked) != 1 {
		t.Fatalf("fresh retry: allowed=%v checks=%d, want cached", d.Allowed, len(checker.checked))
	}

	// The universe changed while the eviction was retried.
	store.advance(20 * time.Second)
	checker.mu.Lock()
	checker.safe, checker.reason = false, "tablet abc would lose quorum"
	checker.mu.Unlock()
	d := g.Evaluate(context.Background(), pod("yb-tserver-0"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgUnsafe) {
		t.Fatalf("stale retry: allowed=%v message=%q", d.Allowed, d.Message)
	}
	if len(checker.checked) != 2 || store.locks != 2 {
		t.Fatalf("checks=%d locks=%d, want 2 and 2", len(checker.checked), store.locks)
	}
	if got := store.current(); got.Phase != lock.PhaseValidationFailed ||
		got.OwnerUID != "uid-yb-tserver-0" {
		t.Fatalf("row = %+v", got)
	}

	// Another pod is still blocked by the failed recheck until it expires.
	if d := g.Evaluate(context.Background(), pod("yb-tserver-1")); d.Allowed {
		t.Fatal("other pod allowed during the recheck result")
	}
}

// Regression: the lock used to expire --lock-ttl after a pass while the evicted server
// was still shutting down and reported healthy, so the next pod's check passed too and
// both servers went down.
func TestNextPodWaitsForEvictedServerToGoDown(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true}
	g := newGuard(store, checker)

	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("first pod denied: %s", d.Message)
	}
	row := store.current()
	if row.ServerUUID != "uuid-yb-tserver-0" || row.ServerHost != pod("yb-tserver-0").Host {
		t.Fatalf("passed row does not record the server: %+v", row)
	}

	// Past --lock-ttl, but the first server is still up: the second pod waits unchecked.
	store.advance(41 * time.Second)
	d := g.Evaluate(context.Background(), pod("yb-tserver-1"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgWaitingForServer) {
		t.Fatalf("second pod: allowed=%v message=%q", d.Allowed, d.Message)
	}
	if len(checker.checked) != 1 || store.released != 0 {
		t.Fatalf("checks=%v released=%d", checker.checked, store.released)
	}
	if got := checker.asked[0].SinceAllowed.Round(time.Second); got != 41*time.Second {
		t.Fatalf("SinceAllowed = %v", got)
	}
	// A retry of the first eviction past --lock-ttl re-runs its check and keeps the lock.
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("retry of first pod denied: %s", d.Message)
	}
	if got := store.current(); got.Pod != "yb/yb-tserver-0" ||
		got.Phase != lock.PhaseValidationPassed ||
		len(checker.checked) != 2 {
		t.Fatalf("after the retry: row=%+v checks=%v", got, checker.checked)
	}

	// Once the first server is seen down, the lock is released and the second pod checked.
	checker.settled = true
	if d := g.Evaluate(context.Background(), pod("yb-tserver-1")); !d.Allowed {
		t.Fatalf("second pod after the first went down: %s", d.Message)
	}
	if got := store.current().Pod; got != "yb/yb-tserver-1" || store.released != 1 ||
		len(checker.checked) != 3 {
		t.Fatalf("holder=%s released=%d checks=%v", got, store.released, checker.checked)
	}
}

// A pass must be recorded before the eviction is allowed: an unrecorded row expires at
// --lock-ttl, and the next pod would not wait for this server to go down.
func TestUnrecordedPassIsDenied(t *testing.T) {
	store := &fakeStore{
		ttl:       40 * time.Second,
		settleTTL: 7 * time.Minute,
		updateErr: errors.New("connection reset"),
	}
	g := newGuard(store, &fakeChecker{safe: true})

	d := g.Evaluate(context.Background(), pod("yb-tserver-0"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgLockUnavailable) {
		t.Fatalf("allowed=%v message=%q", d.Allowed, d.Message)
	}
	if got := store.current().Phase; got != lock.PhaseValidating {
		t.Fatalf("phase = %s", got)
	}
}

func TestPassedLockExpiresAfterSettleTimeout(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true}
	g := newGuard(store, checker)

	g.Evaluate(context.Background(), pod("yb-tserver-0"))
	store.advance(7*time.Minute + time.Second)
	if d := g.Evaluate(context.Background(), pod("yb-tserver-1")); !d.Allowed {
		t.Fatalf("second pod after the settle timeout denied: %s", d.Message)
	}
	if len(checker.asked) != 0 {
		t.Fatalf("Settled asked for an expired row: %d", len(checker.asked))
	}
}

func TestFailedLockBlocksOtherPodUntilExpiry(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: false, reason: "unsafe"}
	g := newGuard(store, checker)

	g.Evaluate(context.Background(), pod("yb-tserver-0"))
	d := g.Evaluate(context.Background(), pod("yb-tserver-1"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgLockedByOther) {
		t.Fatalf("second pod: allowed=%v message=%q", d.Allowed, d.Message)
	}
	checker.safe = true
	store.advance(41 * time.Second)
	if d := g.Evaluate(context.Background(), pod("yb-tserver-1")); !d.Allowed {
		t.Fatalf("second pod after expiry denied: %s", d.Message)
	}
}

func TestYBATaskLeaseBlocksEvictionsUntilExpiry(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	now := store.now()
	store.row = &lock.Entry{
		OwnerType: lock.OwnerYBA,
		Phase:     lock.PhaseYBATask,
		OwnerUID:  "task-1",
		CreatedAt: now,
		ExpiresAt: now.Add(60 * time.Second),
	}
	checker := &fakeChecker{safe: true}
	g := newGuard(store, checker)

	d := g.Evaluate(context.Background(), pod("yb-tserver-0"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgLockedByYBATask+" task-1") {
		t.Fatalf("during task: allowed=%v message=%q", d.Allowed, d.Message)
	}
	if len(checker.checked) != 0 || len(checker.asked) != 0 {
		t.Fatalf(
			"checks = %d, settle checks = %d, want 0",
			len(checker.checked),
			len(checker.asked),
		)
	}

	store.advance(61 * time.Second)
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("after lease expiry denied: %s", d.Message)
	}
}

func TestUnsafeEvictionIsDeniedAndCached(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: false, reason: "tablet abc would lose quorum"}
	g := newGuard(store, checker)

	d := g.Evaluate(context.Background(), pod("yb-tserver-0"))
	want := MsgUnsafe + ": tablet abc would lose quorum"
	if d.Allowed || d.Message != want {
		t.Fatalf("got allowed=%v message=%q, want denied %q", d.Allowed, d.Message, want)
	}
	if got := store.current().Phase; got != lock.PhaseValidationFailed {
		t.Fatalf("phase = %s", got)
	}
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); d.Allowed || d.Message != want {
		t.Fatalf("retry: allowed=%v message=%q", d.Allowed, d.Message)
	}
	if len(checker.checked) != 1 {
		t.Fatalf("checks = %d, want 1", len(checker.checked))
	}
}

func TestCheckErrorIsDenied(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	g := newGuard(store, &fakeChecker{err: errors.New("master unreachable")})

	d := g.Evaluate(context.Background(), pod("yb-tserver-0"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgValidationFailure) {
		t.Fatalf("allowed=%v message=%q", d.Allowed, d.Message)
	}
}

func TestSlowCheckAnswersInProgressThenResult(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true, release: make(chan struct{})}
	g := newGuard(store, checker)

	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); d.Allowed ||
		d.Message != MsgInProgress {
		t.Fatalf("first: allowed=%v message=%q", d.Allowed, d.Message)
	}
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); d.Allowed ||
		d.Message != MsgInProgress {
		t.Fatalf("retry while running: allowed=%v message=%q", d.Allowed, d.Message)
	}

	close(checker.release)
	g.Wait(context.Background())
	if d := g.Evaluate(context.Background(), pod("yb-tserver-0")); !d.Allowed {
		t.Fatalf("after check: denied %q", d.Message)
	}
}

func TestRequestDeadlineAnswersInProgress(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true, release: make(chan struct{})}
	g := newGuard(store, checker)

	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Millisecond)
	defer cancel()
	if d := g.Evaluate(ctx, pod("yb-tserver-0")); d.Allowed || d.Message != MsgInProgress {
		t.Fatalf("allowed=%v message=%q", d.Allowed, d.Message)
	}
	close(checker.release)
	g.Wait(context.Background())
}

func TestLateResultDoesNotOverwriteNewHolder(t *testing.T) {
	store := &fakeStore{ttl: 40 * time.Second, settleTTL: 7 * time.Minute}
	checker := &fakeChecker{safe: true, release: make(chan struct{})}
	g := newGuard(store, checker)

	g.Evaluate(context.Background(), pod("yb-tserver-0")) // in progress
	store.advance(41 * time.Second)

	other := &fakeChecker{safe: false, reason: "unsafe"}
	g2 := newGuard(store, other)
	if d := g2.Evaluate(context.Background(), pod("yb-tserver-1")); d.Allowed {
		t.Fatal("second pod allowed")
	}

	close(checker.release)
	g.Wait(context.Background())
	row := store.current()
	if row.Pod != "yb/yb-tserver-1" || row.Phase != lock.PhaseValidationFailed {
		t.Fatalf("row overwritten: pod=%s phase=%s", row.Pod, row.Phase)
	}
}

func TestLockErrorIsDenied(t *testing.T) {
	store := &fakeStore{
		ttl:       40 * time.Second,
		settleTTL: 7 * time.Minute,
		tryErr:    errors.New("connection refused"),
	}
	g := newGuard(store, &fakeChecker{safe: true})

	d := g.Evaluate(context.Background(), pod("yb-tserver-0"))
	if d.Allowed || !strings.HasPrefix(d.Message, MsgLockUnavailable) {
		t.Fatalf("allowed=%v message=%q", d.Allowed, d.Message)
	}
}
