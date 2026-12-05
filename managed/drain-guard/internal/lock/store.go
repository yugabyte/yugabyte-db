// Copyright (c) YugabyteDB, Inc.

// Package lock implements the universe-wide drain lock on the drain_lock YSQL table
// (migrations/000001_create_drain_lock.up.sql).
//
// One row per universe is the lock. An unexpired row blocks every other pod; an expired
// row counts as no lock and is taken over by the next eviction. All times come from now()
// in YSQL, not the webhook's clock. now() is the wall clock of the tserver that runs the
// statement, so webhooks in different Kubernetes clusters agree on expiry to within the
// clock skew between tservers.
package lock

import (
	"context"
	"errors"
	"fmt"
	"time"

	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgconn"

	"github.com/yugabyte/yugabyte-db/managed/drain-guard/internal/lock/db"
)

// Phase is the state recorded in a lock row.
type Phase string

// A row is taken in PhaseValidating and moves once, through Update, to passed or failed.
// The result then answers retries of the same eviction until the row expires. A passed row
// is extended to the settle timeout and released early, through Release, once the server
// it allowed down is seen down or restarted.
//
// PhaseYBATask marks a row held by a YBA task as a lease (migrations/README.md). drain-guard
// never writes it; it only takes the row over once it expires.
const (
	PhaseValidating       Phase = "validating"
	PhaseValidationPassed Phase = "validation_passed"
	PhaseValidationFailed Phase = "validation_failed"
	PhaseYBATask          Phase = "yba_task"
)

// OwnerYBA is the owner_type of a row held by a YBA task.
const OwnerYBA = "yba"

const QueryAttempts = 3

// tryLockSQL takes the row when it is absent or expired, or is a pass of the same eviction
// allowed more than the lock TTL ($6) ago, which a retry checks again since the universe
// may have changed. Otherwise the WHERE makes the upsert a no-op, so RETURNING yields no
// row and TryLock reports false.
const tryLockSQL = `
INSERT INTO drain_lock AS l
  (universe_id, cluster, pod, owner_uid, owner_type, phase, reason,
   created_at, updated_at, expires_at)
VALUES ($1, $2, $3, $4, $5, 'validating', NULL,
   now(), now(), now() + make_interval(secs => $6))
ON CONFLICT (universe_id) DO UPDATE SET
  cluster = EXCLUDED.cluster, pod = EXCLUDED.pod, owner_uid = EXCLUDED.owner_uid,
  owner_type = EXCLUDED.owner_type, phase = EXCLUDED.phase, reason = NULL,
  server_uuid = NULL, server_host = NULL, server_seqno = NULL, allowed_at = NULL,
  created_at = EXCLUDED.created_at, updated_at = EXCLUDED.updated_at,
  expires_at = EXCLUDED.expires_at
WHERE l.expires_at <= now()
   OR (l.owner_uid = EXCLUDED.owner_uid AND l.phase = 'validation_passed'
       AND l.allowed_at <= now() - make_interval(secs => $6))
RETURNING created_at`

// getSQL computes the time since allowed_at on the database clock, so it can be compared
// with a server's uptime without trusting the webhook's clock.
const getSQL = `
SELECT coalesce(cluster, ''), coalesce(pod, ''), owner_uid, owner_type,
       phase, coalesce(reason, ''),
       coalesce(server_uuid, ''), coalesce(server_host, ''), coalesce(server_seqno, 0),
       coalesce(extract(epoch FROM now() - allowed_at), 0)::float8,
       created_at, expires_at, expires_at > now()
FROM drain_lock WHERE universe_id = $1`

// updateSQL records the result. A pass also records the server and extends the row to the
// settle timeout ($8), so it keeps blocking other pods while the server goes down.
const updateSQL = `
UPDATE drain_lock SET phase = $4, reason = $5, updated_at = now(),
  server_uuid = $6, server_host = $7, server_seqno = nullif($9::bigint, 0),
  allowed_at = CASE WHEN $4 = 'validation_passed' THEN now() END,
  expires_at = CASE WHEN $4 = 'validation_passed'
    THEN now() + make_interval(secs => $8) ELSE expires_at END
WHERE universe_id = $1 AND owner_uid = $2 AND created_at = $3 AND phase = 'validating'`

const releaseSQL = `
UPDATE drain_lock SET expires_at = now(), updated_at = now()
WHERE universe_id = $1 AND owner_uid = $2 AND created_at = $3`

// Request describes the eviction asking for the lock.
type Request struct {
	UniverseID string
	Cluster    string
	Pod        string // <namespace>/<name>
	PodUID     string
	OwnerType  string // tserver or master
}

// Token identifies one acquisition of the lock. Only the holder of the token can record
// the result, so a check that finishes after its lock expired and was re-taken does not
// overwrite the new holder's row.
type Token struct {
	UniverseID string
	OwnerUID   string
	CreatedAt  time.Time
}

// Result is the outcome of the safety check recorded by Update.
type Result struct {
	Phase  Phase
	Reason string
	// ServerUUID, ServerHost and ServerSeqno identify the server allowed down, for a pass.
	// ServerSeqno is 0 when unknown.
	ServerUUID  string
	ServerHost  string
	ServerSeqno int64
}

