// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/tserver/tserver-path-handlers.h"

#include <algorithm>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

#include "yb/cdc/cdc_service.h"
#include "yb/cdc/xrepl_stream_stats.h"

#include "yb/common/version_info.h"

#include "yb/consensus/consensus.h"
#include "yb/consensus/consensus.pb.h"
#include "yb/consensus/log.h"
#include "yb/consensus/log_anchor_registry.h"
#include "yb/consensus/quorum_util.h"

#include "yb/docdb/properties_collector/sst_stats_aggregator.h"
#include "yb/docdb/properties_collector/sst_stats_collector.h"

#include "yb/encryption/encryption_key_report.h"
#include "yb/encryption/encryption_util.h"
#include "yb/encryption/header_manager_impl.h"
#include "yb/encryption/universe_key_manager.h"

#include "yb/fs/fs_manager.h"

#include "yb/gutil/map-util.h"
#include "yb/gutil/walltime.h"
#include "yb/gutil/strings/human_readable.h"
#include "yb/gutil/strings/join.h"
#include "yb/gutil/strings/numbers.h"

#include "yb/rocksdb/db.h"
#include "yb/rocksdb/util/options_parser.h"

#include "yb/server/clock.h"
#include "yb/server/webui_util.h"

#include "yb/tablet/maintenance_manager.h"
#include "yb/tablet/tablet.h"
#include "yb/tablet/tablet.pb.h"
#include "yb/tablet/tablet_bootstrap_if.h"
#include "yb/tablet/tablet_metadata.h"
#include "yb/tablet/tablet_peer.h"
#include "yb/tablet/transaction_participant.h"

#include "yb/tserver/service_util.h"
#include "yb/tserver/tablet_server.h"
#include "yb/tserver/ts_local_lock_manager.h"
#include "yb/tserver/ts_tablet_manager.h"
#include "yb/tserver/tserver_cgroup_manager.h"
#include "yb/tserver/xcluster_consumer_if.h"
#include "yb/tserver/xcluster_poller_stats.h"

#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/html_print_helper.h"
#include "yb/util/jsonwriter.h"
#include "yb/util/monotime.h"
#include "yb/util/prometheus_metric_filter.h"
#include "yb/util/stol_utils.h"
#include "yb/util/timestamp.h"
#include "yb/util/url-coding.h"

using yb::consensus::GetConsensusRole;
using yb::consensus::CONSENSUS_CONFIG_COMMITTED;
using yb::consensus::ConsensusStatePB;
using yb::consensus::RaftPeerPB;
using yb::consensus::OperationStatusPB;
using yb::tablet::MaintenanceManagerStatusPB;
using yb::tablet::MaintenanceManagerStatusPB_CompletedOpPB;
using yb::tablet::MaintenanceManagerStatusPB_MaintenanceOpPB;
using yb::tablet::Tablet;
using yb::tablet::TabletDataState;
using yb::tablet::TabletPeer;
using yb::tablet::TabletStatusPB;
using yb::tablet::Operation;

using std::endl;
using std::shared_ptr;
using std::vector;
using std::string;

using namespace std::placeholders;  // NOLINT(build/namespaces)

DEFINE_UNKNOWN_bool(enable_intentsdb_page, false,
    "Enable displaying the contents of intentsdb page.");

DECLARE_bool(enable_xcluster_stat_collection);
DECLARE_bool(enable_active_table_metrics_filtering);

namespace {

// A struct representing some information about a tablet peer.
struct TabletPeerInfo {
  string namespace_name;
  string name;
  // The table attributes the table's metrics carry, such as table_type.
  yb::MetricAttributeMap metric_attributes;
  bool is_hidden;
  uint64_t num_sst_files;
  yb::tablet::TabletOnDiskSizeInfo disk_size_info;
  bool has_on_disk_size;
  yb::PeerRole raft_role;
};

// An identifier for a table, according to the `/tables` page.
struct TableIdentifier {
  string uuid;
  string state;
};

// A struct representing some information about a table.
struct TableInfo {
  string namespace_name;
  string name;
  yb::MetricAttributeMap metric_attributes;
  bool is_hidden;
  uint64_t num_sst_files;
  yb::tablet::TabletOnDiskSizeInfo disk_size_info;
  bool has_complete_on_disk_size;
  std::map<yb::PeerRole, size_t> raft_role_counts;

  explicit TableInfo(TabletPeerInfo info)
      : namespace_name(info.namespace_name),
        name(info.name),
        metric_attributes(std::move(info.metric_attributes)),
        is_hidden(info.is_hidden),
        num_sst_files(info.num_sst_files),
        disk_size_info(info.disk_size_info),
        has_complete_on_disk_size(info.has_on_disk_size) {
    raft_role_counts.emplace(info.raft_role, 1);
  }

  // Adds information about a single tablet peer to a table.
  void Aggregate(const TabletPeerInfo& other) {
    auto rc_iter = raft_role_counts.find(other.raft_role);
    if (rc_iter == raft_role_counts.end()) {
      raft_role_counts.emplace(other.raft_role, 1);
    } else {
      ++rc_iter->second;
    }

    num_sst_files += other.num_sst_files;
    disk_size_info += other.disk_size_info;
    has_complete_on_disk_size = has_complete_on_disk_size && other.has_on_disk_size;
  }
};

}  // anonymous namespace

namespace std {

template<>
struct less<TableIdentifier> {
  bool operator() (const TableIdentifier& lhs, const TableIdentifier& rhs) const {
    if (lhs.uuid == rhs.uuid) {
      return lhs.state < rhs.state;
    } else {
      return lhs.uuid < rhs.uuid;
    }
  }
};

}  //  namespace std

