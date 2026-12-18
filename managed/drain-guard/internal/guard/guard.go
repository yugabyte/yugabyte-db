// Copyright (c) YugabyteDB, Inc.

// This is the entry point for the all checks.

package guard

import (
	"context"
	"fmt"
	"sync"
	"time"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/log"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock"
)

// ServerType is the YugabyteDB server a pod runs.
type ServerType string

const (
	TServer ServerType = "tserver"
	Master  ServerType = "master"
)

const LockAttempts = 3

// RecordTimeout bounds recording a check's result, on its own context after the check.
const RecordTimeout = 5 * time.Second

// Messages returned to the caller. kubectl drain and node autoscalers retry denied
// evictions, so "in progress" and "locked" denials resolve on a later attempt.
const (
	MsgSafe              = "Eviction safe"
	MsgUnsafe            = "Eviction unsafe"
	MsgInProgress        = "Validation in progress"
	MsgLockedByOther     = "Already locked by other eviction"
	MsgLockedByYBATask   = "Locked by YBA task"
	MsgWaitingForServer  = "Waiting for the previously evicted server to go down"
	MsgOtherPodDisrupted = "Another pod of the universe is not available"
	MsgLockUnavailable   = "drain-guard lock unavailable"
	MsgLockContention    = "drain-guard lock contention, retry"
	MsgValidationFailure = "Eviction safety check failed"
)

// LockStore is the drain lock table.
type LockStore interface {
	// Try applying the lock.
	TryLock(ctx context.Context, req lock.Request) (lock.Token, bool, error)
	// Get the current lock entry.
	Get(ctx context.Context, universeID string) (*lock.Entry, error)
	// Update the current lock entry like changing the phase.
	Update(ctx context.Context, tok lock.Token, res lock.Result) (bool, error)
	// Release expires the lock entry taken with tok.
	Release(ctx context.Context, tok lock.Token) (bool, error)
}

// CheckResult is the outcome of a safety check.
type CheckResult struct {
	Safe   bool
	Reason string
	// ServerUUID and ServerSeqno are the pod's server and its instance sequence number (0
	// when unknown), recorded with a pass so that later evictions can tell when it has gone
	// down or restarted.
	ServerUUID  string
	ServerSeqno int64
}

// Checker runs the database safety checks.
type Checker interface {
	// Check returns whether the pod's server can be taken down. An error means the check
	// could not be completed.
	Check(ctx context.Context, t Target) (CheckResult, error)
	// Settled returns whether the server that row allowed down is now seen down or has
	// restarted, with the reason when it has not.
	Settled(ctx context.Context, row *lock.Entry) (bool, string, error)
}

// Target is the pod being evicted.
type Target struct {
	Namespace string
	Name      string
	UID       string
	Type      ServerType
	Host      string
}

// FullName returns <namespace>/<name>.
func (t Target) FullName() string {
	return t.Namespace + "/" + t.Name
}

// Decision is the answer to one admission request.
type Decision struct {
	Allowed bool
	Message string
}

// Options are the timing settings of the guard.
type Options struct {
	UniverseID string
	Cluster    string
	// ValidationWait is how long a request waits for the check before answering
	// MsgInProgress.
	ValidationWait time.Duration
	// CheckTimeout bounds the check, which continues after the request has been answered.
	CheckTimeout time.Duration
}

// Guard serializes and validates evictions for one universe.
type Guard struct {
	opts    Options
	store   LockStore
	checker Checker
	checks  sync.WaitGroup
}

// New returns a Guard.
func New(opts Options, store LockStore, checker Checker) *Guard {
	return &Guard{opts: opts, store: store, checker: checker}
}

// Evaluate decides whether t may be taken down. ctx carries the request deadline.
// This is the entry point for this guard.
func (g *Guard) Evaluate(ctx context.Context, t Target) Decision {
	// Create the lock request.
	req := lock.Request{
		UniverseID: g.opts.UniverseID,
		Cluster:    g.opts.Cluster,
		Pod:        t.FullName(),
		PodUID:     t.UID,
		OwnerType:  string(t.Type),
	}
	// The row can expire between TryLock and Get; try again a couple of times.
	for attempt := 0; attempt < LockAttempts; attempt++ {
		tok, acquired, err := g.store.TryLock(ctx, req)
		if err != nil {
			log.Logger().Error("Acquiring the DB lock", "pod", t.FullName(), "error", err)
			return deny("%s: %v", MsgLockUnavailable, err)
		}
		if acquired {
			log.Logger().Info("DB lock acquired", "pod", t.FullName(), "uid", t.UID, "type", t.Type)
			return g.validate(ctx, t, tok)
		}
		// Get the entry for this universe ID.
		row, err := g.store.Get(ctx, g.opts.UniverseID)
		if err != nil {
			log.Logger().Error("Reading the DB lock entry", "pod", t.FullName(), "error", err)
			return deny("%s: %v", MsgLockUnavailable, err)
		}
		if row == nil || !row.Live {
			log.Logger().Debug("Lock is expired, retrying")
			continue
		}
		// The master reports an evicted server healthy until its pod has shut down and its
		// heartbeats have timed out, so another pod's check would pass with both servers
		// about to be down. Wait until the allowed server is seen down or restarted; from
		// then on the checks count it as down until it has recovered.
		if row.OwnerUID != t.UID && row.Phase == lock.PhaseValidationPassed {
			// Only another pod's eviction releases a passed row early, here once its server
			// has settled; otherwise it expires at --eviction-settle-timeout.
			settled, reason, err := g.checker.Settled(ctx, row)
			if err != nil {
				log.Logger().
					Error("Checking the previously evicted server", "pod", row.Pod, "error", err)
				return deny("%s: %v", MsgValidationFailure, err)
			}
			if !settled {
				return deny("%s: %s %s", MsgWaitingForServer, row.Pod, reason)
			}
			// Release the lock proactively if it is already settled.
			if _, err := g.store.Release(ctx, row.Token(g.opts.UniverseID)); err != nil {
				log.Logger().Error("Releasing the drain lock", "pod", row.Pod, "error", err)
				return deny("%s: %v", MsgLockUnavailable, err)
			}
			log.Logger().Info("Drain lock released", "pod", row.Pod, "next", t.FullName())
			continue
		}
		return fromLockEntry(t, row)
	}
	return deny("%s", MsgLockContention)
}

