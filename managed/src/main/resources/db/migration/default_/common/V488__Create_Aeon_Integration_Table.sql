-- Copyright (c) YugabyteDB, Inc.

-- A connection to a YugabyteDB Aeon (YBM) YugabyteDB Anywhere integration. YBA keeps the
-- integration's service key and uses it to mint and rotate the ingest keys its collectors present
-- to YBM's ingest endpoint. The service key and the ingest keys are encrypted by Ebean's
-- @Encrypted, so those columns hold pgp_sym_encrypt output.
CREATE TABLE IF NOT EXISTS aeon_integration (
    uuid               UUID          NOT NULL,
    customer_uuid      UUID          NOT NULL,
    name               VARCHAR(255)  NOT NULL,
    ybm_url            VARCHAR(1000) NOT NULL,
    ingest_url         VARCHAR(1000),
    service_key        bytea         NOT NULL,
    ybm_account_id     UUID          NOT NULL,
    ybm_project_id     UUID          NOT NULL,
    ybm_integration_id UUID          NOT NULL,
    ingest_keys        bytea,
    last_error         TEXT,
    last_error_time    TIMESTAMP,
    create_time        TIMESTAMP     NOT NULL DEFAULT current_timestamp(0),
    update_time        TIMESTAMP     NOT NULL DEFAULT current_timestamp(0),
    CONSTRAINT pk_aeon_integration PRIMARY KEY (uuid),
    CONSTRAINT fk_aeon_integration_customer_uuid FOREIGN KEY (customer_uuid)
        REFERENCES customer (uuid) ON DELETE CASCADE,
    CONSTRAINT uq_aeon_integration_name UNIQUE (customer_uuid, name)
);

-- The Perf Advisor Endpoint an Aeon integration maintains. Set only on that endpoint, which the
-- integration creates, updates and deletes; the endpoint API refuses to change it.
ALTER TABLE perf_advisor_endpoint ADD COLUMN IF NOT EXISTS aeon_integration_uuid UUID;
ALTER TABLE perf_advisor_endpoint DROP CONSTRAINT IF EXISTS fk_perf_advisor_endpoint_aeon_integration;
ALTER TABLE perf_advisor_endpoint ADD CONSTRAINT fk_perf_advisor_endpoint_aeon_integration
    FOREIGN KEY (aeon_integration_uuid) REFERENCES aeon_integration (uuid);
CREATE UNIQUE INDEX IF NOT EXISTS uq_perf_advisor_endpoint_aeon_integration
    ON perf_advisor_endpoint (aeon_integration_uuid);