namespace yb {
namespace tserver {

namespace {

bool GetTabletID(const Webserver::WebRequest& req, string* id, std::stringstream *out) {
  if (!FindCopy(req.parsed_args, "id", id)) {
    // TODO: webserver should give a way to return a non-200 response code
    (*out) << "Tablet missing 'id' argument";
    return false;
  }
  return true;
}

tablet::TabletPeerPtr GetTabletPeer(TabletServer* tserver, const Webserver::WebRequest& req,
                                    const TabletId& tablet_id, std::stringstream *out) {
  auto result = tserver->tablet_manager()->LookupTablet(tablet_id);
  if (!result) {
    (*out) << "Tablet " << EscapeForHtmlToString(tablet_id) << " not found";
  }
  return result;
}

bool TabletReady(const std::shared_ptr<TabletPeer>& peer, const string& tablet_id,
                         std::stringstream* out) {
  auto state = peer->state();
  if (state == tablet::BOOTSTRAPPING) {
    (*out) << "Tablet " << EscapeForHtmlToString(tablet_id) << " is still bootstrapping";
    return false;
  } else if (state == tablet::NOT_STARTED) {
    (*out) << "Tablet " << EscapeForHtmlToString(tablet_id) << " has not yet started";
    return false;
  }
  return true;
}

// Returns true if the tablet_id was properly specified, the
// tablet is found, and is in a non-bootstrapping state.
tablet::TabletPeerPtr LoadTablet(TabletServer* tserver,
                                 const Webserver::WebRequest& req,
                                 string* tablet_id,
                                 std::stringstream* out) {
  if (!GetTabletID(req, tablet_id, out)) return nullptr;
  auto result = GetTabletPeer(tserver, req, *tablet_id, out);
  if (!result || !TabletReady(result, *tablet_id, out)) {
    return nullptr;
  }
  return result;
}

string CompactDuration(int64_t micros) {
  static constexpr std::array<std::pair<int64_t, const char*>, 4> kUnits = {{
      {24 * 60 * 60 * MonoTime::kMicrosecondsPerSecond, "d"},
      {60 * 60 * MonoTime::kMicrosecondsPerSecond, "h"},
      {60 * MonoTime::kMicrosecondsPerSecond, "m"},
      {MonoTime::kMicrosecondsPerSecond, "s"}}};
  for (const auto& [unit_micros, suffix] : kUnits) {
    if (micros >= unit_micros) {
      return Format("$0$1", micros / unit_micros, suffix);
    }
  }
  return Format("$0us", micros);
}

// "<5m: 3, <15m: 0, ..., >30d: 12", labelled from the band edges themselves so the page cannot
// drift from AgeBands.
string AgeBandsToHtml(const docdb::AgeBandCounts& counts) {
  constexpr auto kLastBand = docdb::AgeBands::kNumBands - 1;
  string result;
  for (size_t i = 0; i < counts.size(); ++i) {
    const auto label = i == kLastBand
        ? Format("&gt;$0", CompactDuration(docdb::AgeBands::kEdgesMicros[kLastBand - 1]))
        : Format("&lt;$0", CompactDuration(docdb::AgeBands::kEdgesMicros[i]));
    result += Format("$0$1: $2", i == 0 ? "" : ", ", label, counts[i]);
  }
  return result;
}

// "p50 / p95 / p99" of a length distribution. Each is the lower bound of the bucket the quantile
// falls in, so all three read low: within 12.5% of the true value below the overflow bucket, and
// unbounded inside it, which is the case rendered with a ">=".
string QuantilesToHtml(const docdb::ExponentialHistogram& hist) {
  if (hist.Empty()) {
    return "-";
  }
  const auto overflow_min =
      docdb::ExponentialHistogram::BucketLowerBound(docdb::ExponentialHistogram::kNumBuckets - 1);
  const auto quantile = [&hist, overflow_min](double q) {
    const auto value = hist.QuantileLowerBound(q);
    return value >= overflow_min ? Format("&ge;$0", value) : AsString(value);
  };
  return Format("$0 / $1 / $2", quantile(0.5), quantile(0.95), quantile(0.99));
}

// One live SST of the regular DB with what the collector left in its properties block.
struct SstFileStats {
  string name;
  int level = 0;
  uint64_t size_bytes = 0;
  std::optional<docdb::SstStats> stats;
  // Why stats is unset. Only a file whose properties were read but carry no collector version was
  // written without --docdb_enable_sst_stats_collector; a missing block and a parse failure are
  // other causes.
  Status unmeasured;
  bool written_without_collector = false;
};

// Reads every live file's properties block, so the cost grows with the file count. On demand only:
// the periodic path is SstStatsAggregator, which keeps the additive scalars and not these.
Result<std::vector<SstFileStats>> ReadSstFileStats(const tablet::TabletPtr& tablet) {
  // Held across both reads so that a truncate or a snapshot restore cannot replace regular_db_
  // between them. This flavor does not prevent RocksDB shutdown from starting, which can still
  // fail either read. The two reads each take their own Version, so a flush or compaction between
  // them can leave a listed input without properties and omit its output from the page.
  auto scoped_operation = tablet->CreateScopedRWOperationNotBlockingRocksDbShutdownStart();
  RETURN_NOT_OK(scoped_operation);
  auto* db = tablet->regular_db();
  SCHECK(db, IllegalState, "No regular DB to read SST statistics from");

  std::vector<rocksdb::LiveFileMetaData> live_files;
  db->GetLiveFilesMetaData(&live_files);
  rocksdb::TablePropertiesCollection properties;
  // kSkip: an unreadable properties block costs that one file's statistics, not the whole page.
  RETURN_NOT_OK(
      db->GetPropertiesOfAllTables(&properties, rocksdb::TablePropertiesErrorHandling::kSkip));

  std::vector<SstFileStats> files;
  files.reserve(live_files.size());
  for (const auto& live_file : live_files) {
    auto& file = files.emplace_back();
    file.name = live_file.Name();
    file.level = live_file.level;
    file.size_bytes = live_file.total_size;
    const auto it = properties.find(live_file.BaseFilePath());
    if (it == properties.end()) {
      file.unmeasured = STATUS(
          NotFound, "No properties read: the block was unreadable, or the file was compacted away "
                    "after the file list was taken");
      continue;
    }
    const auto& user_properties = it->second->user_collected_properties;
    file.written_without_collector =
        !user_properties.contains(std::string(docdb::SstStatsPropertyKeys::kCollectorVersion));
    auto parsed = docdb::SstStatsFromProperties(user_properties);
    if (parsed.ok()) {
      file.stats = std::move(*parsed);
    } else {
      file.unmeasured = std::move(parsed.status());
    }
  }
  return files;
}

// The per-tablet aggregate of what the SST statistics collector recorded in each file: the additive
// scalars and the age bands, but not the distributions, which /sst-stats reads per file instead.
// The aggregate keeps sums rather than anchors, so its bands stay as each file measured them when
// it was written (SstStatsAggregate) and are labelled that way; /sst-stats shows them as of now.
void DumpSstStats(const tablet::TabletPeerPtr& peer, std::stringstream* output) {
  *output << "<h2>SST Statistics</h2>\n";
  *output << Format(
      "<p><a href=\"/sst-stats?id=$0\">Per-file distributions and age bands</a></p>\n",
      UrlEncodeToString(peer->tablet_id()));
  auto tablet = peer->shared_tablet_maybe_null();
  // Held across the Get() below: a truncate or a snapshot restore concurrent with this request
  // replaces the tablet's aggregator.
  const auto sst_stats = tablet ? tablet->sst_stats() : nullptr;
  if (sst_stats == nullptr) {
    *output << "<p>Not collected (--docdb_enable_sst_stats_collector is not set).</p>\n";
    return;
  }

  const auto snapshot = sst_stats->Get();
  const auto& stats = snapshot.aggregate;
  const auto row = [output](const string& name, const string& value) {
    *output << Format("<tr><th>$0</th><td>$1</td></tr>\n", name, value);
  };

  *output << "<table class='table table-striped'>\n";
  *output << "<tr><th>Statistic</th><th>Value</th></tr>\n";
  if (snapshot.last_resync_micros == 0) {
    // Whatever the listener has reported since this tablet opened, over an unknown share of the
    // file set: the coverage counters below do not account for files nobody has looked at.
    row("Last full resync", "never -- covers only files written since this tablet opened");
  } else {
    row("Last full resync",
        Format("$0 ago", CompactDuration(GetCurrentTimeMicros() - snapshot.last_resync_micros)));
  }
  row("Files measured", Format("$0 of $1", stats.covered_files,
                               stats.covered_files + stats.uncovered_files));
  row("Raw bytes measured",
      Format("$0 ($1 known in unmeasured files)", stats.covered_raw_bytes,
             stats.uncovered_raw_bytes));
  if (stats.partial_files > 0) {
    row("Files with partial chain statistics", std::to_string(stats.partial_files));
  }
  if (stats.unsubtracted_files > 0) {
    row("Compacted-away files still counted", std::to_string(stats.unsubtracted_files));
  }
  row("Entries", Format("$0 ($1 known in unmeasured files)", stats.total_entries,
                        stats.uncovered_entries));
  row("Tombstone entries", std::to_string(stats.tombstone_entries));
  row("Packed row entries", std::to_string(stats.packed_row_entries));
  row("Meta entries", std::to_string(stats.meta_entries));
  row("Chain-tracked entries / bytes",
      Format("$0 / $1", stats.chain_entries, stats.chain_bytes));
  row("Subdoc keys / rows", Format("$0 / $1", stats.num_subdoc_keys, stats.num_rows));
  if (stats.partial_files == 0) {
    row("Shadowed / repackable / collapsible",
        Format("$0 / $1 / $2", stats.shadowed_entries(), stats.repackable_entries(),
               stats.collapsible_entries()));
  }
  row("Dead rows / their entries", Format("$0 / $1", stats.dead_rows, stats.dead_row_entries));
  row("Reclaimable entries / bytes",
      Format("$0 / $1", stats.reclaimable_entries, stats.reclaimable_bytes));
  row("Reclaimable entries by age when written", AgeBandsToHtml(stats.droppable_age_entries));
  row("Reclaimable bytes by age when written", AgeBandsToHtml(stats.droppable_age_bytes));
  *output << "</table>\n";
}

// The merged row of /sst-stats: every file's buckets added, maxima taken, age bands as of now.
void PrintSstStatsTotals(
    std::stringstream* output, HtmlPrintHelper& html_print_helper, const docdb::SstStats& merged,
    size_t measured_files, size_t partial_files, size_t num_files) {
  *output << "<h2>Tablet totals</h2>\n";
  auto totals = html_print_helper.CreateTablePrinter("sst_stats_totals", {"Statistic", "Value"});
  totals.AddRow("Files measured", Format("$0 of $1", measured_files, num_files));
  if (partial_files > 0) {
    // Chain tracking stopped at the first key it could not parse, so these files' chain and
    // stretch counts are truncated and everything derived from them reads low.
    totals.AddRow("Files with partial chain statistics", AsString(partial_files));
  }
  totals.AddRow("Row chain length, by rows", QuantilesToHtml(merged.row_chain_hist));
  totals.AddRow("Row chain length, by bytes", QuantilesToHtml(merged.row_chain_bytes_hist));
  totals.AddRow("Stretch length, by stretches", QuantilesToHtml(merged.stretch_hist));
  totals.AddRow("Stretch length, by entries", QuantilesToHtml(merged.stretch_entries_hist));
  totals.AddRow("Stretch length, by bytes", QuantilesToHtml(merged.stretch_bytes_hist));
  totals.AddRow("Longest row chain / stretch",
                Format("$0 / $1", merged.max_row_chain, merged.max_stretch));
  totals.AddRow("Reclaimable entries by age", AgeBandsToHtml(merged.droppable_age_entries));
  totals.AddRow("Reclaimable bytes by age", AgeBandsToHtml(merged.droppable_age_bytes));
  totals.Print();
}

// The collector's five distributions and its age bands, which live in each SST's properties block
// and nowhere else: the tablet aggregate keeps only the additive scalars and Prometheus carries no
// bucket vectors (properties_collector/README.md, "The tablet aggregate").
void HandleSstStatsPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream* output = &resp->output;
  *output << "<h1>SST Statistics for Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>\n";

  auto tablet = peer->shared_tablet_maybe_null();
  if (tablet == nullptr) {
    *output << "<p>Tablet is not running.</p>\n";
    return;
  }
  const auto files_result = ReadSstFileStats(tablet);
  if (!files_result.ok()) {
    *output << "<p>" << EscapeForHtmlToString(files_result.status().ToString()) << "</p>\n";
    return;
  }
  const auto& files = *files_result;
  if (files.empty()) {
    *output << "<p>The tablet has no live SST files.</p>\n";
    return;
  }

  // Merging buckets is exact, but each file contributes its own chains and stretches: a row
  // written across three files is three chains here, not one, and a run of reclaimable entries
  // split by a file boundary is two stretches. A split shortens the pieces but keeps their total
  // weight, so the byte- and entry-weighted distributions and the maxima are lower bounds; the
  // row- and stretch-counted distributions also gain a sample per piece, and can move either way.
  //
  // Each file's age bands are relative to its own anchor, so they are moved to now before being
  // added: a file flushed a month ago holds no garbage younger than a month.
  const auto now_micros = GetCurrentTimeMicros();
  docdb::SstStats merged;
  size_t measured_files = 0;
  size_t partial_files = 0;
  size_t files_without_collector = 0;
  for (const auto& file : files) {
    files_without_collector += file.written_without_collector ? 1 : 0;
    if (!file.stats) {
      continue;
    }
    const auto& stats = *file.stats;
    ++measured_files;
    partial_files += stats.chain_valid ? 0 : 1;
    merged.row_chain_hist.Merge(stats.row_chain_hist);
    merged.row_chain_bytes_hist.Merge(stats.row_chain_bytes_hist);
    merged.stretch_hist.Merge(stats.stretch_hist);
    merged.stretch_entries_hist.Merge(stats.stretch_entries_hist);
    merged.stretch_bytes_hist.Merge(stats.stretch_bytes_hist);
    merged.max_row_chain = std::max(merged.max_row_chain, stats.max_row_chain);
    merged.max_stretch = std::max(merged.max_stretch, stats.max_stretch);
    const auto elapsed_micros = now_micros - stats.anchor_micros;
    const auto entries_now = docdb::AgeBandsAfter(stats.droppable_age_entries, elapsed_micros);
    const auto bytes_now = docdb::AgeBandsAfter(stats.droppable_age_bytes, elapsed_micros);
    for (size_t band = 0; band != docdb::AgeBands::kNumBands; ++band) {
      merged.droppable_age_entries[band] += entries_now[band];
      merged.droppable_age_bytes[band] += bytes_now[band];
    }
  }

  if (measured_files == 0) {
    *output << "<p>No live SST file of this tablet carries collector statistics; the reason for "
               "each file is listed below.";
    if (files_without_collector > 0) {
      *output << " A file written while --docdb_enable_sst_stats_collector was unset carries "
                 "none, and the flag is unset by default.";
    }
    *output << "</p>\n";
  } else {
    *output << "<p>Read from each live SST's properties block on request, so this page costs one "
               "properties read per file. Every quantile is the lower bound of its bucket and so "
               "reads low, by up to 12.5% -- or without limit for a value shown as &ge;1048576, "
               "the overflow bucket. All five distributions bucket by <em>length</em> and differ "
               "only in what weighs each sample, so a byte-weighted quantile is still a length: a "
               "p95 of L means at least 5% of bytes sit in chains at least L long. The totals "
               "merge buckets exactly, but each file contributes its own chains and stretches, so "
               "a row written across several files counts once per file. Ages are as of now, each "
               "rounded down to the band that holds its youngest possible value.</p>\n";
  }

  HtmlPrintHelper html_print_helper(*output);

  if (measured_files > 0) {
    PrintSstStatsTotals(
        output, html_print_helper, merged, measured_files, partial_files, files.size());
  }

  *output << "<h2>Per file</h2>\n";
  auto per_file = html_print_helper.CreateTablePrinter(
      "sst_stats_files",
      {"File", "Level", "Size", "Entries", "Rows", "Reclaimable entries", "Reclaimable bytes",
       "Row chain length by rows", "Stretch length by entries", "Longest row chain",
       "Longest stretch", "Chain statistics"});
  for (const auto& file : files) {
    auto& row = per_file.AddRow();
    row.AddColumns(EscapeForHtmlToString(file.name), file.level, file.size_bytes);
    if (!file.stats) {
      row.AddColumns("-", "-", "-", "-", "-", "-", "-", "-",
                     EscapeForHtmlToString(file.unmeasured.ToString()));
      continue;
    }
    const auto& stats = *file.stats;
    row.AddColumns(
        stats.total_entries, stats.num_rows, stats.reclaimable_entries, stats.reclaimable_bytes,
        QuantilesToHtml(stats.row_chain_hist), QuantilesToHtml(stats.stretch_entries_hist),
        stats.max_row_chain, stats.max_stretch, stats.chain_valid ? "complete" : "partial");
  }
  per_file.Print();

