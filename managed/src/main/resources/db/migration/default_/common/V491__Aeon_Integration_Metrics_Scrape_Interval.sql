-- Copyright (c) YugabyteDB, Inc.

-- How often the DB nodes of universes sending through an Aeon integration are scraped for it.
ALTER TABLE aeon_integration
    ADD COLUMN IF NOT EXISTS metrics_scrape_interval_sec INTEGER NOT NULL DEFAULT 30;
