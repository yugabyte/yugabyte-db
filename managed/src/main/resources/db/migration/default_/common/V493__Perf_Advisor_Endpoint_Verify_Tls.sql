-- Copyright (c) YugabyteDB, Inc.

-- Whether the collector verifies a Perf Advisor Endpoint's TLS certificates: the chain against the
-- JVM trust store and the host name, on both the metrics and the Collection API endpoints. Perf
-- Advisor 1.10.0 and later verify by default, so the column defaults to true to match; a
-- destination reached by IP address or Kubernetes service name, which cannot present a certificate
-- for that address, turns it off.
ALTER TABLE perf_advisor_endpoint ADD COLUMN IF NOT EXISTS verify_tls BOOLEAN NOT NULL DEFAULT TRUE;