  if (measured_files == 0) {
    return;
  }
  *output << "<h2>Per file, reclaimable by age</h2>\n";
  auto per_file_ages = html_print_helper.CreateTablePrinter(
      "sst_stats_file_ages", {"File", "Measured", "Entries by age", "Bytes by age"});
  for (const auto& file : files) {
    if (!file.stats) {
      continue;
    }
    const auto elapsed_micros = now_micros - file.stats->anchor_micros;
    per_file_ages.AddRow(
        EscapeForHtmlToString(file.name),
        Format("$0 ago", CompactDuration(std::max<int64_t>(elapsed_micros, 0))),
        AgeBandsToHtml(docdb::AgeBandsAfter(file.stats->droppable_age_entries, elapsed_micros)),
        AgeBandsToHtml(docdb::AgeBandsAfter(file.stats->droppable_age_bytes, elapsed_micros)));
  }
  per_file_ages.Print();
}

void HandleTabletPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  string table_name = peer->tablet_metadata()->table_name();

  *output << "<h1>Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>\n";

  // Output schema in tabular format.
  *output << "<h2>Schema</h2>\n";
  const SchemaPtr schema = peer->tablet_metadata()->schema();
  server::HtmlOutputSchemaTable(*schema, output);

  DumpSstStats(peer, output);

  *output << "<h2>Other Tablet Info Pages</h2>" << endl;

  // List of links to various tablet-specific info pages
  *output << "<ul>";

  std::initializer_list<std::array<const char*, 2>> entries = {
      {"tablet-consensus-status", "Consensus Status"},
      {"log-anchors", "Tablet Log Anchors"},
      {"transactions", "Transactions"},
      {"rocksdb", "RocksDB" },
      {"sst-stats", "SST Statistics"},
      {"waitqueue", "Wait Queue"},
      {"sharedlockmanager", "In-Memory Locks"},
      {"preparer", "Preparer"}};

  auto encoded_tablet_id = UrlEncodeToString(tablet_id);
  for (const auto& entry : entries) {
    *output << Format("<li><a href=\"/$0?id=$2\">$1</a></li>\n",
                      entry[0], entry[1], encoded_tablet_id);
  }

  // End list
  *output << "</ul>\n";
}

void HandleLogAnchorsPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  *output << "<h1>Log Anchors for Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>"
          << std::endl;

  string dump = peer->log_anchor_registry()->DumpAnchorInfo();
  *output << "<pre>" << EscapeForHtmlToString(dump) << "</pre>" << std::endl;
  std::string retain_op_id_details;
  auto result = peer->GetEarliestNeededLogIndex(&retain_op_id_details);
  *output << "<pre>";
  if (result.ok()) {
    *output << EscapeForHtmlToString(retain_op_id_details);
  } else {
    *output << EscapeForHtmlToString(result.status().ToString());
  }
  *output << "</pre>" << std::endl;
}

void HandleConsensusStatusPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  auto consensus_result = peer->GetConsensus();
  if (!consensus_result) {
    *output << "Tablet " << EscapeForHtmlToString(tablet_id) << " not running";
    return;
  }

  *output << "<h1>Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>\n";
  consensus_result.get()->DumpStatusHtml(*output);
}

void HandleTransactionsPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  auto tablet = peer->shared_tablet_maybe_null();
  if (!tablet) {
    *output << "Tablet " << EscapeForHtmlToString(tablet_id) << " not running";
    return;
  }

  *output << "<h1>Transactions for Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>"
          << std::endl;

  auto transaction_participant = tablet->transaction_participant();
  if (transaction_participant) {
    *output << "<pre>" << EscapeForHtmlToString(transaction_participant->DumpTransactions())
            << "</pre>" << std::endl;
    return;
  }

  auto transaction_coordinator = tablet->transaction_coordinator();
  if (transaction_coordinator) {
    *output << "<pre>" << EscapeForHtmlToString(transaction_coordinator->DumpTransactions())
            << "</pre>" << std::endl;
    return;
  }

  *output << "Tablet is non transactional";
}

void DumpRocksDBOptions(rocksdb::DB* db, std::stringstream* out) {
    std::vector<std::string> cf_names;
    std::vector<rocksdb::ColumnFamilyOptions> cf_options;
    db->GetColumnFamiliesOptions(&cf_names, &cf_options);

    auto env = rocksdb::NewMemEnv(db->GetEnv());
    const std::string tag_id = Uuid::Generate().ToHexString();
    *out << "<input type=\"checkbox\" id=\"" << tag_id << "\" class=\"yb-collapsible-cb\"/>"
         << "<label for=\"" << tag_id << "\"><h3>Options</h3></label>" << std::endl
         << "<pre>" << std::endl;

    std::string content;
    auto status = rocksdb::PersistRocksDBOptions(db->GetDBOptions(),
                                                 cf_names, cf_options, "opts", env,
                                                 rocksdb::IncludeHeader::kFalse,
                                                 rocksdb::IncludeFileVersion::kFalse);
    if (PREDICT_TRUE(status.ok())) {
      status = rocksdb::ReadFileToString(env, "opts", &content);
    }
    if (PREDICT_TRUE(status.ok())) {
      EscapeForHtml(content, out);
    } else {
      *out << "Failed to get options: " << EscapeForHtmlToString(status.ToString()) << std::endl;
    }
    *out << "</pre>" << std::endl;
    delete env;
}

void DumpRocksDB(const char* title, rocksdb::DB* db, std::stringstream* out) {
  if (db) {
    *out << "<h2>" << title << "</h2>" << std::endl;
    DumpRocksDBOptions(db, out);

    *out << "<h3>Files</h3>" << std::endl;
    auto files = db->GetLiveFilesMetaData();
    *out << "<pre>" << std::endl;
    for (const auto& file : files) {
      *out << EscapeForHtmlToString(file.ToString()) << std::endl;
    }
    *out << "</pre>" << std::endl;

    rocksdb::TablePropertiesCollection properties;
    auto status = db->GetPropertiesOfAllTables(&properties);
    if (status.ok()) {
      for (const auto& p : properties) {
        *out << "<h3>" << EscapeForHtmlToString(p.first) << " properties</h3>" << std::endl;
        *out << "<pre>" << EscapeForHtmlToString(p.second->ToString("\n")) << "</pre>" << std::endl;
      }
    } else {
      *out << "Failed to get properties: " << EscapeForHtmlToString(status.ToString()) << std::endl;
    }
  }
}

void HandleRocksDBPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  *output << "<h1>RocksDB for Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>" << std::endl;

  auto tablet_result = peer->shared_tablet();
  if (!tablet_result.ok()) {
    *output << EscapeForHtmlToString(tablet_result.status().ToString());
    return;
  }
  DumpRocksDB("Regular", (*tablet_result)->regular_db(), output);
  DumpRocksDB("Intents", (*tablet_result)->intents_db(), output);
}

void HandleWaitQueuePage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *out = &resp->output;
  *out << "<h1>Waiters for Tablet " << EscapeForHtmlToString(tablet_id) << "</h1>" << std::endl;

  auto tablet_result = peer->shared_tablet();
  if (!tablet_result.ok()) {
    *out << EscapeForHtmlToString(tablet_result.status().ToString());
    return;
  }
  auto* tp = (*tablet_result)->transaction_participant();
  docdb::WaitQueue* wq = nullptr;
  if (tp) {
    wq = tp->wait_queue();
  }
  if (wq) {
    wq->DumpStatusHtml(*out);
  } else {
    *out << "<h3>" << "No wait queue found" << "</h3>" << std::endl;
  }
}

void HandleInMemoryLocksPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *out = &resp->output;
  *out << "<h1>In-Memory Locks for Tablet "
       << EscapeForHtmlToString(tablet_id) << "</h1>" << std::endl;

  auto tablet_result = peer->shared_tablet();
  if (!tablet_result.ok()) {
    *out << EscapeForHtmlToString(tablet_result.status().ToString());
    return;
  }
  auto* shared_lock_manager = (*tablet_result)->shared_lock_manager();
  if (shared_lock_manager) {
    shared_lock_manager->DumpStatusHtml(*out);
  } else {
    *out << "<h3>" << "No shared lock manager found. This is unexpected." << "</h3>" << std::endl;
  }
}

void HandlePreparerPage(
    const std::string& tablet_id, const tablet::TabletPeerPtr& peer,
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *out = &resp->output;
  *out << "<h1>Prepare Info for Tablet "
       << EscapeForHtmlToString(tablet_id) << "</h1>" << std::endl;

  auto* preparer = DCHECK_NOTNULL(peer->DEBUG_GetPreparer());
  if (preparer) {
    preparer->DumpStatusHtml(*out);
  } else {
    *out << "<h3>" << "No preparer found. This is unexpected." << "</h3>" << std::endl;
  }
}

template<class F>
void RegisterTabletPathHandler(
    Webserver* web_server, TabletServer* tserver, const std::string& path, const F& f) {
  auto handler = [tserver, f](const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
    std::stringstream *output = &resp->output;
    string tablet_id;
    tablet::TabletPeerPtr peer = LoadTablet(tserver, req, &tablet_id, output);
    if (!peer) return;

    f(tablet_id, peer, req, resp);
  };
  web_server->RegisterPathHandler(path, "", handler, true /* styled */, false /* is_on_nav_bar */);
}

}  // namespace

TabletServerPathHandlers::~TabletServerPathHandlers() {
}

