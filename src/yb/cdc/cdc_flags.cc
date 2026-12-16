// Copyright (c) YugabyteDB, Inc.
//
// Licensed under the Apache License, Version 2.0 (the "License"); you may not use this file except
// in compliance with the License.  You may obtain a copy of the License at
//
// http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software distributed under the License
// is distributed on an "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express
// or implied.  See the License for the specific language governing permissions and limitations
// under the License.
//

#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"

// The flags that set how long the CDC retention barriers last and how often they are refreshed.
// They are defined in one file because they are validated against each other, and a validator must
// be in the file that defines its flag.

DEFINE_RUNTIME_uint64(cdc_intent_retention_ms, 8 * 3600 * 1000,
    "Maximum downtime allowed for a CDC client, in milliseconds, to retain transaction intents "
    "A successful GetChanges poll refreshes a tablet-stream's active time. If no successful "
    "poll occurs within this period, the tablet-stream is considered expired and its CDC "
    "checkpoint no longer prevents garbage collection of unconsumed transaction intents. "
    "Must be no larger than cdc_wal_retention_time_secs * 1000, and at least "
    "update_min_cdc_indices_interval_secs * 1000, "
    "update_min_cdc_indices_master_interval_secs * 1000 and "
    "cdcsdk_retention_barrier_no_revision_interval_secs * 1000.");
TAG_FLAG(cdc_intent_retention_ms, advanced);

DEFINE_RUNTIME_uint32(cdc_wal_retention_time_secs, 8 * 3600,
    "WAL retention time in seconds to be used for tables which have a xCluster, "
    "or CDCSDK outbound stream. NOTE: Must be at least cdc_intent_retention_ms (in seconds).");

DEFINE_RUNTIME_int32(update_min_cdc_indices_interval_secs, 60,
    "How often to read cdc_state table to get the minimum applied index for each tablet "
    "across all streams. This information is used to correctly keep log files that "
    "contain unapplied entries. This is also the rate at which a tablet's minimum "
    "replicated index across all streams is sent to the other peers in the configuration. "
    "If flag enable_log_retention_by_op_idx is disabled, this flag has no effect. "
    "Must be no larger than cdc_intent_retention_ms (in seconds), and smaller than "
    "cdc_min_replicated_index_considered_stale_secs.");

DEFINE_RUNTIME_int32(update_min_cdc_indices_master_interval_secs, 300 /* 5 minutes */,
    "How often to read cdc_state table on master and move the retention barriers for the sys "
    "catalog tablet. Must be no larger than cdc_intent_retention_ms (in seconds), and smaller "
    "than cdc_min_replicated_index_considered_stale_secs_master.");

DEFINE_UNKNOWN_int32(cdc_min_replicated_index_considered_stale_secs, 1800,
    "If cdc_min_replicated_index hasn't been replicated in this amount of time, we reset its"
    "value to max int64 to avoid retaining any logs. Must be larger than "
    "update_min_cdc_indices_interval_secs.");

DEFINE_RUNTIME_int32(cdc_min_replicated_index_considered_stale_secs_master, 14400 /* 4 hours */,
    "Same as cdc_min_replicated_index_considered_stale_secs but applied to the sys catalog tablet "
    "on master. A higher default (4 hours) prevents premature reset of retention barriers on "
    "master followers that receive less frequent barrier updates. Must be larger than "
    "update_min_cdc_indices_master_interval_secs.");

DEFINE_RUNTIME_uint32(cdcsdk_retention_barrier_no_revision_interval_secs, 120,
    "Duration for which CDCSDK retention barriers cannot be revised from the "
    "cdcsdk_block_barrier_revision_start_time. Must be no larger than cdc_intent_retention_ms "
    "(in seconds).");

DEFINE_validator(cdc_intent_retention_ms,
    FLAG_DELAYED_COND_VALIDATOR(
        _value <= static_cast<uint64_t>(FINAL_FLAG_VALUE(cdc_wal_retention_time_secs)) * 1000,
        "Must be no larger than cdc_wal_retention_time_secs * 1000"),
    FLAG_DELAYED_COND_VALIDATOR(
        static_cast<int64_t>(_value) >=
            FINAL_FLAG_VALUE(update_min_cdc_indices_interval_secs) * 1000LL,
        "Must be at least update_min_cdc_indices_interval_secs * 1000"),
    FLAG_DELAYED_COND_VALIDATOR(
        static_cast<int64_t>(_value) >=
            FINAL_FLAG_VALUE(update_min_cdc_indices_master_interval_secs) * 1000LL,
        "Must be at least update_min_cdc_indices_master_interval_secs * 1000"),
    FLAG_DELAYED_COND_VALIDATOR(
        _value >=
            static_cast<uint64_t>(
                FINAL_FLAG_VALUE(cdcsdk_retention_barrier_no_revision_interval_secs)) * 1000,
        "Must be at least cdcsdk_retention_barrier_no_revision_interval_secs * 1000"));

DEFINE_validator(update_min_cdc_indices_interval_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        _value * 1000LL <= static_cast<int64_t>(FINAL_FLAG_VALUE(cdc_intent_retention_ms)),
        "Must be no larger than cdc_intent_retention_ms (in seconds)"),
    FLAG_DELAYED_COND_VALIDATOR(
        _value < FINAL_FLAG_VALUE(cdc_min_replicated_index_considered_stale_secs),
        "Must be smaller than cdc_min_replicated_index_considered_stale_secs"));

DEFINE_validator(update_min_cdc_indices_master_interval_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        _value * 1000LL <= static_cast<int64_t>(FINAL_FLAG_VALUE(cdc_intent_retention_ms)),
        "Must be no larger than cdc_intent_retention_ms (in seconds)"),
    FLAG_DELAYED_COND_VALIDATOR(
        _value < FINAL_FLAG_VALUE(cdc_min_replicated_index_considered_stale_secs_master),
        "Must be smaller than cdc_min_replicated_index_considered_stale_secs_master"));

DEFINE_validator(cdc_min_replicated_index_considered_stale_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        _value > FINAL_FLAG_VALUE(update_min_cdc_indices_interval_secs),
        "Must be larger than update_min_cdc_indices_interval_secs"));

DEFINE_validator(cdc_min_replicated_index_considered_stale_secs_master,
    FLAG_DELAYED_COND_VALIDATOR(
        _value > FINAL_FLAG_VALUE(update_min_cdc_indices_master_interval_secs),
        "Must be larger than update_min_cdc_indices_master_interval_secs"));

DEFINE_validator(cdcsdk_retention_barrier_no_revision_interval_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        static_cast<uint64_t>(_value) * 1000 <= FINAL_FLAG_VALUE(cdc_intent_retention_ms),
        "Must be no larger than cdc_intent_retention_ms (in seconds)"));

DEFINE_validator(cdc_wal_retention_time_secs,
    FLAG_DELAYED_COND_VALIDATOR(
        FINAL_FLAG_VALUE(cdc_intent_retention_ms) <= static_cast<uint64_t>(_value) * 1000,
        "Must be at least cdc_intent_retention_ms (in seconds)"));
