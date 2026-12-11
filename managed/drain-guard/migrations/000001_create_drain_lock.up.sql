-- drain-guard lock table, Phase 1.
--
-- One row per universe. The row is the universe-wide lock: while it is unexpired, only
-- the pod named in it can be approved. YSQL has no row TTL, so each row carries
-- expires_at; an expired row counts as no lock and is taken over by the next eviction.
--
-- Phases (Phase 1): validating -> validation_passed | validation_failed
--
-- A validation_passed row records the server that was allowed down and is kept until that
-- server is seen down or restarted (or --eviction-settle-timeout passes), because the
-- master keeps reporting an evicted server healthy while its pod shuts down.
--
-- A YBA task that takes pods down holds the same row as a lease: owner_type yba, phase
-- yba_task, its task UUID as owner_uid, and no cluster or pod, so evictions and YBA tasks
-- exclude each other (see README.md, "YBA task lease").

CREATE TABLE IF NOT EXISTS drain_lock (
  universe_id  text PRIMARY KEY,
  cluster      text,                   -- Kubernetes cluster of the evicted pod, e.g. aws-london
  pod          text,                   -- <namespace>/<pod name>, for logs and operators
  owner_uid    text NOT NULL,          -- pod UID of the eviction, which retries must match, or
                                       -- the YBA task UUID for yba_task
  owner_type   text NOT NULL CHECK (owner_type IN ('tserver', 'master', 'yba')),
                                       -- server type of the evicted pod, or yba for a YBA task
  phase        text NOT NULL CHECK (phase IN ('validating', 'validation_passed', 'validation_failed',
                                             'yba_task')),
  reason       text,                   -- result detail returned to the caller
  server_uuid  text,                   -- server allowed down, set with validation_passed
  server_host  text,                   -- its host from --pod-address-template, to find it in
                                       -- the master's /api/v1/tablet-servers or
                                       -- /api/v1/masters listing
  server_seqno bigint,                 -- its instance_seqno, which changes when it restarts;
                                       -- NULL when the master did not report it
  allowed_at   timestamptz,            -- when the eviction was allowed
  created_at   timestamptz NOT NULL DEFAULT now(),
  updated_at   timestamptz NOT NULL DEFAULT now(),
  expires_at   timestamptz NOT NULL, -- No formal expiry but used to determine if the lock is still valid
  CONSTRAINT drain_lock_holder_check CHECK (
    (owner_type = 'yba') = (phase = 'yba_task')
    AND (owner_type = 'yba' OR (cluster IS NOT NULL AND pod IS NOT NULL)))
) SPLIT INTO 1 TABLETS;