Status TabletServerPathHandlers::Register(Webserver* server) {
  server->RegisterPathHandler(
      "/tables", "Tables", std::bind(&TabletServerPathHandlers::HandleTablesPage, this, _1, _2),
      true /* styled */, true /* is_on_nav_bar */, "fa fa-table");
  server->RegisterPathHandler(
      "/tablets", "Tablets", std::bind(&TabletServerPathHandlers::HandleTabletsPage, this, _1, _2),
      true /* styled */, true /* is_on_nav_bar */, "fa fa-server");
  RegisterTabletPathHandler(server, tserver_, "/tablet", &HandleTabletPage);
  server->RegisterPathHandler(
      "/operations", "",
      std::bind(&TabletServerPathHandlers::HandleOperationsPage, this, _1, _2), true /* styled */,
      false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/remotebootstraps", "",
      std::bind(&TabletServerPathHandlers::HandleRemoteBootstrapsPage, this, _1, _2),
      true /* styled */,
      false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/TSLocalLockManager", "",
      std::bind(&TabletServerPathHandlers::HandleObjectLocksPage, this, _1, _2),
      true /* styled */,
      false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/cgroups", "",
      std::bind(&TabletServerPathHandlers::HandleCgroupsPage, this, _1, _2),
      true /* styled */,
      false /* is_on_nav_bar */);
  RegisterTabletPathHandler(
      server, tserver_, "/tablet-consensus-status", &HandleConsensusStatusPage);
  RegisterTabletPathHandler(server, tserver_, "/log-anchors", &HandleLogAnchorsPage);
  RegisterTabletPathHandler(server, tserver_, "/transactions", &HandleTransactionsPage);
  RegisterTabletPathHandler(server, tserver_, "/rocksdb", &HandleRocksDBPage);
  RegisterTabletPathHandler(server, tserver_, "/sst-stats", &HandleSstStatsPage);
  RegisterTabletPathHandler(server, tserver_, "/waitqueue", &HandleWaitQueuePage);
  RegisterTabletPathHandler(server, tserver_, "/sharedlockmanager", &HandleInMemoryLocksPage);
  RegisterTabletPathHandler(server, tserver_, "/preparer", &HandlePreparerPage);
  server->RegisterPathHandler(
      "/snapshots", "Snapshots",
      std::bind(&TabletServerPathHandlers::HandleSnapshotsPage, this, _1, _2), true /* styled */,
      true /* is_on_nav_bar */, "fa fa-camera");
  server->RegisterPathHandler(
      "/", "Dashboards",
      std::bind(&TabletServerPathHandlers::HandleDashboardsPage, this, _1, _2), true /* styled */,
      true /* is_on_nav_bar */, "fa fa-dashboard");
#ifndef NDEBUG
  server->RegisterPathHandler(
      "/intentsdb", "IntentsDB",
      std::bind(&TabletServerPathHandlers::HandleIntentsDBPage, this, _1, _2), true /* styled */,
      true /* is_on_nav_bar */, "fa fa-lock");
#endif
  server->RegisterPathHandler(
      "/maintenance-manager", "",
      std::bind(&TabletServerPathHandlers::HandleMaintenanceManagerPage, this, _1, _2),
      true /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/xcluster", "xCluster",
      std::bind(&TabletServerPathHandlers::HandleXClusterPage, this, _1, _2), true /* styled */,
      false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/cdc-table", "CDC table",
      std::bind(&TabletServerPathHandlers::HandleCdcTablePage, this, _1, _2), true /* styled */,
      false /* is_on_nav_bar */);

  // APIS.
  server->RegisterPathHandler(
      "/api/v1/health-check", "TServer Health Check",
      std::bind(&TabletServerPathHandlers::HandleHealthCheck, this, _1, _2),
      false /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/version", "YB Version Information",
      std::bind(&TabletServerPathHandlers::HandleVersionInfoDump, this, _1, _2),
      false /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/masters", "Master servers and their role (Leader/Follower)",
      std::bind(&TabletServerPathHandlers::HandleListMasterServers, this, _1, _2),
      false /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/tablets", "Tablets",
      std::bind(&TabletServerPathHandlers::HandleTabletsJSON, this, _1, _2),
      false /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/meta-cache", "MetaCache",
      std::bind(&TabletServerPathHandlers::HandleTabletMetaCacheJSON, this, _1, _2),
      false /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/encryption-key-report", "Encryption key sizes of on-disk files",
      std::bind(&TabletServerPathHandlers::HandleEncryptionKeyReportJSON, this, _1, _2),
      false /* styled */, false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/xcluster", "xcluster",
      std::bind(&TabletServerPathHandlers::HandleXClusterJSON, this, _1, _2), false /* styled */,
      false /* is_on_nav_bar */);
  server->RegisterPathHandler(
      "/api/v1/cdc-table", "cdc-table",
      std::bind(&TabletServerPathHandlers::HandleCdcTableJSON, this, _1, _2), false /* styled */,
      false /* is_on_nav_bar */);
  return Status::OK();
}

void TabletServerPathHandlers::HandleVersionInfoDump(const Webserver::WebRequest& req,
                                                    Webserver::WebResponse* resp) {
  // Get the version info.
  VersionInfoPB version_info;
  VersionInfo::GetVersionInfoPB(&version_info);

  std::stringstream *output = &resp->output;
  JsonWriter jw(output, JsonWriter::PRETTY);

  jw.Protobuf(version_info);
}

void TabletServerPathHandlers::HandleOperationsPage(const Webserver::WebRequest& req,
                                                    Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  bool as_text = ContainsKey(req.parsed_args, "raw");

  auto peers = tserver_->tablet_manager()->GetTabletPeers();

  string arg = FindWithDefault(req.parsed_args, "include_traces", "false");
  Operation::TraceType trace_type = ParseLeadingBoolValue(
      arg.c_str(), false) ? Operation::TRACE_TXNS : Operation::NO_TRACE_TXNS;

  if (!as_text) {
    *output << "<h1>Operations</h1>\n";
    *output << "<table class='table table-striped'>\n";
    *output << "   <tr><th>Tablet id</th><th>Op Id</th>"
      "<th>Operation Type</th><th>"
      "Total time in-flight</th><th>Description</th></tr>\n";
  }

  for (const std::shared_ptr<TabletPeer>& peer : peers) {
    vector<OperationStatusPB> inflight;

    auto tablet = peer->shared_tablet_maybe_null();
    if (tablet == nullptr) {
      continue;
    }

    peer->GetInFlightOperations(trace_type, &inflight);
    for (const auto& inflight_tx : inflight) {
      string total_time_str = Format("$0 us.", inflight_tx.running_for_micros());
      string description;
      if (trace_type == Operation::TRACE_TXNS) {
        description = Format("$0, Trace: $1",
                              inflight_tx.description(), inflight_tx.trace_buffer());
      } else {
        description = inflight_tx.description();
      }

      if (!as_text) {
        (*output) << Format(
          "<tr><th>$0</th><th>$1</th><th>$2</th><th>$3</th><th>$4</th></tr>\n",
          EscapeForHtmlToString(peer->tablet_id()),
          EscapeForHtmlToString(inflight_tx.op_id().ShortDebugString()),
          OperationType_Name(inflight_tx.operation_type()),
          total_time_str,
          EscapeForHtmlToString(description));
      } else {
        (*output) << "Tablet: " << peer->tablet_id() << endl;
        (*output) << "Op ID: " << inflight_tx.op_id().ShortDebugString() << endl;
        (*output) << "Type: " << OperationType_Name(inflight_tx.operation_type()) << endl;
        (*output) << "Running: " << total_time_str;
        (*output) << description << endl;
        (*output) << endl;
      }
    }
  }

  if (!as_text) {
    *output << "</table>\n";
  }
}

void TabletServerPathHandlers::HandleRemoteBootstrapsPage(const Webserver::WebRequest& req,
                                                          Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  auto rbs_service_ptr = tserver_->GetRemoteBootstrapService();
  if (!rbs_service_ptr) {
    *output << "<h2>Could not locate the Remote Bootstrap Service, "
            << "server might be shutting down...</h2>\n";
    return;
  }
  rbs_service_ptr->DumpStatusHtml(*output);
}

void TabletServerPathHandlers::HandleObjectLocksPage(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  auto ts_local_lock_manager = tserver_->ts_local_lock_manager();
  if (!ts_local_lock_manager) {
    *output << "<h2>Could not locate the TSLocalLockManager...</h2>\n";
    return;
  }
  ts_local_lock_manager->DumpLocksToHtml(*output);
}

void TabletServerPathHandlers::HandleCgroupsPage(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  *output << "<h2>Cgroups</h2>\n";
#ifdef __linux__
  auto cgroup_manager = tserver_->cgroup_manager();
  if (!cgroup_manager) {
    *output << "Cgroup management is not enabled.\n";
    return;
  }

  auto it = req.parsed_args.find("sample_interval_ms");
  // 1000ms is the maximum value for cfs_period_us, so we are guaranteed to sample at least one
  // full period for all cgroups.
  uint64_t sample_interval_ms = 1'000;
  if (it != req.parsed_args.end()) {
    auto result = CheckedStoull(it->second);
    if (!result.ok()) {
      *output << "Bad value for sample_interval_ms: ";
      EscapeForHtml(AsString(result.status()), output);
      *output << ".\n";
      return;
    }
    sample_interval_ms = *result;
  }

  cgroup_manager->DumpCgroupsToHtml(*output, sample_interval_ms);
#else
  *output << "Only available on Linux builds\n";
#endif
}

namespace {
string TabletLink(const string& id) {
  return Format("<a href=\"/tablet?id=$0\">$1</a>",
                UrlEncodeToString(id),
                EscapeForHtmlToString(id));
}

bool CompareByTabletId(const std::shared_ptr<TabletPeer>& a,
                       const std::shared_ptr<TabletPeer>& b) {
  return a->tablet_id() < b->tablet_id();
}

string GetOnDiskSizeInHtml(const yb::tablet::TabletOnDiskSizeInfo& info) {
  std::ostringstream disk_size_html;
  disk_size_html << "<ul>"
                 << "<li>" << "Total (may be stale): "
                 << (info.total_on_disk_size > 0 ?
                        HumanizeBytes(info.total_on_disk_size) : "N/A")
                 << "<ul>"
                 << "<li>" << "SST Files: "
                 << HumanizeBytes(info.sst_files_disk_size)
                 << "<li>" << "WAL Files: "
                 << HumanizeBytes(info.wal_files_disk_size)
                 << "<li>" << "Consensus Metadata: "
                 << HumanizeBytes(info.consensus_metadata_disk_size);
  if (info.vector_index_disk_size > 0) {
    disk_size_html << "<li>" << "Vector Indexes: "
                   << HumanizeBytes(info.vector_index_disk_size);
  }
  disk_size_html << "</ul>"
                 << "</ul>";
  return disk_size_html.str();
}

// Returns information about the tables stored on this tablet server.
std::map<TableIdentifier, TableInfo> GetTablesInfo(
    const vector<std::shared_ptr<TabletPeer>>& peers) {
  std::map<TableIdentifier, TableInfo> table_map;

  for (const auto& peer : peers) {
    TabletStatusPB status;
    peer->GetTabletStatusPB(&status);

    const auto tablet_data_state = status.tablet_data_state();
    if (tablet_data_state != TabletDataState::TABLET_DATA_COPYING &&
        tablet_data_state != TabletDataState::TABLET_DATA_READY &&
        tablet_data_state != TabletDataState::TABLET_DATA_SPLIT_COMPLETED) {
      continue;
    }

    auto consensus_result = peer->GetConsensus();
    auto raft_role = PeerRole::UNKNOWN_ROLE;
    if (consensus_result) {
      raft_role = consensus_result.get()->role();
    } else if (status.tablet_data_state() == TabletDataState::TABLET_DATA_COPYING) {
      raft_role = PeerRole::LEARNER;
    }

    auto identifer = TableIdentifier {
      .uuid = std::move(status.table_id()),
      .state = peer->HumanReadableState()
    };

    auto tablet = peer->shared_tablet_maybe_null();
    uint64_t num_sst_files = (tablet) ? tablet->GetCurrentVersionNumSSTFiles() : 0;
    bool is_hidden = status.is_hidden();

    auto info = TabletPeerInfo {
        .namespace_name = std::move(status.namespace_name()),
        .name = std::move(status.table_name()),
        .metric_attributes =
            peer->tablet_metadata()->primary_table_info()->CreateMetricAttributeMap(),
        .is_hidden = is_hidden,
        .num_sst_files = num_sst_files,
        .disk_size_info = yb::tablet::TabletOnDiskSizeInfo::FromPB(status),
        .has_on_disk_size = status.has_active_on_disk_size(),
        .raft_role = raft_role
    };

    auto table_iter = table_map.find(identifer);
    if (table_iter == table_map.end()) {
      table_map.emplace(identifer, TableInfo(std::move(info)));
    } else {
      table_iter->second.Aggregate(std::move(info));
    }
  }

  return table_map;
}

void PrintActiveTableMetricsList(
    const ActiveTableIdsForMetrics& active_tables,
    const std::map<TableIdentifier, TableInfo>& table_map,
    HtmlPrintHelper* html_print_helper, std::stringstream* output) {
  *output << "<h2>Active table metrics list</h2>\n"
          << "<p>Scrapes of /prometheus-metrics that pass version=v2 and "
          << "apply_table_IDs_filter=true export table-level metrics of YSQL user tables only "
          << "for the tables in this list. Server-level metrics still cover every table.</p>\n";

  auto summary_table = html_print_helper->CreateTablePrinter(
      "active_table_metrics",
      {"Filtering enabled", "Tables in list", "List version", "Last update"});
  std::string last_update = "Never";
  if (active_tables.last_update_time != 0) {
    const auto now = static_cast<uint64_t>(GetCurrentTimeMicros());
    last_update = Format(
        "$0 ($1 s ago)", active_tables.last_update_time,
        (now - std::min(now, active_tables.last_update_time)) / MonoTime::kMicrosecondsPerSecond);
  }
  summary_table.AddRow(
      FLAGS_enable_active_table_metrics_filtering ? "Yes" : "No",
      active_tables.table_ids ? std::to_string(active_tables.table_ids->size()) : "-",
      active_tables.table_ids ? std::to_string(active_tables.list_version) : "-", last_update);
  summary_table.Print();

  if (!active_tables.table_ids) {
    return;
  }
  // Tables hosted here are marked in the table above. The rest are listed so that an ID that does
  // not match any table, for example a colocated table sent instead of its parent, is visible.
  std::unordered_set<std::string> hosted_table_ids;
  for (const auto& [identifier, _] : table_map) {
    hosted_table_ids.insert(identifier.uuid);
  }
  std::vector<std::string> other_table_ids;
  for (const auto& table_id : *active_tables.table_ids) {
    if (!hosted_table_ids.contains(table_id)) {
      other_table_ids.push_back(table_id);
    }
  }
  std::sort(other_table_ids.begin(), other_table_ids.end());
  *output << "<details><summary>" << other_table_ids.size()
          << " table IDs in the list are not hosted on this tablet server</summary><ul>\n";
  for (const auto& table_id : other_table_ids) {
    *output << "<li>" << EscapeForHtmlToString(table_id) << "</li>\n";
  }
  *output << "</ul></details>\n";
}

}  // anonymous namespace

