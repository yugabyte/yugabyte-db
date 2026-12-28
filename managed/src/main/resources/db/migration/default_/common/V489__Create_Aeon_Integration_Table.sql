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
    ingest_url         VARCHAR(1000) NOT NULL,
    service_key        bytea         NOT NULL,
    ybm_account_id     UUID          NOT NULL,
    ybm_project_id     UUID          NOT NULL,
    ybm_integration_id UUID          NOT NULL,
    ingest_keys        bytea,
    state              VARCHAR(16)   NOT NULL DEFAULT 'ACTIVE',
    last_error         TEXT,
    last_error_time    TIMESTAMP,
    create_time        TIMESTAMP     NOT NULL DEFAULT current_timestamp(0),
    update_time        TIMESTAMP     NOT NULL DEFAULT current_timestamp(0),
    CONSTRAINT pk_aeon_integration PRIMARY KEY (uuid),
    CONSTRAINT fk_aeon_integration_customer_uuid FOREIGN KEY (customer_uuid)
        REFERENCES customer (uuid) ON DELETE CASCADE,
    CONSTRAINT uq_aeon_integration_name UNIQUE (customer_uuid, name),
    -- One row per YBM integration: a row revokes the integration's keys it does not hold, so two
    -- rows sharing one would revoke each other's.
    CONSTRAINT uq_aeon_integration_ybm_integration_id UNIQUE (ybm_integration_id)
);


-- The universes YBA has registered with YBM through an integration, so that the sync loop
-- deregisters a universe once it no longer uses the integration, including one that was deleted.
-- No foreign key to universe for that reason.
CREATE TABLE IF NOT EXISTS aeon_registered_universe (
    universe_uuid    UUID      NOT NULL,
    integration_uuid UUID      NOT NULL,
    register_time    TIMESTAMP NOT NULL DEFAULT current_timestamp(0),
    CONSTRAINT pk_aeon_registered_universe PRIMARY KEY (universe_uuid),
    CONSTRAINT fk_aeon_registered_universe_integration_uuid FOREIGN KEY (integration_uuid)
        REFERENCES aeon_integration (uuid) ON DELETE CASCADE
);