// Entry is the current lock row.
type Entry struct {
	Cluster string
	Pod     string
	// OwnerUID is the pod UID of the eviction, or the task UUID for PhaseYBATask, whose
	// eviction fields are empty.
	OwnerUID string
	// OwnerType is tserver or master for an eviction, or OwnerYBA.
	OwnerType string
	Phase     Phase
	Reason    string
	// ServerUUID, ServerHost and ServerSeqno are the server allowed down by a
	// validation_passed row. ServerSeqno is 0 when unknown.
	ServerUUID  string
	ServerHost  string
	ServerSeqno int64
	// SinceAllowed is the time since the eviction was allowed, by the database clock.
	SinceAllowed time.Duration
	CreatedAt    time.Time
	ExpiresAt    time.Time
	// Live is false once the row has expired by the database clock.
	Live bool
}

// Token returns the token of the acquisition that wrote the row.
func (e *Entry) Token(universeID string) Token {
	return Token{UniverseID: universeID, OwnerUID: e.OwnerUID, CreatedAt: e.CreatedAt}
}

// Store is the lock table.

type Store struct {
	db  db.DB
	ttl time.Duration
	// settleTTL is how long a passed row is kept at most.
	settleTTL time.Duration
}

// NewStore returns the lock table on d, which it closes on Close.
func NewStore(d db.DB, ttl, settleTTL time.Duration) *Store {
	return &Store{db: d, ttl: ttl, settleTTL: settleTTL}
}

// Close closes the connections.
func (s *Store) Close() {
	s.db.Close()
}

// TryLock takes the lock if there is no row, the row has expired, or it is a stale pass
// of the same eviction (see tryLockSQL). It returns false, without error, when the row is
// held; the caller reads it with Get.
func (s *Store) TryLock(ctx context.Context, req Request) (Token, bool, error) {
	var createdAt time.Time
	err := withRetry(ctx, func() error {
		return s.db.QueryRow(ctx, tryLockSQL, []any{
			req.UniverseID, req.Cluster, req.Pod, req.PodUID, req.OwnerType,
			s.ttl.Seconds(),
		}, &createdAt)
	})
	if errors.Is(err, pgx.ErrNoRows) {
		return Token{}, false, nil
	}
	if err != nil {
		return Token{}, false, fmt.Errorf("Taking the drain lock: %w", err)
	}
	return Token{UniverseID: req.UniverseID, OwnerUID: req.PodUID, CreatedAt: createdAt}, true, nil
}

// Get returns the lock row, or nil if there is none.
func (s *Store) Get(ctx context.Context, universeID string) (*Entry, error) {
	var r Entry
	var phase string
	var sinceAllowed float64
	err := withRetry(ctx, func() error {
		return s.db.QueryRow(ctx, getSQL, []any{universeID},
			&r.Cluster, &r.Pod, &r.OwnerUID, &r.OwnerType, &phase, &r.Reason,
			&r.ServerUUID, &r.ServerHost, &r.ServerSeqno, &sinceAllowed,
			&r.CreatedAt, &r.ExpiresAt, &r.Live)
	})
	if errors.Is(err, pgx.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, fmt.Errorf("Reading the drain lock: %w", err)
	}
	r.Phase = Phase(phase)
	r.SinceAllowed = time.Duration(sinceAllowed * float64(time.Second))
	return &r, nil
}

// Update records the result of the safety check on the lock taken with tok. The result
// serves retries of the same eviction until the row expires; a pass extends the row to the
// settle timeout. It returns false if the row was taken over in the meantime.
func (s *Store) Update(ctx context.Context, tok Token, res Result) (bool, error) {
	var n int64
	err := withRetry(ctx, func() error {
		var err error
		n, err = s.db.Exec(ctx, updateSQL, tok.UniverseID, tok.OwnerUID, tok.CreatedAt,
			string(res.Phase), res.Reason, res.ServerUUID, res.ServerHost, s.settleTTL.Seconds(),
			res.ServerSeqno)
		return err
	})
	if err != nil {
		return false, fmt.Errorf("Recording the validation result: %w", err)
	}
	return n == 1, nil
}

// Release expires the row taken with tok, so the next eviction can take the lock. It
// returns false if the row was taken over in the meantime.
func (s *Store) Release(ctx context.Context, tok Token) (bool, error) {
	var n int64
	err := withRetry(ctx, func() error {
		var err error
		n, err = s.db.Exec(ctx, releaseSQL, tok.UniverseID, tok.OwnerUID, tok.CreatedAt)
		return err
	})
	if err != nil {
		return false, fmt.Errorf("Releasing the drain lock: %w", err)
	}
	return n == 1, nil
}

// withRetry retries transaction conflicts, which YSQL reports when two webhooks write the
// row at the same moment.
func withRetry(ctx context.Context, fn func() error) error {
	backoff := 50 * time.Millisecond
	for attempt := 1; ; attempt++ {
		err := fn()
		if err == nil || attempt > QueryAttempts || !isRetryable(err) {
			return err
		}
		select {
		case <-ctx.Done():
			return err
		case <-time.After(backoff):
		}
		backoff *= 2
	}
}

func isRetryable(err error) bool {
	var pgErr *pgconn.PgError
	if !errors.As(err, &pgErr) {
		return false
	}
	switch pgErr.Code {
	case "40001", "40P01": // serialization_failure, deadlock_detected
		return true
	}
	return false
}