void TabletServerPathHandlers::HandleTablesPage(const Webserver::WebRequest& req,
                                                Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  HtmlPrintHelper html_print_helper(*output);
  auto peers = tserver_->tablet_manager()->GetTabletPeers();
  auto table_map = GetTablesInfo(peers);
  bool show_missing_size_footer = false;
  const auto active_tables = tserver_->GetActiveTableIdsForMetrics();
  // Whether a scrape that opts into active-table filtering exports the table's table-level metrics,
  // and why. table_always_allowlist is set per scrape, so it is noted below the table instead.
  auto TableMetricsExported = [&active_tables](
      const std::string& table_id, const MetricEntity::AttributeMap& attributes) -> std::string {
    if (!FLAGS_enable_active_table_metrics_filtering) {
      return "Yes (filtering disabled)";
    }
    switch (GetActiveTableListExemption(attributes)) {
      case ActiveTableListExemption::kNotYsqlTable:
        return "Yes (not a YSQL table)";
      case ActiveTableListExemption::kInternalTable:
        return "Yes (created by YugabyteDB)";
      case ActiveTableListExemption::kNone:
        break;
    }
    if (!active_tables.table_ids) {
      return "No (no list received)";
    }
    return active_tables.table_ids->contains(table_id) ? "Yes (in list)" : "No (not in list)";
  };

  auto html_table = html_print_helper.CreateTablePrinter(
      "table", {"Namespace", "Table name", "Table UUID", "State", "Num SST Files", "On-disk size",
                "Raft roles", "Table metrics exported**"});

  for (const auto& table_iter : table_map) {
    const auto& identifier = table_iter.first;
    const auto& info = table_iter.second;

    string tables_disk_size_html = GetOnDiskSizeInHtml(info.disk_size_info);
    if (!info.has_complete_on_disk_size) {
      tables_disk_size_html += "*";
      show_missing_size_footer = true;
    }

    std::stringstream role_counts_html;
    role_counts_html << "<ul>";
    for (const auto& rc_iter : info.raft_role_counts) {
      role_counts_html << "<li>" << PeerRole_Name(rc_iter.first)
                       << ": " << rc_iter.second << "</li>";
    }
    role_counts_html << "</ul>";

    auto& row = html_table.AddRow(
        EscapeForHtmlToString(info.namespace_name), EscapeForHtmlToString(info.name),
        EscapeForHtmlToString(identifier.uuid),
        Format("$0$1", identifier.state, (info.is_hidden ? " (HIDDEN)" : "")), info.num_sst_files);
    // The size cell is a multi-line list, which the page's sort script can only compare as text,
    // so pass the displayed total as a numeric sort key. While that estimate is still unset the
    // always-current active size stands in, so new tables sort by size too.
    const auto& size_info = info.disk_size_info;
    row.AddColumn(
        tables_disk_size_html,
        static_cast<size_t>(
            size_info.total_on_disk_size > 0 ? size_info.total_on_disk_size
                                             : size_info.active_on_disk_size));
    row.AddColumn(role_counts_html.str());
    row.AddColumn(TableMetricsExported(identifier.uuid, info.metric_attributes));
  }

  html_table.Print();

  if (show_missing_size_footer) {
    *output << "<p>* Some tablets did not provide disk size estimates,"
            << " and were not added to the displayed totals.</p>";
  }
  *output << "<p>** Whether /prometheus-metrics scrapes that pass version=v2 and "
          << "apply_table_IDs_filter=true export the table's table-level metrics. Metrics matching "
          << "a scrape's table_always_allowlist are exported for every table.</p>";

  PrintActiveTableMetricsList(active_tables, table_map, &html_print_helper, output);
}

void TabletServerPathHandlers::HandleTabletsPage(const Webserver::WebRequest& req,
                                                 Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  auto peers = tserver_->tablet_manager()->GetTabletPeers();
  std::sort(peers.begin(), peers.end(), &CompareByTabletId);

  *output << "<h1>Tablets</h1>\n";
  *output << "<table class='table table-striped'>\n";
  *output << "  <tr><th>Namespace</th><th>Table name</th><th>Table UUID</th><th>Tablet ID</th>"
             "<th>Partition</th>"
             "<th>State</th><th>Hidden</th><th>RaftConfig</th>"
             "<th>Last status</th><th>Num SST Files</th><th>On-disk "
             "size</th></tr>\n";
  for (const std::shared_ptr<TabletPeer>& peer : peers) {
    TabletStatusPB status;
    peer->GetTabletStatusPB(&status);
    string id = status.tablet_id();
    string namespace_name = status.namespace_name();
    string table_name = status.table_name();
    string table_id = status.table_id();
    string tablet_id_or_link;
    auto tablet = peer->shared_tablet_maybe_null();
    if (tablet != nullptr) {
      tablet_id_or_link = TabletLink(id);
    } else {
      tablet_id_or_link = EscapeForHtmlToString(id);
    }
    string tablets_disk_size_html = GetOnDiskSizeInHtml(
        yb::tablet::TabletOnDiskSizeInfo::FromPB(status)
    );

    auto tablet_metadata = peer->tablet_metadata();
    string partition = tablet_metadata->partition_schema()
                            ->PartitionDebugString(*peer->status_listener()->partition(),
                                                   *tablet_metadata->schema());

    uint64_t num_sst_files = (tablet) ? tablet->GetCurrentVersionNumSSTFiles() : 0;

    // TODO: would be nice to include some other stuff like memory usage
    auto consensus_result = peer->GetConsensus();
    (*output) << Format(
        // Namespace, Table name, UUID of table, tablet id, partition
        "<tr><td>$0</td><td>$1</td><td>$2</td><td>$3</td><td>$4</td>"
        // State, Hidden, consensus configuration, last status, num SST files, on-disk size
        "<td>$5</td><td>$6</td><td>$7</td><td>$8</td><td>$9</td><td>$10</td></tr>\n",
        EscapeForHtmlToString(namespace_name),              // $0
        EscapeForHtmlToString(table_name),                  // $1
        EscapeForHtmlToString(table_id),                    // $2
        tablet_id_or_link,                                  // $3
        EscapeForHtmlToString(partition),                   // $4
        EscapeForHtmlToString(peer->HumanReadableState()),  // $5
        status.is_hidden(),                                 // $6
        consensus_result ? ConsensusStatePBToHtml(
                               consensus_result.get()->ConsensusState(CONSENSUS_CONFIG_COMMITTED))
                         : "",                              // $7
        EscapeForHtmlToString(status.last_status()),        // $8
        num_sst_files,                                      // $9
        tablets_disk_size_html);                            // $10
  }
  *output << "</table>\n";
}

void TabletServerPathHandlers::HandleListMasterServers(const Webserver::WebRequest& req,
                                                       Webserver::WebResponse* resp) {
  // Get the version info.
  ListMasterServersRequestPB list_masters_req;
  ListMasterServersResponsePB list_masters_resp;

  const Status s = tserver_->ListMasterServers(&list_masters_req, &list_masters_resp);

  std::stringstream *output = &resp->output;
  JsonWriter jw(output, JsonWriter::PRETTY);
  jw.Protobuf(list_masters_resp);
}

namespace {

bool CompareByMemberType(const RaftPeerPB& a, const RaftPeerPB& b) {
  if (!a.has_member_type()) return false;
  if (!b.has_member_type()) return true;
  return a.member_type() < b.member_type();
}

}  // anonymous namespace

string TabletServerPathHandlers::ConsensusStatePBToHtml(const ConsensusStatePB& cstate) const {
  std::stringstream html;

  html << "<ul>\n";
  std::vector<RaftPeerPB> sorted_peers;
  sorted_peers.assign(cstate.config().peers().begin(), cstate.config().peers().end());
  std::sort(sorted_peers.begin(), sorted_peers.end(), &CompareByMemberType);
  for (const RaftPeerPB& peer : sorted_peers) {
    std::string peer_addr_or_uuid = !peer.last_known_private_addr().empty()
        ? peer.last_known_private_addr()[0].host()
        : peer.permanent_uuid();
    peer_addr_or_uuid = EscapeForHtmlToString(peer_addr_or_uuid);
    string role_name = PeerRole_Name(GetConsensusRole(peer.permanent_uuid(), cstate));
    string formatted = Format("$0: $1", role_name, peer_addr_or_uuid);
    // Make the local peer bold.
    if (peer.permanent_uuid() == tserver_->instance_pb().permanent_uuid()) {
      formatted = Format("<b>$0</b>", formatted);
    }

    html << Format(" <li>$0</li>\n", formatted);
  }
  html << "</ul>\n";
  return html.str();
}