// Wait blocks until running checks finish or ctx is done, so their results get recorded
// before shutdown. A check that is cut off leaves its row to expire.
func (g *Guard) Wait(ctx context.Context) {
	done := make(chan struct{})
	go func() {
		g.checks.Wait()
		close(done)
	}()
	select {
	case <-done:
	case <-ctx.Done():
	}
}

// validate runs the check under the lock taken with tok. The check runs on its own
// context so its result is recorded even if the request gives up waiting.
func (g *Guard) validate(ctx context.Context, t Target, tok lock.Token) Decision {
	result := make(chan Decision, 1)
	g.checks.Add(1)
	go func() {
		// Run async and wait for the validation time.
		defer g.checks.Done()
		result <- g.runCheckAsync(t, tok)
	}()
	// Wait for this duration before returning.
	// The check keeps running asynchronously after the caller returns.
	timer := time.NewTimer(g.opts.ValidationWait)
	defer timer.Stop()
	select {
	case d := <-result:
		return d
	case <-timer.C:
	case <-ctx.Done():
	}
	// Timer has expired, keep it running.
	log.Logger().Info("Safety check still running", "pod", t.FullName())
	return deny("%s", MsgInProgress)
}

// Run check on the checker.
func (g *Guard) runCheckAsync(t Target, tok lock.Token) Decision {
	ctx, cancel := context.WithTimeout(context.Background(), g.opts.CheckTimeout)
	defer cancel()

	start := time.Now()
	res, err := g.checker.Check(ctx, t)
	rec := lock.Result{
		Phase:       lock.PhaseValidationPassed,
		ServerUUID:  res.ServerUUID,
		ServerHost:  t.Host,
		ServerSeqno: res.ServerSeqno,
	}
	d := Decision{Allowed: true, Message: MsgSafe}
	switch {
	case err != nil:
		rec = lock.Result{Phase: lock.PhaseValidationFailed}
		d = deny("%s: %v", MsgValidationFailure, err)
	case !res.Safe:
		rec = lock.Result{Phase: lock.PhaseValidationFailed}
		d = deny("%s: %s", MsgUnsafe, res.Reason)
	}
	rec.Reason = d.Message
	log.Logger().Info("Safety check finished", "pod", t.FullName(), "phase", rec.Phase,
		"duration", time.Since(start).Round(time.Millisecond), "message", d.Message)

	// Recording uses a fresh context: the check may have used up ctx.
	recCtx, recCancel := context.WithTimeout(context.Background(), RecordTimeout)
	defer recCancel()
	recorded, err := g.store.Update(recCtx, tok, rec)
	switch {
	case err != nil:
		// The row stays "validating" until it expires, which keeps blocking other pods.
		log.Logger().Error("Recording the validation result", "pod", t.FullName(), "error", err)
		if d.Allowed {
			// Unrecorded, the row expires at --lock-ttl and other pods would not wait for
			// this server to go down.
			d = deny("%s: %v", MsgLockUnavailable, err)
		}
	case !recorded:
		log.Logger().
			Warn("Lock expired before the validation result was recorded", "pod", t.FullName())
		if d.Allowed {
			d = deny("%s", MsgLockContention)
		}
	}
	return d
}

// fromLockEntry answers from an existing, unexpired lock row.
func fromLockEntry(t Target, row *lock.Entry) Decision {
	if row.Phase == lock.PhaseYBATask {
		return deny("%s %s until %s", MsgLockedByYBATask,
			row.OwnerUID, row.ExpiresAt.UTC().Format(time.RFC3339))
	}
	if row.OwnerUID != t.UID {
		return deny("%s: %s (%s) until %s", MsgLockedByOther,
			row.Pod, row.Phase, row.ExpiresAt.UTC().Format(time.RFC3339))
	}
	switch row.Phase {
	case lock.PhaseValidationPassed:
		return Decision{Allowed: true, Message: MsgSafe}
	case lock.PhaseValidationFailed:
		return Decision{Message: row.Reason}
	default:
		return deny("%s", MsgInProgress)
	}
}

func deny(format string, args ...any) Decision {
	return Decision{Message: fmt.Sprintf(format, args...)}
}