void TabletServerPathHandlers::OutputConnectivity(std::ostream& output) {
  output << "<h4>Connectivity</h4>\n";
  output << "<table class='table table-striped'>\n";
  output << "  <tr><th>Type</th><th>UUID</th><th>Master State</th><th>Last seen</th>"
                 "<th>Endpoint</th><th>Ping</th></tr>\n";
  auto state = tserver_->ConnectivityState();
  std::ranges::sort(*state.mutable_entries(), [](const auto& lhs, const auto& rhs) {
    return std::tuple(!lhs.alive(), lhs.server_type(), lhs.uuid()) <
           std::tuple(!rhs.alive(), rhs.server_type(), rhs.uuid());
  });
  auto now = WallClock()->Now();
  for (const auto& entry : state.entries()) {
    output << Format(
        "<tr><td>$0</td><td>$1</td><td style=\"color: $2;\">$3</td><td>$4</td><td>$5</td>"
            "<td style=\"color: $6;\">$7</td></tr>\n",
        ServerType_Name(entry.server_type()),
        entry.uuid(),
        entry.alive() ? "green" : "red",
        entry.alive() ? "ALIVE" : "DEAD",
        now.ok() ? MonoDelta::FromMicroseconds(
                       now->time_point - entry.last_seen_us_since_epoch()).ToPrettyString()
                 : "<UNKNOWN>",
        HostPortFromPB(entry.endpoint()),
        entry.last_failure().empty() ? "black" : "red",
        entry.last_failure().empty()
          ? MonoDelta::FromMicroseconds(entry.ping_us()).ToPrettyString()
          : entry.last_failure());
  }
  output << "</table>\n";
}

void TabletServerPathHandlers::HandleDashboardsPage(const Webserver::WebRequest& req,
                                                    Webserver::WebResponse* resp) {
  std::ostream& output = resp->output;
  output << "<h3>Dashboards</h3>\n";
  output << "<table class='table table-striped'>\n";
  output << "  <tr><th>Dashboard</th><th>Description</th></tr>\n";
  output << GetDashboardLine(
      "operations", "Operations", "List of operations that are currently replicating.");
  output << GetDashboardLine(
      "remotebootstraps", "Remote Bootstraps Sessions being served",
      "List of remote bootstrap sessions this tablet server is currently serving.");
  output << GetDashboardLine("maintenance-manager", "Maintenance Manager",
                             "List of operations that are currently running and those "
                             "that are registered.");
  output << GetDashboardLine(
      "TSLocalLockManager", "Object locks held at the tserver local TSLocalLockManager",
      "Dump of all granted and awaiting object locks at the local TSLocalLockManager");
  output << "</table>\n";
  OutputConnectivity(output);
}

void TabletServerPathHandlers::HandleIntentsDBPage(const Webserver::WebRequest& req,
                                                   Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  if (!FLAGS_enable_intentsdb_page) {
    (*output) << "Intentsdb is disabled, please set the gflag enable_intentsdb_page to true "
                 "to show the content of intentsdb.";
    return;
  }

  TSTabletManager::TabletPtrs tablet_ptrs;
  std::vector<tablet::TabletPeerPtr> tablet_peers;

  auto it = req.parsed_args.find("tablet_id");
  if (it != req.parsed_args.end()) {
    auto tablet_id = it->second;
    auto tablet_peer = LookupTabletPeer(tserver_->tablet_peer_lookup(), tablet_id);
    if (!tablet_peer.ok()) {
      (*output) << Format("Unable to lookup tablet with ID {}", tablet_id);
      return;
    }
    auto tablet = tablet_peer.get().tablet;
    if (tablet == nullptr) {
      (*output) << Format("Unable to lookup tablet with ID {}", tablet_id);
      return;
    }
    tablet_ptrs.push_back(std::move(tablet));
  } else {
    tablet_peers = tserver_->tablet_manager()->GetTabletPeers(&tablet_ptrs);
  }

  std::vector<std::string> intents;
  for (const auto& tablet : tablet_ptrs) {
    auto res = tablet->ReadIntents(&intents);
    if (!res.ok()) {
      (*output) << "Got an error when reading intents";
      return;
    }
  }

  (*output) << Format("Intents size: $0<br>", intents.size()) << "\n";
  for (const auto& item : intents) {
    (*output) << Format("$0<br>", EscapeForHtmlToString(item));
  }
}

string TabletServerPathHandlers::GetDashboardLine(const std::string& link,
                                                  const std::string& text,
                                                  const std::string& desc) {
  return Format("  <tr><td><a href=\"$0\">$1</a></td><td>$2</td></tr>\n",
                EscapeForHtmlToString(link),
                EscapeForHtmlToString(text),
                EscapeForHtmlToString(desc));
}

void TabletServerPathHandlers::HandleMaintenanceManagerPage(const Webserver::WebRequest& req,
                                                            Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  MaintenanceManager* manager = tserver_->maintenance_manager();
  MaintenanceManagerStatusPB pb;
  manager->GetMaintenanceManagerStatusDump(&pb);
  if (ContainsKey(req.parsed_args, "raw")) {
    *output << pb.DebugString();
    return;
  }

  int ops_count = pb.registered_operations_size();

  *output << "<h1>Maintenance Manager state</h1>\n";
  *output << "<h3>Running operations</h3>\n";
  *output << "<table class='table table-striped'>\n";
  *output << "  <tr><th>Name</th><th>Instances running</th></tr>\n";
  for (int i = 0; i < ops_count; i++) {
    MaintenanceManagerStatusPB_MaintenanceOpPB op_pb = pb.registered_operations(i);
    if (op_pb.running() > 0) {
      *output <<  Format("<tr><td>$0</td><td>$1</td></tr>\n",
                         EscapeForHtmlToString(op_pb.name()),
                         op_pb.running());
    }
  }
  *output << "</table>\n";

  *output << "<h3>Recent completed operations</h3>\n";
  *output << "<table class='table table-striped'>\n";
  *output << "  <tr><th>Name</th><th>Duration</th><th>Time since op started</th></tr>\n";
  for (int i = 0; i < pb.completed_operations_size(); i++) {
    MaintenanceManagerStatusPB_CompletedOpPB op_pb = pb.completed_operations(i);
    *output <<  Format("<tr><td>$0</td><td>$1</td><td>$2</td></tr>\n",
                       EscapeForHtmlToString(op_pb.name()),
                       HumanReadableElapsedTime::ToShortString(
                           op_pb.duration_millis() / 1000.0),
                       HumanReadableElapsedTime::ToShortString(
                           op_pb.secs_since_start()));
  }
  *output << "</table>\n";

  *output << "<h3>Non-running operations</h3>\n";
  *output << "<table class='table table-striped'>\n";
  *output << "  <tr><th>Name</th><th>Runnable</th><th>RAM anchored</th>\n"
          << "       <th>Logs retained</th><th>Perf</th>\n"
          << "       <th>CDCSDK reset stale retention barrier</th></tr>\n";
  for (int i = 0; i < ops_count; i++) {
    MaintenanceManagerStatusPB_MaintenanceOpPB op_pb = pb.registered_operations(i);
    if (op_pb.running() == 0) {
      *output << Format(
          "<tr><td>$0</td><td>$1</td><td>$2</td><td>$3</td><td>$4</td><td>$5</td></tr>\n",
          EscapeForHtmlToString(op_pb.name()), op_pb.runnable() ? "true" : "false",
          HumanizeBytes(op_pb.ram_anchored_bytes()),
          HumanizeBytes(op_pb.logs_retained_bytes()), SimpleDtoa(op_pb.perf_improvement()),
          op_pb.cdcsdk_reset_stale_retention_barrier() ? "Yes" : "No");
    }
  }
  *output << "</table>\n";
}

namespace {

std::vector<xrepl::StreamTabletStats> GetXClusterOutboundStreamStats(TabletServer* const tserver) {
  auto cdc_service = tserver->GetCDCService();
  if (!cdc_service || !cdc_service->CDCEnabled()) {
    return {};
  }
  auto stream_tablet_stats = cdc_service->GetAllStreamTabletStats();
  if (stream_tablet_stats.empty()) {
    return {};
  }

  xrepl::StreamTabletStats agg_stats;
  agg_stats.stream_id_str = "[Aggregate]";

  std::sort(stream_tablet_stats.begin(), stream_tablet_stats.end());
  for (const auto& stat : stream_tablet_stats) {
    agg_stats += stat;
  }
  agg_stats /= stream_tablet_stats.size();
  stream_tablet_stats.emplace_back(std::move(agg_stats));

  return stream_tablet_stats;
}

std::vector<XClusterPollerStats> GetXClusterInboundStreamStats(TabletServer* const tserver) {
  auto* xcluster_consumer = tserver->GetXClusterConsumer();
  if (!xcluster_consumer) {
    return {};
  }

  auto pollers_stats = xcluster_consumer->GetPollerStats();
  if (pollers_stats.empty()) {
    return pollers_stats;
  }

  std::sort(pollers_stats.begin(), pollers_stats.end());
  XClusterPollerStats agg_stats("[Aggregate]");
  for (const auto& stat : pollers_stats) {
    agg_stats += stat;
  }
  agg_stats /= pollers_stats.size();
  pollers_stats.emplace_back(std::move(agg_stats));
  return pollers_stats;
}
}  // anonymous namespace

void TabletServerPathHandlers::HandleXClusterPage(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream& output = resp->output;
  HtmlPrintHelper html_print_helper(output);

  if (!FLAGS_enable_xcluster_stat_collection) {
    output << "<h3>xCluster stats collection is not enabled. Set enable_xcluster_stat_collection "
               "to enable it.</h3 >\n";
    return;
  }

  const auto xcluster_outbound_stream_stats = GetXClusterOutboundStreamStats(tserver_);
  const auto xcluster_inbound_stream_stats = GetXClusterInboundStreamStats(tserver_);
  if (xcluster_outbound_stream_stats.empty() && xcluster_inbound_stream_stats.empty()) {
    output << "<h3>xCluster replication is not enabled</h3 >\n";
    return;
  }

  output << "<h1>xCluster state</h1>\n";

  if (!xcluster_outbound_stream_stats.empty()) {
    auto group_fs = html_print_helper.CreateFieldset("xCluster outbound streams");

    auto xcluster_streams = html_print_helper.CreateTablePrinter(
        "xcluster_streams",
        {"Stream Id", "Produce Table Id", "Producer Tablet Id", "State", "Avg poll delay (ms)",
         "Throughput (KiBps)", "Data sent (MiB)", "Records sent", "Avg GetChanges latency (ms)",
         "WAL index sent", "WAL end index", "Last poll at", "Status"});

    for (const auto& stat : xcluster_outbound_stream_stats) {
      xcluster_streams
          .AddRow(
              stat.stream_id_str, stat.producer_table_id, stat.producer_tablet_id, stat.state,
              stat.avg_poll_delay_ms, FixedPoint(stat.avg_throughput_kbps, 3),
              FixedPoint(stat.mbs_sent, 3), stat.records_sent,
              stat.avg_get_changes_latency_ms, stat.sent_index, stat.latest_index,
              stat.last_poll_time.ToFormattedString(), stat.status)
          .SetColor(stat.status);
    }
    xcluster_streams.Print();
  }

  if (!xcluster_inbound_stream_stats.empty()) {
    auto group_fs = html_print_helper.CreateFieldset("xCluster inbound streams");
    auto xcluster_pollers = html_print_helper.CreateTablePrinter(
        "xcluster_pollers",
        {"ReplicationGroup Id", "Stream Id", "Consumer Table Id", "Consumer Tablet Id",
         "Producer Tablet Id", "State", "Avg poll delay (ms)", "Throughput (KiBps)",
         "Data received (MiB)", "Records received", "Avg GetChanges latency (ms)",
         "Avg apply latency (ms)", "WAL index received", "Last poll At", "Status"});

    for (const auto& stat : xcluster_inbound_stream_stats) {
      xcluster_pollers
          .AddRow(
              stat.replication_group_id, stat.stream_id_str, stat.consumer_table_id,
              stat.consumer_tablet_id, stat.producer_tablet_id, stat.state, stat.avg_poll_delay_ms,
              FixedPoint(stat.avg_throughput_kbps, 3),
              FixedPoint(stat.mbs_received, 3), stat.records_received,
              stat.avg_get_changes_latency_ms, stat.avg_apply_latency_ms, stat.received_index,
              stat.last_poll_time.ToFormattedString(), stat.status)
          .SetColor(stat.status);
    }
    xcluster_pollers.Print();
  }

  output << "\n<aside><h5>Note:</h5><p>This data is collected over the last few polls. Check "
            "metrics or logs for older and detailed information.</p></aside>";
}

void TabletServerPathHandlers::HandleXClusterJSON(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  if (!FLAGS_enable_xcluster_stat_collection) {
    return;
  }

  std::stringstream* output = &resp->output;
  const auto xcluster_outbound_stream_stats = GetXClusterOutboundStreamStats(tserver_);
  const auto xcluster_inbound_stream_stats = GetXClusterInboundStreamStats(tserver_);

  JsonWriter jw(output, JsonWriter::COMPACT);

  jw.StartObject();
  if (!xcluster_outbound_stream_stats.empty()) {
    jw.String("outbound_streams");
    jw.StartArray();

    for (const auto& stat : xcluster_outbound_stream_stats) {
      jw.StartObject();
      jw.String("stream_id");
      jw.String(stat.stream_id_str);
      jw.String("producer_table_id");
      jw.String(stat.producer_table_id);
      jw.String("producer_tablet_id");
      jw.String(stat.producer_tablet_id);
      jw.String("state");
      jw.String(stat.state);
      jw.String("avg_poll_delay_ms");
      jw.Uint64(stat.avg_poll_delay_ms);
      jw.String("avg_throughput_KiBps");
      jw.Double(stat.avg_throughput_kbps);
      jw.String("MiBs_sent");
      jw.Double(stat.mbs_sent);
      jw.String("records_sent");
      jw.Uint64(stat.records_sent);
      jw.String("avg_get_changes_latency_ms");
      jw.Uint64(stat.avg_get_changes_latency_ms);
      jw.String("wal_sent_index");
      jw.Int64(stat.sent_index);
      jw.String("wal_end_index");
      jw.Int64(stat.latest_index);
      jw.String("last_poll_time");
      jw.String(stat.last_poll_time.ToFormattedString());
      jw.String("status");
      jw.String(stat.status.ToString());
      jw.EndObject();
    }
    jw.EndArray();
  }

  if (!xcluster_inbound_stream_stats.empty()) {
    jw.String("inbound_streams");
    jw.StartArray();
    for (const auto& stat : xcluster_inbound_stream_stats) {
      jw.StartObject();
      jw.String("replication_group_id");
      jw.String(stat.replication_group_id.ToString());
      jw.String("stream_id");
      jw.String(stat.stream_id_str);
      jw.String("consumer_table_id");
      jw.String(stat.consumer_table_id);
      jw.String("consumer_tablet_id");
      jw.String(stat.consumer_tablet_id);
      jw.String("producer_tablet_id");
      jw.String(stat.producer_tablet_id);
      jw.String("state");
      jw.String(stat.state);
      jw.String("avg_poll_delay_ms");
      jw.Uint64(stat.avg_poll_delay_ms);
      jw.String("avg_throughput_KiBps");
      jw.Double(stat.avg_throughput_kbps);
      jw.String("MiBs_received");
      jw.Double(stat.mbs_received);
      jw.String("records_received");
      jw.Uint64(stat.records_received);
      jw.String("avg_get_changes_latency_ms");
      jw.Uint64(stat.avg_get_changes_latency_ms);
      jw.String("avg_apply_latency_ms");
      jw.Uint64(stat.avg_apply_latency_ms);
      jw.String("received_index");
      jw.Int64(stat.received_index);
      jw.String("last_poll_time");
      jw.String(stat.last_poll_time.ToFormattedString());
      jw.String("status");
      jw.String(stat.status.ToString());
      jw.EndObject();
    }
    jw.EndArray();
  }
  jw.EndObject();
}

namespace {

CdcTableStats GetCdcTableStats(TabletServer* const tserver) {
  auto* xcluster_consumer = tserver->GetXClusterConsumer();
  return xcluster_consumer ? xcluster_consumer->GetCdcTableStats() : CdcTableStats();
}

std::string HybridTimeToHumanReadableTime(HybridTime ht) {
  return Timestamp(ht.GetPhysicalValueMicros()).ToHumanReadableTime();
}

// The cells of a hybrid time on the page: its value, the time it stands for, and how far the
// clock of this tserver is past it. Empty for an invalid time.
struct HybridTimeCells {
  HybridTimeCells(HybridTime ht, HybridTime now) {
    if (ht.is_valid()) {
      value = std::to_string(ht.ToUint64());
      time = HybridTimeToHumanReadableTime(ht);
      lag_ms = std::to_string(now.PhysicalDiff(ht).ToMilliseconds());
    }
  }

  std::string value;
  std::string time;
  std::string lag_ms;
};

// Null for an invalid time.
void WriteHybridTimeJson(JsonWriter& jw, const char* name, HybridTime ht, HybridTime now) {
  jw.String(name);
  if (!ht.is_valid()) {
    jw.Null();
    return;
  }
  jw.StartObject();
  jw.String("hybrid_time");
  jw.Uint64(ht.ToUint64());
  jw.String("time");
  jw.String(HybridTimeToHumanReadableTime(ht));
  jw.String("lag_ms");
  jw.Int64(now.PhysicalDiff(ht).ToMilliseconds());
  jw.EndObject();
}

void WriteStringsJson(JsonWriter& jw, const char* name, const std::vector<std::string>& values) {
  jw.String(name);
  jw.StartArray();
  for (const auto& value : values) {
    jw.String(value);
  }
  jw.EndArray();
}

// Empty for a time that was never set.
std::string FormatMonoTime(MonoTime time) {
  return time ? time.ToFormattedString() : "";
}

}  // anonymous namespace

void TabletServerPathHandlers::HandleCdcTablePage(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream& output = resp->output;
  HtmlPrintHelper html_print_helper(output);

  const auto stats = GetCdcTableStats(tserver_);
  if (stats.streams.empty()) {
    output << "<h3>CDC table polling is not enabled</h3>\n";
    return;
  }
  const auto now = tserver_->Clock()->Now();

  output << "<h1>CDC table state</h1>\n";

  {
    auto group_fs = html_print_helper.CreateFieldset("Databases");
    auto cdc_table_streams = html_print_helper.CreateTablePrinter(
        "cdc_table_streams",
        {"Namespace Id", "Internal Stream Id", "CDC Table Id", "Registry version",
         "Polled tables", "Tables polled on this tserver", "CDC safe time (hybrid time)",
         "CDC safe time", "CDC safe time lag (ms)", "Catalog safe time (hybrid time)",
         "Catalog safe time", "Catalog safe time lag (ms)"});

    for (const auto& stream : stats.streams) {
      const HybridTimeCells cdc_safe_time(stream.cdc_safe_time, now);
      const HybridTimeCells catalog_safe_time(stream.catalog_safe_time, now);
      cdc_table_streams.AddRow(
          stream.namespace_id, stream.stream_id, stream.cdc_table_id, stats.registry_version,
          JoinStrings(stream.polled_table_ids, ", "),
          JoinStrings(stream.locally_polled_table_ids, ", "), cdc_safe_time.value,
          cdc_safe_time.time, cdc_safe_time.lag_ms, catalog_safe_time.value,
          catalog_safe_time.time, catalog_safe_time.lag_ms);
    }
    cdc_table_streams.Print();
  }

  {
    auto group_fs = html_print_helper.CreateFieldset("Pollers on this tserver");
    auto cdc_table_pollers = html_print_helper.CreateTablePrinter(
        "cdc_table_pollers",
        {"Namespace Id", "Internal Stream Id", "Tablet Id", "Tables", "Sys catalog", "State",
         "Last poll at", "Checkpoint", "Safe time (hybrid time)", "Safe time", "Lag (ms)",
         "Avg GetChanges latency (ms)", "Avg apply latency (ms)", "Records received",
         "Data received (MiB)", "Rows written", "Bytes written", "Poll failures",
         "Apply failures", "Last error", "Last error at", "Status"});

    for (const auto& stream : stats.streams) {
      for (const auto& stat : stream.pollers) {
        const auto& progress = stat.progress;
        const HybridTimeCells safe_time(progress.safe_time, now);
        cdc_table_pollers
            .AddRow(
                stream.namespace_id, stream.stream_id, stat.poll.producer_tablet_id,
                JoinStrings(stat.table_ids, ", "), stat.is_sys_catalog, stat.poll.state,
                FormatMonoTime(stat.poll.last_poll_time),
                progress.checkpoint.valid() ? progress.checkpoint.ToString() : "",
                safe_time.value, safe_time.time, safe_time.lag_ms,
                stat.poll.avg_get_changes_latency_ms, stat.poll.avg_apply_latency_ms,
                stat.poll.records_received, FixedPoint(stat.poll.mbs_received, 3),
                progress.rows_written, progress.bytes_written, progress.poll_failures,
                progress.apply_failures,
                progress.last_error.ok()
                    ? "" : EscapeForHtmlToString(progress.last_error.ToString()),
                FormatMonoTime(progress.last_error_time),
                EscapeForHtmlToString(stat.poll.status.ToString()))
            .SetColor(stat.poll.status);
      }
    }
    cdc_table_pollers.Print();
  }

  output << "\n<aside><h5>Note:</h5><p>The last poll time, the latencies, what was received and "
            "the status are of the last few polls, and are only collected with "
            "enable_xcluster_stat_collection. What was written, the failures and the last error "
            "are since the poller started, and the last error stays once the poller has "
            "recovered.</p></aside>";
}

void TabletServerPathHandlers::HandleCdcTableJSON(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  const auto stats = GetCdcTableStats(tserver_);
  const auto now = tserver_->Clock()->Now();

  JsonWriter jw(&resp->output, JsonWriter::COMPACT);
  jw.StartObject();
  jw.String("registry_version");
  jw.Uint64(stats.registry_version);
  jw.String("streams");
  jw.StartArray();
  for (const auto& stream : stats.streams) {
    jw.StartObject();
    jw.String("namespace_id");
    jw.String(stream.namespace_id);
    jw.String("stream_id");
    jw.String(stream.stream_id);
    jw.String("cdc_table_id");
    jw.String(stream.cdc_table_id);
    WriteStringsJson(jw, "polled_table_ids", stream.polled_table_ids);
    WriteStringsJson(jw, "locally_polled_table_ids", stream.locally_polled_table_ids);
    WriteHybridTimeJson(jw, "cdc_safe_time", stream.cdc_safe_time, now);
    WriteHybridTimeJson(jw, "catalog_safe_time", stream.catalog_safe_time, now);
    jw.String("pollers");
    jw.StartArray();
    for (const auto& stat : stream.pollers) {
      const auto& progress = stat.progress;
      jw.StartObject();
      jw.String("tablet_id");
      jw.String(stat.poll.producer_tablet_id);
      WriteStringsJson(jw, "table_ids", stat.table_ids);
      jw.String("is_sys_catalog");
      jw.Bool(stat.is_sys_catalog);
      jw.String("state");
      jw.String(stat.poll.state);
      jw.String("last_poll_time");
      jw.String(FormatMonoTime(stat.poll.last_poll_time));
      jw.String("checkpoint");
      if (progress.checkpoint.valid()) {
        jw.StartObject();
        jw.String("term");
        jw.Int64(progress.checkpoint.term);
        jw.String("index");
        jw.Int64(progress.checkpoint.index);
        jw.EndObject();
      } else {
        jw.Null();
      }
      WriteHybridTimeJson(jw, "safe_time", progress.safe_time, now);
      jw.String("avg_get_changes_latency_ms");
      jw.Uint64(stat.poll.avg_get_changes_latency_ms);
      jw.String("avg_apply_latency_ms");
      jw.Uint64(stat.poll.avg_apply_latency_ms);
      jw.String("records_received");
      jw.Uint64(stat.poll.records_received);
      jw.String("MiBs_received");
      jw.Double(stat.poll.mbs_received);
      jw.String("rows_written");
      jw.Uint64(progress.rows_written);
      jw.String("bytes_written");
      jw.Uint64(progress.bytes_written);
      jw.String("poll_failures");
      jw.Uint64(progress.poll_failures);
      jw.String("apply_failures");
      jw.Uint64(progress.apply_failures);
      jw.String("last_error");
      jw.String(progress.last_error.ok() ? "" : progress.last_error.ToString());
      jw.String("last_error_time");
      jw.String(FormatMonoTime(progress.last_error_time));
      jw.String("status");
      jw.String(stat.poll.status.ToString());
      jw.EndObject();
    }
    jw.EndArray();
    jw.EndObject();
  }
  jw.EndArray();
  jw.EndObject();
}

void TabletServerPathHandlers::HandleHealthCheck(const Webserver::WebRequest& req,
                                                 Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  JsonWriter jw(output, JsonWriter::COMPACT);
  auto tablet_peers = tserver_->tablet_manager()->GetTabletPeers();

  jw.StartObject();
  jw.String("failed_tablets");
  jw.StartArray();
  for (const auto& peer : tablet_peers) {
    if (peer->state() == tablet::FAILED) {
      jw.String(peer->tablet_id());
    }
  }
  jw.EndArray();
  jw.EndObject();
}

// Reads the header of every file under the tserver's data, WAL and metadata directories, so the
// cost grows with the number of files on the node. Meant for on-demand attestation, not scraping.
void TabletServerPathHandlers::HandleEncryptionKeyReportJSON(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream* output = &resp->output;
  JsonWriter jw(output, JsonWriter::PRETTY);
  auto* universe_key_manager = tserver_->GetUniverseKeyManager();
  if (!universe_key_manager) {
    jw.StartObject();
    jw.String("error");
    jw.String("Encryption at rest is not allowed on this tserver");
    jw.EndObject();
    return;
  }

  // Without the registry every encrypted file is undecodable, which would hide AES-128 files.
  if (auto enabled = universe_key_manager->IsEncryptionEnabled(); !enabled.ok()) {
    jw.StartObject();
    jw.String("error");
    jw.String(enabled.status().ToString());
    jw.EndObject();
    return;
  }

  auto* fs_manager = tserver_->fs_manager();
  std::set<std::string> roots;
  for (auto dirs : {fs_manager->GetDataRootDirs(), fs_manager->GetWalRootDirs(),
                    fs_manager->GetRaftGroupMetadataDirs(),
                    fs_manager->GetConsensusMetadataDirs()}) {
    roots.insert(dirs.begin(), dirs.end());
  }
  constexpr size_t kMaxListedPaths = 1000;
  const bool list_aes128_files = req.parsed_args.contains("list_aes128_files");
  auto header_manager = encryption::DefaultHeaderManager(universe_key_manager);
  auto report = encryption::CollectEncryptionKeyReport(
      std::vector<std::string>(roots.begin(), roots.end()), Env::Default(), header_manager.get(),
      universe_key_manager, list_aes128_files ? kMaxListedPaths : 0);
  if (!report.ok()) {
    jw.StartObject();
    jw.String("error");
    jw.String(report.status().ToString());
    jw.EndObject();
    return;
  }

  jw.StartObject();
  auto encryption_enabled = universe_key_manager->IsEncryptionEnabled();
  auto algorithm = universe_key_manager->GetEncryptionAlgorithm();
  if (encryption_enabled.ok() && *encryption_enabled && algorithm.ok()) {
    jw.String("encryption_algorithm_for_new_files");
    jw.String(encryption::EncryptionAlgorithmName(*algorithm));
    auto data_key_size = encryption::DataKeySize(*algorithm);
    if (data_key_size.ok()) {
      jw.String("data_key_bits_for_new_files");
      jw.Uint(*data_key_size * 8);
    }
  }
  auto latest = universe_key_manager->GetLatestUniverseParams();
  if (latest.ok()) {
    jw.String("latest_universe_key_id");
    jw.String(latest->version_id);
    jw.String("latest_universe_key_bits");
    jw.Uint(latest->params->key_size * 8);
  }
  jw.String("report");
  report->ToJson(&jw);
  jw.EndObject();
}

void TabletServerPathHandlers::HandleTabletsJSON(const Webserver::WebRequest& req,
                                                 Webserver::WebResponse* resp) {
  std::stringstream *output = &resp->output;
  JsonWriter jw(output, JsonWriter::COMPACT);

  auto peers = tserver_->tablet_manager()->GetTabletPeers();
  std::sort(peers.begin(), peers.end(), &CompareByTabletId);
  jw.StartObject();

  for (const std::shared_ptr<TabletPeer>& peer : peers) {
    TabletStatusPB status;
    peer->GetTabletStatusPB(&status);
    string id = status.tablet_id();
    string tablets_disk_size_html = GetOnDiskSizeInHtml(
        yb::tablet::TabletOnDiskSizeInfo::FromPB(status)
    );

    const auto& tablet_metadata = peer->tablet_metadata();
    string partition = tablet_metadata->partition_schema()
                            ->PartitionDebugString(*peer->status_listener()->partition(),
                                                   *tablet_metadata->schema());

    const auto& tablet = peer->shared_tablet_maybe_null();
    uint64_t num_sst_files = (tablet) ? tablet->GetCurrentVersionNumSSTFiles() : 0;

    // TODO: Would be nice to include some other stuff like memory usage.
    const auto& consensus = peer->GetConsensus();

    jw.String(id);
    jw.StartObject();
    jw.String("namespace");
    jw.String(status.namespace_name());
    jw.String("table_name");
    jw.String(status.table_name());
    jw.String("table_id");
    jw.String(status.table_id());
    jw.String("partition");
    jw.String(partition);
    jw.String("state");
    jw.String(peer->HumanReadableState());
    jw.String("hidden");
    jw.Bool(status.is_hidden());
    jw.String("num_sst_files");
    jw.Uint64(num_sst_files);
    jw.String("on_disk_size");

    jw.StartObject();
    const yb::tablet::TabletOnDiskSizeInfo& info = yb::tablet::TabletOnDiskSizeInfo::FromPB(status);
    jw.String("total_size");
    jw.String(HumanizeBytes(info.active_on_disk_size));
    jw.String("total_size_bytes");
    jw.Uint64(info.active_on_disk_size);
    jw.String("total_size_including_snapshots");
    jw.String(HumanizeBytes(info.total_on_disk_size));
    jw.String("total_size_including_snapshots_bytes");
    jw.Uint64(info.total_on_disk_size);
    jw.String("consensus_metadata_size");
    jw.String(HumanizeBytes(info.consensus_metadata_disk_size));
    jw.String("consensus_metadata_size_bytes");
    jw.Uint64(info.consensus_metadata_disk_size);
    jw.String("wal_files_size");
    jw.String(HumanizeBytes(info.wal_files_disk_size));
    jw.String("wal_files_size_bytes");
    jw.Uint64(info.wal_files_disk_size);
    jw.String("sst_files_size");
    jw.String(HumanizeBytes(info.sst_files_disk_size));
    jw.String("sst_files_size_bytes");
    jw.Uint64(info.sst_files_disk_size);
    jw.String("uncompressed_sst_files_size");
    jw.String(HumanizeBytes(info.uncompressed_sst_files_disk_size));
    jw.String("uncompressed_sst_files_size_bytes");
    jw.Uint64(info.uncompressed_sst_files_disk_size);
    jw.String("vector_index_size");
    jw.String(HumanizeBytes(info.vector_index_disk_size));
    jw.String("vector_index_size_bytes");
    jw.Uint64(info.vector_index_disk_size);
    jw.EndObject();

    jw.String("raft_config");
    jw.StartArray();
    if (consensus) {
        const ConsensusStatePB& cstate =
            consensus.get()->ConsensusState(CONSENSUS_CONFIG_COMMITTED);
        std::vector<RaftPeerPB> sorted_peers;
        sorted_peers.assign(cstate.config().peers().begin(), cstate.config().peers().end());
        std::sort(sorted_peers.begin(), sorted_peers.end(), &CompareByMemberType);
        for (const RaftPeerPB& peer : sorted_peers) {
          jw.StartObject();
          std::string peer_addr_or_uuid = !peer.last_known_private_addr().empty()
              ? peer.last_known_private_addr()[0].host()
              : peer.permanent_uuid();
          peer_addr_or_uuid = EscapeForHtmlToString(peer_addr_or_uuid);
          string role_name = PeerRole_Name(GetConsensusRole(peer.permanent_uuid(), cstate));
          jw.String(role_name);
          jw.String(peer_addr_or_uuid);
          jw.EndObject();
        }
    }
    jw.EndArray();
    jw.String("status");
    jw.String(status.last_status());
    jw.EndObject();
  }
  jw.EndObject();
}

void TabletServerPathHandlers::HandleTabletMetaCacheJSON(
    const Webserver::WebRequest& req, Webserver::WebResponse* resp) {
  std::stringstream* output = &resp->output;
  JsonWriter writer(output, JsonWriter::COMPACT);
  tserver_->WriteServerMetaCacheAsJson(&writer);
}

}  // namespace tserver
}  // namespace yb
