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

#include "yb/tools/yb-admin_client.h"
#include "yb/tools/yb-admin_util.h"

#include <algorithm>
#include <iomanip>
#include <iostream>
#include <limits>
#include <optional>
#include <ostream>
#include <sstream>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <boost/multi_index/composite_key.hpp>
#include <boost/multi_index/global_fun.hpp>
#include <boost/multi_index/ordered_index.hpp>
#include <boost/multi_index_container.hpp>
#include <boost/tti/has_member_function.hpp>
#include <google/protobuf/util/json_util.h>
#include <gtest/gtest.h>

#include "yb/cdc/cdc_service.h"
#include "yb/common/xcluster_util.h"
#include "yb/client/schema.h"
#include "yb/client/table.h"
#include "yb/client/table_creator.h"
#include "yb/client/table_alterer.h"
#include "yb/client/table_info.h"
#include "yb/client/xcluster_client.h"

#include "yb/common/colocated_util.h"
#include "yb/common/common_flags.h"
#include "yb/common/common_net.h"
#include "yb/common/entity_ids.h"
#include "yb/common/json_util.h"
#include "yb/common/ql_type.h"
#include "yb/common/ql_type_util.h"
#include "yb/common/redis_constants_common.h"
#include "yb/common/tablespace_parser.h"
#include "yb/common/transaction.h"
#include "yb/common/wire_protocol.h"

#include "yb/consensus/consensus.proxy.h"

#include "yb/gutil/strings/escaping.h"
#include "yb/gutil/strings/join.h"
#include "yb/gutil/strings/numbers.h"
#include "yb/gutil/strings/split.h"

#include "yb/master/catalog_entity_parser.h"
#include "yb/master/master_admin.proxy.h"
#include "yb/master/master_backup.proxy.h"
#include "yb/master/master_client.proxy.h"
#include "yb/master/master_cluster.proxy.h"
#include "yb/master/master_ddl.proxy.h"
#include "yb/master/master_defaults.h"
#include "yb/master/master_encryption.proxy.h"
#include "yb/master/master_error.h"
#include "yb/master/master_replication.proxy.h"
#include "yb/master/master_test.proxy.h"
#include "yb/master/master_types.pb.h"
#include "yb/master/master_util.h"
#include "yb/master/sys_catalog_constants.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/proxy.h"
#include "yb/rpc/secure.h"
#include "yb/rpc/secure_stream.h"

#include "yb/server/server_base.proxy.h"

#include "yb/tools/tools_utils.h"
#include "yb/tools/xcluster_verify.h"

#include "yb/tserver/tserver_admin.proxy.h"
#include "yb/tserver/tserver_service.proxy.h"

#include "yb/encryption/encryption_util.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/enums.h"
#include "yb/util/format.h"
#include "yb/util/is_operation_done_result.h"
#include "yb/util/net/net_util.h"
#include "yb/util/pb_util.h"
#include "yb/util/protobuf_util.h"
#include "yb/util/random_util.h"
#include "yb/util/slice.h"
#include "yb/util/status_format.h"
#include "yb/util/stol_utils.h"
#include "yb/util/string_case.h"
#include "yb/util/string_util.h"
#include "yb/util/timestamp.h"
#include "yb/util/tostring.h"
#include "yb/dockv/partition.h"
#include "yb/dockv/doc_key.h"
#include "yb/common/schema_pbutil.h"

DEFINE_NON_RUNTIME_bool(wait_if_no_leader_master, false,
            "When yb-admin connects to the cluster and no leader master is present, "
            "this flag determines if yb-admin should wait for the entire duration of timeout or"
            "in case a leader master appears in that duration or return error immediately.");

DEFINE_NON_RUNTIME_bool(disable_graceful_transition, false,
    "During a leader stepdown, disable graceful leadership transfer "
    "to an up to date peer");

DEFINE_NON_RUNTIME_uint32(read_time_wait_ms, kDumpTabletDataMaxReadTimeWaitMsDefault,
    "get_table_hash: how long each tablet may wait for safe time to reach read_ht before failing. "
    "0 fails immediately.");

DEFINE_test_flag(int32, metadata_file_format_version, 0,
    "Used in 'export_snapshot' metadata file format (0 means using latest format).");

DECLARE_bool(use_client_to_server_encryption);
DECLARE_int32(yb_client_admin_operation_timeout_sec);

// Maximum number of elements to dump on unexpected errors.
static constexpr int MAX_NUM_ELEMENTS_TO_SHOW_ON_ERROR = 10;

PB_ENUM_FORMATTERS(yb::PeerRole);
PB_ENUM_FORMATTERS(yb::AppStatusPB::ErrorCode);
PB_ENUM_FORMATTERS(yb::tablet::RaftGroupStatePB);
PB_ENUM_FORMATTERS(yb::master::SysSnapshotEntryPB::State);

namespace yb {
namespace tools {

using namespace std::literals;

using std::cout;
using std::endl;
using std::string;

using google::protobuf::RepeatedPtrField;
using google::protobuf::util::MessageToJsonString;

using client::YBClientBuilder;
using client::YBTableName;
using rpc::RpcController;
using pb_util::ParseFromSlice;
using tserver::TabletServerAdminServiceProxy;
using tserver::TabletServerServiceProxy;

using consensus::ConsensusServiceProxy;
using consensus::LeaderStepDownRequestPB;
using consensus::LeaderStepDownResponsePB;
using consensus::RaftPeerPB;
using consensus::RunLeaderElectionRequestPB;
using consensus::RunLeaderElectionResponsePB;

using master::AbortSnapshotRestoreRequestPB;
using master::AbortSnapshotRestoreResponsePB;
using master::BackupRowEntryPB;
using master::CreateSnapshotRequestPB;
using master::CreateSnapshotResponsePB;
using master::DeleteSnapshotRequestPB;
using master::DeleteSnapshotResponsePB;
using master::IdPairPB;
using master::ImportSnapshotMetaRequestPB;
using master::ImportSnapshotMetaResponsePB;
using master::ImportSnapshotMetaResponsePB_TableMetaPB;
using master::ListMastersRequestPB;
using master::ListMastersResponsePB;
using master::ListSnapshotRestorationsResponsePB;
using master::ListSnapshotsRequestPB;
using master::ListSnapshotsResponsePB;
using master::ListTablesRequestPB;
using master::ListTablesResponsePB;
using master::ListTabletServersRequestPB;
using master::ListTabletServersResponsePB;
using master::RestoreSnapshotRequestPB;
using master::RestoreSnapshotResponsePB;
using master::SnapshotInfoPB;
using master::SysNamespaceEntryPB;
using master::SysRowEntry;
using master::SysRowEntryType;
using master::SysSnapshotEntryPB;
using master::SysTablesEntryPB;
using master::SysTabletsEntryPB;
using master::SysUDTypeEntryPB;
using master::TabletLocationsPB;
using master::TSInfoPB;

namespace {

static constexpr const char* kRpcHostPortHeading = "RPC Host/Port";
static constexpr const char* kBroadcastHeading = "Broadcast Host/Port";
static constexpr const char* kTableIDPrefix = "tableid";

string FormatFirstHostPort(
    const RepeatedPtrField<HostPortPB>& rpc_addresses) {
  if (rpc_addresses.empty()) {
    return "N/A";
  } else {
    return HostPortPBToString(rpc_addresses.Get(0));
  }
}

string FormatDouble(double d, int precision = 2) {
  std::ostringstream op_stream;
  op_stream << std::fixed << std::setprecision(precision);
  op_stream << d;
  return op_stream.str();
}

const int kPartitionRangeColWidth = 56;
const int kHostPortColWidth = 20;
const int kTableNameColWidth = 48;
const int kNumCharactersInUuid = 32;
const int kLongColWidth = 15;
const int kSmallColWidth = 8;
const int kSleepTimeSec = 1;
const int kNumberOfTryouts = 30;

BOOST_TTI_HAS_MEMBER_FUNCTION(has_error)
template<typename T>
constexpr bool HasMemberFunctionHasError = has_member_function_has_error<const T, bool>::value;

template<class Response>
Result<Response> ResponseResult(Response&& response,
    typename std::enable_if<HasMemberFunctionHasError<Response>, void*>::type = nullptr) {
  // Response has has_error method, use status from it
  if(response.has_error()) {
    return StatusFromPB(response.error().status());
  }
  return std::move(response);
}

template<class Response>
Result<Response> ResponseResult(Response&& response,
    typename std::enable_if<!HasMemberFunctionHasError<Response>, void*>::type = nullptr) {
  // Response has no has_error method, nothing to check
  return std::move(response);
}

Result<TypedNamespaceName> ResolveNamespaceName(
    const Slice& prefix,
    const Slice& name,
    const YQLDatabase default_if_no_prefix = YQL_DATABASE_CQL) {
  auto db_type = YQL_DATABASE_UNKNOWN;
  if (!prefix.empty()) {
    static const std::array<std::pair<const char*, YQLDatabase>, 3> type_prefixes{
        std::make_pair(kDBTypePrefixCql, YQL_DATABASE_CQL),
        std::make_pair(kDBTypePrefixYsql, YQL_DATABASE_PGSQL),
        std::make_pair(kDBTypePrefixRedis, YQL_DATABASE_REDIS)};
    for (const auto& p : type_prefixes) {
      if (prefix == p.first) {
        db_type = p.second;
        break;
      }
    }

    if (db_type == YQL_DATABASE_UNKNOWN) {
      return STATUS_FORMAT(InvalidArgument, "Invalid db type name '$0'", prefix);
    }
  } else {
    db_type = (name == common::kRedisKeyspaceName ? YQL_DATABASE_REDIS : default_if_no_prefix);
  }
  return TypedNamespaceName{.db_type = db_type, .name = name.cdata()};
}

Slice GetTableIdAsSlice(const YBTableName& table_name) {
  return table_name.table_id();
}

Slice GetNamespaceIdAsSlice(const YBTableName& table_name) {
  return table_name.namespace_id();
}

Slice GetTableNameAsSlice(const YBTableName& table_name) {
  return table_name.table_name();
}

std::string FullNamespaceName(const master::NamespaceIdentifierPB& ns) {
  return Format("$0.$1", DatabasePrefix(ns.database_type()), ns.name());
}

struct NamespaceKey {
  explicit NamespaceKey(const master::NamespaceIdentifierPB& ns)
      : db_type(ns.database_type()), name(ns.name()) {
  }

  NamespaceKey(YQLDatabase d, const Slice& n)
      : db_type(d), name(n) {
  }

  YQLDatabase db_type;
  Slice name;
};

struct NamespaceComparator {
  using is_transparent = void;

  bool operator()(const master::NamespaceIdentifierPB& lhs,
                  const master::NamespaceIdentifierPB& rhs) const {
    return (*this)(NamespaceKey(lhs), NamespaceKey(rhs));
  }

  bool operator()(const master::NamespaceIdentifierPB& lhs, const NamespaceKey& rhs) const {
    return (*this)(NamespaceKey(lhs), rhs);
  }

  bool operator()(const NamespaceKey& lhs, const master::NamespaceIdentifierPB& rhs) const {
    return (*this)(lhs, NamespaceKey(rhs));
  }

  bool operator()(const NamespaceKey& lhs, const NamespaceKey& rhs) const {
    return lhs.db_type < rhs.db_type ||
           (lhs.db_type == rhs.db_type && lhs.name.compare(rhs.name) < 0);
  }
};

struct DotStringParts {
  Slice prefix;
  Slice value;
};

DotStringParts SplitByDot(const std::string& str) {
  const size_t dot_pos = str.find('.');
  DotStringParts result{.prefix = Slice(), .value = str};
  if (dot_pos != string::npos) {
    result.prefix = Slice(str.data(), dot_pos);
    result.value.remove_prefix(dot_pos + 1);
  }
  return result;
}

template <class Allocator>
Result<rapidjson::Value> SnapshotScheduleInfoToJson(
    const master::SnapshotScheduleInfoPB& schedule, Allocator* allocator) {
  rapidjson::Value json_schedule(rapidjson::kObjectType);
  AddStringField(
      "id", VERIFY_RESULT(FullyDecodeSnapshotScheduleId(schedule.id())).ToString(), &json_schedule,
      allocator);

  const auto& filter = schedule.options().filter();
  string filter_output;
  // The user input should only have 1 entry, at namespace level.
  if (filter.tables().tables_size() == 1) {
    const auto& table_id = filter.tables().tables(0);
    if (table_id.has_namespace_()) {
      string database_type;
      if (table_id.namespace_().database_type() == YQL_DATABASE_PGSQL) {
        database_type = "ysql";
      } else if (table_id.namespace_().database_type() == YQL_DATABASE_CQL) {
        database_type = "ycql";
      }
      if (!database_type.empty()) {
        filter_output = Format("$0.$1", database_type, table_id.namespace_().name());
      }
    }
  }
  // If the user input was non standard, just display the whole debug PB.
  if (filter_output.empty()) {
    filter_output = filter.ShortDebugString();
    DCHECK(false) << "Non standard filter " << filter_output;
  }
  rapidjson::Value options(rapidjson::kObjectType);
  AddStringField("filter", filter_output, &options, allocator);
  auto interval_min = schedule.options().interval_sec() / MonoTime::kSecondsPerMinute;
  AddStringField("interval", Format("$0 min", interval_min), &options, allocator);
  auto retention_min = schedule.options().retention_duration_sec() / MonoTime::kSecondsPerMinute;
  AddStringField("retention", Format("$0 min", retention_min), &options, allocator);
  auto delete_time = HybridTime::FromPB(schedule.options().delete_time());
  if (delete_time) {
    AddStringField("delete_time", HybridTimeToString(delete_time), &options, allocator);
  }

  json_schedule.AddMember("options", options, *allocator);
  rapidjson::Value json_snapshots(rapidjson::kArrayType);
  for (const auto& snapshot : schedule.snapshots()) {
    rapidjson::Value json_snapshot(rapidjson::kObjectType);
    AddStringField(
        "id", VERIFY_RESULT(FullyDecodeTxnSnapshotId(snapshot.id())).ToString(), &json_snapshot,
        allocator);
    auto snapshot_ht = HybridTime::FromPB(snapshot.entry().snapshot_hybrid_time());
    AddStringField("snapshot_time", HybridTimeToString(snapshot_ht), &json_snapshot, allocator);
    auto previous_snapshot_ht =
        HybridTime::FromPB(snapshot.entry().previous_snapshot_hybrid_time());
    if (previous_snapshot_ht) {
      AddStringField(
          "previous_snapshot_time", HybridTimeToString(previous_snapshot_ht), &json_snapshot,
          allocator);
    }
    json_snapshots.PushBack(json_snapshot, *allocator);
  }
  json_schedule.AddMember("snapshots", json_snapshots, *allocator);
  return json_schedule;
}

}  // anonymous namespace

class TableNameResolver::Impl {
 public:
  struct TableIdTag;
  struct TableNameTag;

  Impl(
      TableNameResolver::Values* values,
      std::vector<YBTableName>&& tables,
      std::vector<master::NamespaceIdentifierPB>&& namespaces)
      : current_namespace_(nullptr), values_(values) {
    std::move(tables.begin(), tables.end(), std::inserter(tables_, tables_.end()));
    std::move(namespaces.begin(), namespaces.end(), std::inserter(namespaces_, namespaces_.end()));
  }

  Result<bool> Feed(const std::string& str) {
    const auto result = FeedImpl(str);
    if (!result.ok()) {
      current_namespace_ = nullptr;
    }
    return result;
  }

  const master::NamespaceIdentifierPB* last_namespace() const { return current_namespace_; }

 private:
  Result<bool> FeedImpl(const std::string& str) {
    auto parts = SplitByDot(str);
    if (parts.prefix == kTableIDPrefix) {
      RETURN_NOT_OK(ProcessTableId(parts.value));
      return true;
    } else {
      if (!current_namespace_) {
        RETURN_NOT_OK(ProcessNamespace(parts.prefix, parts.value));
      } else {
        if (parts.prefix.empty()) {
          RETURN_NOT_OK(ProcessTableName(parts.value));
          return true;
        }
        return STATUS(InvalidArgument, "Wrong table name " + str);
      }
    }
    return false;
  }

  Status ProcessNamespace(const Slice& prefix, const Slice& value) {
    DCHECK(!current_namespace_);
    const auto ns = VERIFY_RESULT(ResolveNamespaceName(prefix, value));
    const auto i = namespaces_.find(NamespaceKey(ns.db_type, ns.name));
    if (i != namespaces_.end()) {
      current_namespace_ = &*i;
      return Status::OK();
    }
    return STATUS_FORMAT(
        InvalidArgument, "Namespace '$0' of type '$1' not found",
        ns.name, DatabasePrefix(ns.db_type));
  }

  Status ProcessTableId(const Slice& table_id) {
    const auto& idx = tables_.get<TableIdTag>();
    const auto i = idx.find(table_id);
    if (i == idx.end()) {
      return STATUS_FORMAT(InvalidArgument, "Table with id '$0' not found", table_id);
    }
    if (current_namespace_ && current_namespace_->id() != i->namespace_id()) {
      return STATUS_FORMAT(
          InvalidArgument, "Table with id '$0' belongs to different namespace '$1'",
          table_id, FullNamespaceName(*current_namespace_));
    }
    AppendTable(*i);
    return Status::OK();
  }

  Status ProcessTableName(const Slice& table_name) {
    DCHECK(current_namespace_);
    const auto& idx = tables_.get<TableNameTag>();
    const auto key = boost::make_tuple(Slice(current_namespace_->id()), table_name);
    // For some reason idx.equal_range(key) failed to compile.
    const auto range = std::make_pair(idx.lower_bound(key), idx.upper_bound(key));
    switch (std::distance(range.first, range.second)) {
      case 0:
        return STATUS_FORMAT(
            InvalidArgument, "Table with name '$0' not found in namespace '$1'",
            table_name, FullNamespaceName(*current_namespace_));
      case 1:
        AppendTable(*range.first);
        return Status::OK();
      default:
        return STATUS_FORMAT(
            InvalidArgument,
            "Namespace '$0' has multiple tables named '$1', specify table id instead",
            FullNamespaceName(*current_namespace_), table_name);
    }
  }

  void AppendTable(const YBTableName& table) {
    current_namespace_ = nullptr;
    values_->push_back(table);
  }

  using TableContainer = boost::multi_index_container<YBTableName,
      boost::multi_index::indexed_by<
          boost::multi_index::ordered_unique<
              boost::multi_index::tag<TableIdTag>,
              boost::multi_index::global_fun<const YBTableName&, Slice, &GetTableIdAsSlice>,
              Slice::Comparator
          >,
          boost::multi_index::ordered_non_unique<
              boost::multi_index::tag<TableNameTag>,
              boost::multi_index::composite_key<
                  YBTableName,
                  boost::multi_index::global_fun<const YBTableName&, Slice, &GetNamespaceIdAsSlice>,
                  boost::multi_index::global_fun<const YBTableName&, Slice, &GetTableNameAsSlice>
              >,
              boost::multi_index::composite_key_compare<
                  Slice::Comparator,
                  Slice::Comparator
              >
          >
      >
  >;

  TableContainer tables_;
  std::set<master::NamespaceIdentifierPB, NamespaceComparator> namespaces_;
  const master::NamespaceIdentifierPB* current_namespace_;
  TableNameResolver::Values* values_;
};

TableNameResolver::TableNameResolver(
    std::vector<client::YBTableName>* container,
    std::vector<client::YBTableName>&& tables,
    std::vector<master::NamespaceIdentifierPB>&& namespaces)
    : impl_(new Impl(container, std::move(tables), std::move(namespaces))) {}

TableNameResolver::TableNameResolver(TableNameResolver&&) = default;

TableNameResolver::~TableNameResolver() = default;

Result<bool> TableNameResolver::Feed(const std::string& value) {
  return impl_->Feed(value);
}

const master::NamespaceIdentifierPB* TableNameResolver::last_namespace() const {
  return impl_->last_namespace();
}

ClusterAdminClient::ClusterAdminClient(string addrs, MonoDelta timeout)
    : master_addr_list_(std::move(addrs)),
      timeout_(timeout),
      initted_(false) {}

ClusterAdminClient::ClusterAdminClient(string addrs, MonoDelta timeout, string certs_dir)
    : master_addr_list_(std::move(addrs)),
      timeout_(timeout),
      certs_dir_(std::move(certs_dir)),
      initted_(false) {}

ClusterAdminClient::ClusterAdminClient(const HostPort& init_master_addr, MonoDelta timeout)
    : init_master_addr_(init_master_addr),
      timeout_(timeout),
      initted_(false) {}

ClusterAdminClient::~ClusterAdminClient() {
  if (messenger_) {
    messenger_->Shutdown();
  }
}

Status ClusterAdminClient::DiscoverAllMasters(
    const HostPort& init_master_addr,
    std::string* all_master_addrs) {

  master::MasterClusterProxy proxy(proxy_cache_.get(), init_master_addr);

  VLOG(0) << "Initializing master leader list from single master at "
          << init_master_addr.ToString();
  const auto list_resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::ListMasters, proxy, ListMastersRequestPB()));
  if (list_resp.masters().empty()) {
    return  STATUS(NotFound, "no masters found");
  }

  std::vector<std::string> addrs;
  for (const auto& master : list_resp.masters()) {
    if (!master.has_registration()) {
      LOG(WARNING) << master.instance_id().permanent_uuid() << " has no registration.";
      continue;
    }

    if (master.registration().broadcast_addresses_size() > 0) {
      addrs.push_back(FormatFirstHostPort(master.registration().broadcast_addresses()));
    } else if (master.registration().private_rpc_addresses_size() > 0) {
      addrs.push_back(FormatFirstHostPort(master.registration().private_rpc_addresses()));
    } else {
      LOG(WARNING) << master.instance_id().permanent_uuid() << " has no rpc/broadcast address.";
      continue;
    }
  }

  if (addrs.empty()) {
    return STATUS(NotFound, "no masters found");
  }

  JoinStrings(addrs, ",", all_master_addrs);
  VLOG(0) << "Discovered full master list: " << *all_master_addrs;
  return Status::OK();
}

Result<std::vector<HostPort>> ClusterAdminClient::HostPortsOfAllMasters() {
  if (init_master_addr_.host().empty()) {
    // if init_master_addr_ is not set, we need to re-discover all master addresses
    auto first_addrs =
        VERIFY_RESULT(HostPort::ParseStrings(master_addr_list_, master::kMasterDefaultPort));
    SCHECK(!first_addrs.empty(), InvalidArgument, "No master address set in the client");
    std::string all_master_addrs;
    RETURN_NOT_OK(DiscoverAllMasters(first_addrs[0], &all_master_addrs));
    return HostPort::ParseStrings(all_master_addrs, master::kMasterDefaultPort);
  }
  return HostPort::ParseStrings(master_addr_list_, master::kMasterDefaultPort);
}

Status ClusterAdminClient::InvokeRpcOnAllMasters(
    const std::function<Status(const HostPort&)>& action,
    const std::string& op_name) {
  auto master_host_ports = VERIFY_RESULT(HostPortsOfAllMasters());
  for (const auto& hp : master_host_ports) {
    std::cout << op_name << ": Invoking on host " << hp.ToString() << std::endl;
    // TODO: it might be good to have an option to continue and attempt the operation
    // on other nodes, and just report the success/failure.
    RETURN_NOT_OK(action(hp));
    std::cout << op_name << ": Successful on host " << hp.ToString() << std::endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::Init() {
  CHECK(!initted_);

  // Check if caller will initialize the client and related parts.
  rpc::MessengerBuilder messenger_builder("yb-admin");
  secure_context_ = VERIFY_RESULT(CreateSecureContextIfNeeded(messenger_builder, certs_dir_));
  messenger_ = VERIFY_RESULT(messenger_builder.Build());
  proxy_cache_ = std::make_unique<rpc::ProxyCache>(messenger_.get());

  if (!init_master_addr_.host().empty()) {
    RETURN_NOT_OK(DiscoverAllMasters(init_master_addr_, &master_addr_list_));
  }

  yb_client_ = VERIFY_RESULT(YBClientBuilder()
      .add_master_server_addr(master_addr_list_)
      .default_admin_operation_timeout(timeout_)
      .wait_for_leader_election_on_init(FLAGS_wait_if_no_leader_master)
      .Build(messenger_.get()));

  ResetMasterProxy();

  initted_ = true;
  return Status::OK();
}

void ClusterAdminClient::ResetMasterProxy(const HostPort& leader_addr) {
  // Find the leader master's socket info to set up the master proxy.
  if (leader_addr.host().empty()) {
    leader_addr_ = yb_client_->GetMasterLeaderAddress();
  } else {
    leader_addr_ = leader_addr;
  }

  master_admin_proxy_ = std::make_unique<master::MasterAdminProxy>(
      proxy_cache_.get(), leader_addr_);

  master_backup_proxy_ = std::make_unique<master::MasterBackupProxy>(
      proxy_cache_.get(), leader_addr_);

  master_client_proxy_ = std::make_unique<master::MasterClientProxy>(
      proxy_cache_.get(), leader_addr_);

  master_cluster_proxy_ = std::make_unique<master::MasterClusterProxy>(
      proxy_cache_.get(), leader_addr_);

  master_ddl_proxy_ = std::make_unique<master::MasterDdlProxy>(
      proxy_cache_.get(), leader_addr_);

  master_encryption_proxy_ = std::make_unique<master::MasterEncryptionProxy>(
      proxy_cache_.get(), leader_addr_);

  master_replication_proxy_ = std::make_unique<master::MasterReplicationProxy>(
      proxy_cache_.get(), leader_addr_);

  master_test_proxy_ = std::make_unique<master::MasterTestProxy>(
      proxy_cache_.get(), leader_addr_);
}

Status ClusterAdminClient::MasterLeaderStepDown(
    const string& leader_uuid,
    const string& new_leader_uuid) {
  auto master_proxy = std::make_unique<ConsensusServiceProxy>(proxy_cache_.get(), leader_addr_);

  return LeaderStepDown(leader_uuid, yb::master::kSysCatalogTabletId,
      new_leader_uuid, &master_proxy);
}

Status ClusterAdminClient::LeaderStepDownWithNewLeader(
    const TabletId& tablet_id,
    const TabletServerId& dest_ts_uuid) {
  return LeaderStepDown(
      /* leader_uuid */ std::string(),
      tablet_id,
      dest_ts_uuid,
      /* leader_proxy */ nullptr);
}

Status ClusterAdminClient::LeaderStepDown(
    const PeerId& leader_uuid,
    const TabletId& tablet_id,
    const PeerId& new_leader_uuid,
    std::unique_ptr<ConsensusServiceProxy>* leader_proxy) {
  LeaderStepDownRequestPB req;
  req.set_tablet_id(tablet_id);
  if (!new_leader_uuid.empty()) {
    req.set_new_leader_uuid(new_leader_uuid);
  } else {
    if (FLAGS_disable_graceful_transition) {
      req.set_disable_graceful_transition(true);
    }
  }
  // The API for InvokeRpcNoResponseCheck requires a raw pointer to a ConsensusServiceProxy, so
  // cache it outside, if we are creating a new proxy to a previously unknown leader.
  std::unique_ptr<ConsensusServiceProxy> new_proxy;
  if (!leader_uuid.empty()) {
    // TODO: validate leader_proxy ?
    req.set_dest_uuid(leader_uuid);
  } else {
    // Look up the location of the tablet leader from the Master.
    HostPort leader_addr;
    string lookup_leader_uuid;
    RETURN_NOT_OK(SetTabletPeerInfo(tablet_id, LEADER, &lookup_leader_uuid, &leader_addr));
    req.set_dest_uuid(lookup_leader_uuid);
    new_proxy = std::make_unique<ConsensusServiceProxy>(proxy_cache_.get(), leader_addr);
  }
  VLOG(2) << "Sending request " << req.DebugString() << " to node with uuid [" << leader_uuid
          << "]";
  const auto resp = VERIFY_RESULT(InvokeRpcNoResponseCheck(&ConsensusServiceProxy::LeaderStepDown,
      *(new_proxy ? new_proxy.get() : leader_proxy->get()),
      req));
  if (resp.has_error()) {
    LOG(ERROR) << "LeaderStepDown for " << leader_uuid << "received error "
      << resp.error().ShortDebugString();
    return StatusFromPB(resp.error().status());
  }
  return Status::OK();
}

// Force start an election on a randomly chosen non-leader peer of this tablet's raft quorum.
Status ClusterAdminClient::StartElection(const TabletId& tablet_id) {
  HostPort non_leader_addr;
  string non_leader_uuid;
  RETURN_NOT_OK(SetTabletPeerInfo(tablet_id, FOLLOWER, &non_leader_uuid, &non_leader_addr));
  ConsensusServiceProxy non_leader_proxy(proxy_cache_.get(), non_leader_addr);
  RunLeaderElectionRequestPB req;
  req.set_dest_uuid(non_leader_uuid);
  req.set_tablet_id(tablet_id);
  return ResultToStatus(InvokeRpc(
      &ConsensusServiceProxy::RunLeaderElection, non_leader_proxy, req));
}

// Look up the location of the tablet server leader or non-leader peer from the leader master
Status ClusterAdminClient::SetTabletPeerInfo(
    const TabletId& tablet_id,
    PeerMode mode,
    PeerId* peer_uuid,
    HostPort* peer_addr) {
  TSInfoPB peer_ts_info;
  RETURN_NOT_OK(GetTabletPeer(tablet_id, mode, &peer_ts_info));
  const auto rpc_address = SelectServerAddress(peer_ts_info);
  SCHECK_FORMAT(
      !rpc_address.host().empty(), NotFound, "Tablet peer has no RPC address registered: $0",
      peer_ts_info.ShortDebugString());

  *peer_addr = HostPortFromPB(rpc_address);
  *peer_uuid = peer_ts_info.permanent_uuid();
  return Status::OK();
}

Status ClusterAdminClient::SetWalRetentionSecs(
  const YBTableName& table_name,
  const uint32_t wal_ret_secs) {
  auto alterer = yb_client_->NewTableAlterer(table_name);
  RETURN_NOT_OK(alterer->SetWalRetentionSecs(wal_ret_secs)->Alter());
  cout << "Set table " << table_name.table_name() << " WAL retention time to " << wal_ret_secs
       << " seconds." << endl;
  return Status::OK();
}

Status ClusterAdminClient::GetWalRetentionSecs(const YBTableName& table_name) {
  const auto info = VERIFY_RESULT(yb_client_->GetYBTableInfo(table_name));
  if (!info.wal_retention_secs) {
    cout << "WAL retention time not set for table " << table_name.table_name() << endl;
  } else {
    cout << "Found WAL retention time for table " << table_name.table_name() << ": "
         << info.wal_retention_secs.value() << " seconds" << endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::GetAutoFlagsConfig() {
  master::GetAutoFlagsConfigRequestPB req;
  master::GetAutoFlagsConfigResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_cluster_proxy_->GetAutoFlagsConfig(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "AutoFlags config:" << std::endl;
  std::cout << resp.config().DebugString() << std::endl;

  return Status::OK();
}

Status ClusterAdminClient::PromoteAutoFlags(const string& max_flag_class, const bool force) {
  master::PromoteAutoFlagsRequestPB req;
  master::PromoteAutoFlagsResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);
  req.set_max_flag_class(max_flag_class);
  req.set_promote_non_runtime_flags(false);
  req.set_force(force);
  RETURN_NOT_OK(master_cluster_proxy_->PromoteAutoFlags(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "PromoteAutoFlags completed successfully" << std::endl;
  if (!resp.flags_promoted()) {
    std::cout << "No new AutoFlags eligible to promote" << std::endl;
    if (resp.has_new_config_version()) {
      std::cout << "Current config version: " << resp.new_config_version() << std::endl;
    }
    return Status::OK();
  }
    std::cout << "New AutoFlags were promoted" << std::endl;
    std::cout << "New config version: " << resp.new_config_version() << std::endl;

    return Status::OK();
}

Status ClusterAdminClient::RollbackAutoFlags(uint32_t rollback_version) {
  master::RollbackAutoFlagsRequestPB req;
  master::RollbackAutoFlagsResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);
  req.set_rollback_version(rollback_version);
  RETURN_NOT_OK(master_cluster_proxy_->RollbackAutoFlags(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "RollbackAutoFlags completed successfully" << std::endl;
  if (!resp.flags_rolledback()) {
    std::cout << "No AutoFlags have been promoted since version " << rollback_version << std::endl;
    std::cout << "Current config version: " << resp.new_config_version() << std::endl;
    return Status::OK();
  }

    std::cout << "AutoFlags that were promoted after config version " << rollback_version
              << " were successfully rolled back" << std::endl;
    std::cout << "New config version: " << resp.new_config_version() << std::endl;

    return Status::OK();
}

Status ClusterAdminClient::PromoteSingleAutoFlag(
    const std::string& process_name, const std::string& flag_name) {
    master::PromoteSingleAutoFlagRequestPB req;
    master::PromoteSingleAutoFlagResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);
  req.set_process_name(process_name);
  req.set_auto_flag_name(flag_name);
  RETURN_NOT_OK(master_cluster_proxy_->PromoteSingleAutoFlag(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  if (!resp.flag_promoted()) {
    std::cout << "Failed to promote AutoFlag " << flag_name << " from process " << process_name
              << ". Check the logs for more information" << std::endl;
    std::cout << "Current config version: " << resp.new_config_version() << std::endl;
    return Status::OK();
  }

  std::cout << "AutoFlag " << flag_name << " from process " << process_name
            << " was successfully promoted" << std::endl;
  std::cout << "New config version: " << resp.new_config_version() << std::endl;
  if (resp.non_runtime_flag_promoted()) {
    std::cout << "All yb-master and yb-tserver processes need to be restarted in order to apply "
                "the promoted AutoFlag"
              << std::endl;
  }

  return Status::OK();
}

Status ClusterAdminClient::DemoteSingleAutoFlag(
    const std::string& process_name, const std::string& flag_name) {
  master::DemoteSingleAutoFlagRequestPB req;
  master::DemoteSingleAutoFlagResponsePB resp;
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);
  req.set_process_name(process_name);
  req.set_auto_flag_name(flag_name);
  RETURN_NOT_OK(master_cluster_proxy_->DemoteSingleAutoFlag(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  if (!resp.flag_demoted()) {
    std::cout << "Unable to demote AutoFlag " << flag_name << " from process " << process_name
              << " because the flag is not in promoted state" << std::endl;
    std::cout << "Current config version: " << resp.new_config_version() << std::endl;
    return Status::OK();
  }

  std::cout << "AutoFlag " << flag_name << " from process " << process_name
            << " was successfully demoted" << std::endl;
  std::cout << "New config version: " << resp.new_config_version() << std::endl;

  return Status::OK();
}

Status ClusterAdminClient::ParseChangeType(
    const string& change_type,
    consensus::ChangeConfigType* cc_type) {
  consensus::ChangeConfigType cctype = consensus::UNKNOWN_CHANGE;
  *cc_type = cctype;
  string uppercase_change_type;
  ToUpperCase(change_type, &uppercase_change_type);
  if (!consensus::ChangeConfigType_Parse(uppercase_change_type, &cctype) ||
    cctype == consensus::UNKNOWN_CHANGE) {
    return STATUS(InvalidArgument, "Unsupported change_type", change_type);
  }

  *cc_type = cctype;

  return Status::OK();
}

Status ClusterAdminClient::ChangeConfig(
    const TabletId& tablet_id, const string& change_type, const PeerId& peer_uuid,
    const std::optional<string>& member_type) {
  CHECK(initted_);

  consensus::ChangeConfigType cc_type;
  RETURN_NOT_OK(ParseChangeType(change_type, &cc_type));

  RaftPeerPB peer_pb;
  peer_pb.set_permanent_uuid(peer_uuid);

  // Parse the optional fields.
  if (member_type) {
    consensus::PeerMemberType member_type_val;
    string uppercase_member_type;
    ToUpperCase(*member_type, &uppercase_member_type);
    if (!PeerMemberType_Parse(uppercase_member_type, &member_type_val)) {
      return STATUS(InvalidArgument, "Unrecognized member_type", *member_type);
    }
    if (member_type_val != consensus::PeerMemberType::PRE_VOTER &&
        member_type_val != consensus::PeerMemberType::PRE_OBSERVER) {
      return STATUS(InvalidArgument, "member_type should be PRE_VOTER or PRE_OBSERVER");
    }
    peer_pb.set_member_type(member_type_val);
  }

  // Validate the existence of the optional fields.
  if (!member_type && cc_type == consensus::ADD_SERVER) {
    return STATUS(InvalidArgument, "Must specify member_type when adding a server.");
  }

  // Record all the addresses of the peer if adding as a new server, so that every other peer can
  // pick the one that is appropriate for it.
  if (cc_type == consensus::ADD_SERVER) {
    auto registration = VERIFY_RESULT(GetTSRegistration(peer_uuid));
    SCHECK_FORMAT(
        !registration.private_rpc_addresses().empty(), NotFound,
        "Server with UUID $0 has no RPC address registered with the Master", peer_uuid);

    peer_pb.mutable_last_known_private_addr()->Swap(registration.mutable_private_rpc_addresses());
    peer_pb.mutable_last_known_broadcast_addr()->Swap(registration.mutable_broadcast_addresses());
    peer_pb.mutable_cloud_info()->Swap(registration.mutable_cloud_info());
  }

  // Look up the location of the tablet leader from the Master.
  HostPort leader_addr;
  string leader_uuid;
  RETURN_NOT_OK(SetTabletPeerInfo(tablet_id, LEADER, &leader_uuid, &leader_addr));

  auto consensus_proxy = std::make_unique<ConsensusServiceProxy>(proxy_cache_.get(), leader_addr);
  // If removing the leader ts, then first make it step down and that
  // starts an election and gets a new leader ts.
  if (cc_type == consensus::REMOVE_SERVER &&
      leader_uuid == peer_uuid) {
    string old_leader_uuid = leader_uuid;
    RETURN_NOT_OK(LeaderStepDown(
          leader_uuid, tablet_id, /* new_leader_uuid */ std::string(), &consensus_proxy));
    sleep(5);  // TODO - election completion timing is not known accurately
    RETURN_NOT_OK(SetTabletPeerInfo(tablet_id, LEADER, &leader_uuid, &leader_addr));
    if (leader_uuid == old_leader_uuid) {
      return STATUS(ConfigurationError,
                    "Old tablet server leader same as new even after re-election!");
    }
    consensus_proxy.reset(new ConsensusServiceProxy(proxy_cache_.get(), leader_addr));
  }

  consensus::ChangeConfigRequestPB req;
  req.set_dest_uuid(leader_uuid);
  req.set_tablet_id(tablet_id);
  req.set_type(cc_type);
  *req.mutable_server() = peer_pb;
  return ResultToStatus(InvokeRpc(
      &ConsensusServiceProxy::ChangeConfig, *consensus_proxy, req));
}

Result<std::string> ClusterAdminClient::GetMasterLeaderUuid() {
  std::string leader_uuid;
  const auto list_resp = VERIFY_RESULT_PREPEND(
      InvokeRpc(
          &master::MasterClusterProxy::ListMasters, *master_cluster_proxy_,
          ListMastersRequestPB()),
      "Could not locate master leader");
  for (const auto& master : list_resp.masters()) {
    if (master.role() == PeerRole::LEADER) {
      SCHECK(
          leader_uuid.empty(), ConfigurationError, "Found two LEADER's in the same raft config.");
      leader_uuid = master.instance_id().permanent_uuid();
    }
  }
  SCHECK(!leader_uuid.empty(), ConfigurationError, "Could not locate master leader!");
  return std::move(leader_uuid);
}

Status ClusterAdminClient::DumpMasterState(bool to_console) {
  CHECK(initted_);
  master::DumpMasterStateRequestPB req;
  req.set_peers_also(true);
  req.set_on_disk(true);
  req.set_return_dump_as_string(to_console);

  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::DumpState, *master_cluster_proxy_, req));

  if (to_console) {
    cout << resp.dump() << endl;
  } else {
    cout << "Master state dump has been completed and saved into "
            "the master respective log files." << endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::GetLoadMoveCompletion() {
  CHECK(initted_);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::GetLoadMoveCompletion, *master_cluster_proxy_,
      master::GetLoadMovePercentRequestPB()));
  cout << "Percent complete = " << resp.percent() << " : "
    << resp.remaining() << " remaining out of " << resp.total() << endl;
  return Status::OK();
}

Status ClusterAdminClient::GetLeaderBlacklistCompletion() {
  CHECK(initted_);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::GetLeaderBlacklistCompletion, *master_cluster_proxy_,
      master::GetLeaderBlacklistPercentRequestPB()));
  cout << "Percent complete = " << resp.percent() << " : "
    << resp.remaining() << " remaining out of " << resp.total() << endl;
  return Status::OK();
}

Status ClusterAdminClient::GetIsLoadBalancerIdle() {
  CHECK(initted_);

  const bool is_idle = VERIFY_RESULT(yb_client_->IsLoadBalancerIdle());
  cout << "Idle = " << is_idle << endl;
  return Status::OK();
}

Status ClusterAdminClient::ListLeaderCounts(const YBTableName& table_name) {
  std::unordered_map<string, int> leader_counts = VERIFY_RESULT(GetLeaderCounts(table_name));
  int total_leader_count = 0;
  for (const auto& lc : leader_counts) { total_leader_count += lc.second; }

  // Calculate the standard deviation and adjusted deviation percentage according to the best and
  // worst-case scenarios. Best-case distribution is when leaders are evenly distributed and
  // worst-case is when leaders are all on one tablet server.
  // For example, say we have 16 leaders on 3 tablet servers:
  //   Leader distribution:    7 5 4
  //   Best-case scenario:     6 5 5
  //   Worst-case scenario:   12 0 0
  //   Standard deviation:    1.24722
  //   Adjusted deviation %:  10.9717%
  std::vector<double> leader_dist, best_case, worst_case;
  cout << RightPadToUuidWidth("Server UUID") << kColumnSep << "Leader Count" << endl;
  for (const auto& leader_count : leader_counts) {
    cout << leader_count.first << kColumnSep << leader_count.second << endl;
    leader_dist.push_back(leader_count.second);
  }

  if (!leader_dist.empty()) {
    for (size_t i = 0; i < leader_dist.size(); ++i) {
      best_case.push_back(total_leader_count / leader_dist.size());
      worst_case.push_back(0);
    }
    for (size_t i = 0; i < total_leader_count % leader_dist.size(); ++i) {
      ++best_case[i];
    }
    worst_case[0] = total_leader_count;

    double stdev = yb::standard_deviation(leader_dist);
    double best_stdev = yb::standard_deviation(best_case);
    double worst_stdev = yb::standard_deviation(worst_case);
    double percent_dev = (stdev - best_stdev) / (worst_stdev - best_stdev) * 100.0;
    cout << "Standard deviation: " << stdev << endl;
    cout << "Adjusted deviation percentage: " << percent_dev << "%" << endl;
  }

  return Status::OK();
}

Result<std::unordered_map<string, int>> ClusterAdminClient::GetLeaderCounts(
    const client::YBTableName& table_name) {
  std::vector<string> tablet_ids, ranges;
  RETURN_NOT_OK(yb_client_->GetTablets(table_name, 0, &tablet_ids, &ranges));
  master::GetTabletLocationsRequestPB req;
  for (const auto& tablet_id : tablet_ids) {
    req.add_tablet_ids(tablet_id);
  }
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClientProxy::GetTabletLocations, *master_client_proxy_, req));

  std::unordered_map<string, int> leader_counts;
  for (const auto& locs : resp.tablet_locations()) {
    for (const auto& replica : locs.replicas()) {
      const auto uuid = replica.ts_info().permanent_uuid();
      switch(replica.role()) {
        case PeerRole::LEADER:
          // If this is a leader, increment leader counts.
          ++leader_counts[uuid];
          break;
        case PeerRole::FOLLOWER:
          // If this is a follower, touch the leader count entry also so that tablet server with
          // followers only and 0 leader will be accounted for still.
          leader_counts[uuid];
          break;
        default:
          break;
      }
    }
  }

  return leader_counts;
}

Status ClusterAdminClient::SetupRedisTable() {
  const YBTableName table_name(
      YQL_DATABASE_REDIS, common::kRedisKeyspaceName, common::kRedisTableName);
  RETURN_NOT_OK(yb_client_->CreateNamespaceIfNotExists(
      common::kRedisKeyspaceName, YQLDatabase::YQL_DATABASE_REDIS));
  // Try to create the table.
  std::unique_ptr<yb::client::YBTableCreator> table_creator(yb_client_->NewTableCreator());
  Status s = table_creator->table_name(table_name)
                              .table_type(yb::client::YBTableType::REDIS_TABLE_TYPE)
                              .Create();
  // If we could create it, then all good!
  if (s.ok()) {
    LOG(INFO) << "Table '" << table_name.ToString() << "' created.";
    // If the table was already there, also not an error...
  } else if (s.IsAlreadyPresent()) {
    LOG(INFO) << "Table '" << table_name.ToString() << "' already exists";
  } else {
    // If any other error, report that!
    LOG(ERROR) << s;
    RETURN_NOT_OK(s);
  }
  return Status::OK();
}

Status ClusterAdminClient::DropRedisTable() {
  const YBTableName table_name(
      YQL_DATABASE_REDIS, common::kRedisKeyspaceName, common::kRedisTableName);
  Status s = yb_client_->DeleteTable(table_name, true /* wait */);
  if (s.ok()) {
    LOG(INFO) << "Table '" << table_name.ToString() << "' deleted.";
  } else if (s.IsNotFound()) {
    LOG(INFO) << "Table '" << table_name.ToString() << "' does not exist.";
  } else {
    RETURN_NOT_OK(s);
  }
  return Status::OK();
}

Status ClusterAdminClient::ChangeMasterConfig(
    const string& change_type,
    const string& peer_host,
    uint16_t peer_port,
    const string& given_uuid) {
  CHECK(initted_);

  consensus::ChangeConfigType cc_type;
  RETURN_NOT_OK(ParseChangeType(change_type, &cc_type));

  string peer_uuid;
  if (cc_type == consensus::ADD_SERVER) {
    VLOG(1) << "ChangeMasterConfig: attempt to get UUID for changed host: " << peer_host << ":"
            << peer_port;
    RETURN_NOT_OK(yb_client_->GetMasterUUID(peer_host, peer_port, &peer_uuid));
    if (!given_uuid.empty() && given_uuid != peer_uuid) {
      return STATUS_FORMAT(
          InvalidArgument, "Specified uuid $0. But the server has uuid $1", given_uuid, peer_uuid);
    }
  } else {
    // Do not verify uuid for REMOVE_SERVER, as the server may not be accessible.
    peer_uuid = given_uuid;
  }
  VLOG(1) << "ChangeMasterConfig: " << change_type << " | " << peer_host << ":" << peer_port
          << " uuid : " << peer_uuid;

  auto leader_uuid = VERIFY_RESULT(GetMasterLeaderUuid());

  // If removing the leader master, then first make it step down and that
  // starts an election and gets a new leader master.
  const HostPort changed_master_addr(peer_host, peer_port);
  if (cc_type == consensus::REMOVE_SERVER && leader_addr_ == changed_master_addr) {
    VLOG(1) << "ChangeMasterConfig: request leader " << leader_addr_
            << " to step down before removal.";
    string old_leader_uuid = leader_uuid;
    RETURN_NOT_OK(MasterLeaderStepDown(leader_uuid));
    sleep(5);  // TODO - wait for exactly the time needed for new leader to get elected.
    // Reget the leader master's socket info to set up the proxy
    ResetMasterProxy(VERIFY_RESULT(yb_client_->RefreshMasterLeaderAddress()));
    leader_uuid = VERIFY_RESULT(GetMasterLeaderUuid());
    if (leader_uuid == old_leader_uuid) {
      return STATUS_FORMAT(ConfigurationError,
          "Old master leader uuid $0 same as new one even after stepdown!", leader_uuid);
    }
    // Go ahead below and send the actual config change message to the new master
  }

  std::unique_ptr<consensus::ConsensusServiceProxy> leader_proxy(
    new consensus::ConsensusServiceProxy(proxy_cache_.get(), leader_addr_));
  consensus::ChangeConfigRequestPB req;

  RaftPeerPB peer_pb;
  if (!peer_uuid.empty()) {
    peer_pb.set_permanent_uuid(peer_uuid);
  }

  if (cc_type == consensus::ADD_SERVER) {
    peer_pb.set_member_type(consensus::PeerMemberType::PRE_VOTER);
  } else {  // REMOVE_SERVER
    req.set_use_host(peer_uuid.empty());
  }
  HostPortPB *peer_host_port = peer_pb.mutable_last_known_private_addr()->Add();
  peer_host_port->set_port(peer_port);
  peer_host_port->set_host(peer_host);
  req.set_dest_uuid(leader_uuid);
  req.set_tablet_id(yb::master::kSysCatalogTabletId);
  req.set_type(cc_type);
  *req.mutable_server() = peer_pb;

  VLOG(1) << "ChangeMasterConfig: ChangeConfig for tablet id " << yb::master::kSysCatalogTabletId
          << " to host " << leader_addr_;
  RETURN_NOT_OK(InvokeRpc(&consensus::ConsensusServiceProxy::ChangeConfig, *leader_proxy, req));

  VLOG(1) << "ChangeMasterConfig: update yb client to reflect config change.";
  if (cc_type == consensus::ADD_SERVER) {
    RETURN_NOT_OK(yb_client_->AddMasterToClient(changed_master_addr));
  } else {
    RETURN_NOT_OK(yb_client_->RemoveMasterFromClient(changed_master_addr));
  }

  return Status::OK();
}

Status ClusterAdminClient::GetTabletLocations(const TabletId& tablet_id,
                                              TabletLocationsPB* locations) {
  master::GetTabletLocationsRequestPB req;
  req.add_tablet_ids(tablet_id);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClientProxy::GetTabletLocations, *master_client_proxy_, req));

  if (resp.errors_size() > 0) {
    // This tool only needs to support one-by-one requests for tablet
    // locations, so we only look at the first error.
    return StatusFromPB(resp.errors(0).status());
  }

  // Same as above, no batching, and we already got past the error checks.
  CHECK_EQ(1, resp.tablet_locations_size()) << resp.ShortDebugString();

  *locations = resp.tablet_locations(0);
  return Status::OK();
}

Status ClusterAdminClient::GetTabletPeer(const TabletId& tablet_id,
                                         PeerMode mode,
                                         TSInfoPB* ts_info) {
  TabletLocationsPB locations;
  RETURN_NOT_OK(GetTabletLocations(tablet_id, &locations));
  CHECK_EQ(tablet_id, locations.tablet_id()) << locations.ShortDebugString();
  bool found = false;
  for (const TabletLocationsPB::ReplicaPB& replica : locations.replicas()) {
    if (mode == LEADER && replica.role() == PeerRole::LEADER) {
      *ts_info = replica.ts_info();
      found = true;
      break;
    }
    if (mode == FOLLOWER && replica.role() != PeerRole::LEADER) {
      *ts_info = replica.ts_info();
      found = true;
      break;
    }
  }

  if (!found) {
    return STATUS_FORMAT(
        NotFound, "No peer replica found in $0 mode for tablet $1", mode, tablet_id);
  }

  return Status::OK();
}

Status ClusterAdminClient::ListTabletServers(
    RepeatedPtrField<ListTabletServersResponsePB::Entry>* servers) {
  auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::ListTabletServers, *master_cluster_proxy_,
      ListTabletServersRequestPB()));
  *servers = std::move(*resp.mutable_servers());
  return Status::OK();
}

Result<ServerRegistrationPB> ClusterAdminClient::GetTSRegistration(const PeerId& uuid) {
  RepeatedPtrField<ListTabletServersResponsePB::Entry> servers;
  RETURN_NOT_OK(ListTabletServers(&servers));
  for (const ListTabletServersResponsePB::Entry& server : servers) {
    if (server.instance_id().permanent_uuid() == uuid) {
      if (server.has_registration()) {
        return server.registration().common();
      }
      break;
    }
  }

  return STATUS_FORMAT(NotFound, "Server with UUID $0 is not registered with the Master", uuid);
}

Result<HostPort> ClusterAdminClient::GetFirstRpcAddressForTS(const PeerId& uuid) {
  const auto registration = VERIFY_RESULT(GetTSRegistration(uuid));
  const auto rpc_address = SelectServerAddress(registration);
  SCHECK_FORMAT(
      !rpc_address.host().empty(), NotFound,
      "Server with UUID $0 has no RPC address registered with the Master", uuid);

  return HostPortFromPB(rpc_address);
}

Status ClusterAdminClient::ListAllTabletServers(bool exclude_dead) {
  RepeatedPtrField<ListTabletServersResponsePB::Entry> servers;
  RETURN_NOT_OK(ListTabletServers(&servers));
  SortListTabletServerEntries(servers);
  char kSpaceSep = ' ';

  cout << RightPadToUuidWidth("Tablet Server UUID") << kSpaceSep
        << kRpcHostPortHeading << kSpaceSep
        << RightPadToWidth("Heartbeat delay", kLongColWidth) << kSpaceSep
        << RightPadToWidth("Status", kSmallColWidth) << kSpaceSep
        << RightPadToWidth("Reads/s", kSmallColWidth) << kSpaceSep
        << RightPadToWidth("Writes/s", kSmallColWidth) << kSpaceSep
        << RightPadToWidth("Uptime", kSmallColWidth) << kSpaceSep
        << RightPadToWidth("SST total size", kLongColWidth) << kSpaceSep
        << RightPadToWidth("SST uncomp size", kLongColWidth) << kSpaceSep
        << RightPadToWidth("SST #files", kLongColWidth) << kSpaceSep
        << RightPadToWidth("Memory", kSmallColWidth) << kSpaceSep
        << kBroadcastHeading << kSpaceSep
        << endl;
  for (const ListTabletServersResponsePB::Entry& server : servers) {
    if (exclude_dead && server.has_alive() && !server.alive()) {
      continue;
    }
    std::stringstream time_str;
    auto heartbeat_delay_ms = server.has_millis_since_heartbeat() ?
                               server.millis_since_heartbeat() : 0;
    time_str << std::fixed << std::setprecision(2) << (heartbeat_delay_ms/1000.0) << "s";
    auto status_str = server.has_alive() ? (server.alive() ? "ALIVE" : "DEAD") : "UNKNOWN";
    cout << server.instance_id().permanent_uuid() << kSpaceSep
         << FormatFirstHostPort(server.registration().common().private_rpc_addresses())
         << kSpaceSep
         << RightPadToWidth(time_str.str(), kLongColWidth) << kSpaceSep
         << RightPadToWidth(status_str, kSmallColWidth) << kSpaceSep
         << RightPadToWidth(FormatDouble(server.metrics().read_ops_per_sec()), kSmallColWidth)
         << kSpaceSep
         << RightPadToWidth(FormatDouble(server.metrics().write_ops_per_sec()), kSmallColWidth)
         << kSpaceSep
         << RightPadToWidth(server.metrics().uptime_seconds(), kSmallColWidth) << kSpaceSep
         << RightPadToWidth(HumanizeBytes(server.metrics().total_sst_file_size()), kLongColWidth)
         << kSpaceSep
         << RightPadToWidth(HumanizeBytes(server.metrics().uncompressed_sst_file_size()),
                            kLongColWidth)
         << kSpaceSep
         << RightPadToWidth(server.metrics().num_sst_files(), kLongColWidth) << kSpaceSep
         << RightPadToWidth(HumanizeBytes(server.metrics().total_ram_usage()), kSmallColWidth)
         << kSpaceSep
         << FormatFirstHostPort(server.registration().common().broadcast_addresses())
         << endl;
  }

  return Status::OK();
}

Status ClusterAdminClient::RemoveTabletServer(const std::string& uuid) {
  master::RemoveTabletServerRequestPB req;
  req.set_permanent_uuid(uuid);
  RETURN_NOT_OK(
      InvokeRpc(&master::MasterClusterProxy::RemoveTabletServer, *master_cluster_proxy_, req));
  return Status::OK();
}

Result<ListMastersResponsePB> ClusterAdminClient::GetAllMasters() {
  const auto lresp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::ListMasters, *master_cluster_proxy_,
      ListMastersRequestPB()));

  if (lresp.has_error()) {
    LOG(ERROR) << "Error: querying leader master for live master info : "
               << lresp.error().DebugString() << endl;
    return STATUS(RemoteError, lresp.error().DebugString());
  }
  return lresp;
}

Result<std::unordered_set<std::string>> ClusterAdminClient::ListAllKnownMasterUuids() {
  const auto lresp = VERIFY_RESULT(GetAllMasters());
  std::unordered_set<std::string> master_uuids;
  for (const auto& master : lresp.masters()) {
    master_uuids.insert(master.instance_id().permanent_uuid());
  }
  return master_uuids;
}

Result<std::unordered_set<std::string>> ClusterAdminClient::ListAllKnownTabletServersUuids() {
  RepeatedPtrField<ListTabletServersResponsePB::Entry> servers;
  RETURN_NOT_OK(ListTabletServers(&servers));
  std::unordered_set<std::string> tserver_uuids;
  for (const auto& server : servers) {
    tserver_uuids.insert(server.instance_id().permanent_uuid());
  }
  return tserver_uuids;
}

Status ClusterAdminClient::ListAllMasters() {
  const auto lresp = VERIFY_RESULT(GetAllMasters());

  cout << RightPadToUuidWidth("Master UUID") << kColumnSep
        << RightPadToWidth(kRpcHostPortHeading, kHostPortColWidth) << kColumnSep
        << RightPadToWidth("State", kSmallColWidth) << kColumnSep
        << RightPadToWidth("Role", kSmallColWidth) << kColumnSep
        << RightPadToWidth(kBroadcastHeading, kHostPortColWidth)
        << kColumnSep << "Lag(ms)" << endl;

  for (const auto& master : lresp.masters()) {
      const auto master_reg = master.has_registration() ? &master.registration() : nullptr;
      cout << (master.has_instance_id() ? master.instance_id().permanent_uuid()
                          : RightPadToUuidWidth("UNKNOWN_UUID")) << kColumnSep;
      cout << RightPadToWidth(
                master_reg ? FormatFirstHostPort(master_reg->private_rpc_addresses())
                            : "UNKNOWN", kHostPortColWidth)
            << kColumnSep;
      cout << RightPadToWidth((master.has_error() ?
                                PBEnumToString(master.error().code()) : "ALIVE"),
                              kSmallColWidth)
            << kColumnSep;
      cout << RightPadToWidth(
                master.has_role() ? PBEnumToString(master.role()) : "UNKNOWN",
                kSmallColWidth)
            << kColumnSep;
      cout << RightPadToWidth(
        master_reg ? FormatFirstHostPort(master_reg->broadcast_addresses()) : "UNKNOWN",
        kHostPortColWidth) << kColumnSep;
      if (master.has_heartbeat_delay_ms()) {
        cout << master.heartbeat_delay_ms();
      } else {
        cout << "N/A";
      }
      cout << endl;
  }

  return Status::OK();
}

Status ClusterAdminClient::ForEachLiveTabletServer(
    const std::function<void(
        const ListTabletServersResponsePB::Entry& server, const HostPort& ts_addr)>& visit,
    const std::function<void(
        const ListTabletServersResponsePB::Entry& server,
        TabletServerSkipReason reason)>& on_skip) {
  RepeatedPtrField<ListTabletServersResponsePB::Entry> servers;
  RETURN_NOT_OK(ListTabletServers(&servers));
  // Alive tservers first, matching the ordering of list_all_tablet_servers.
  SortListTabletServerEntries(servers);

  for (const ListTabletServersResponsePB::Entry& server : servers) {
    // Waiting out the RPC timeout of a dead tserver would stall the rest.
    if (server.has_alive() && !server.alive()) {
      on_skip(server, TabletServerSkipReason::kMarkedDead);
      continue;
    }

    const auto rpc_address = SelectServerAddress(server.registration().common());
    if (rpc_address.host().empty()) {
      on_skip(server, TabletServerSkipReason::kNoRpcAddress);
      continue;
    }

    visit(server, HostPortFromPB(rpc_address));
  }
  return Status::OK();
}

Status ClusterAdminClient::ListTabletServersLogLocations() {
  bool header_printed = false;
  auto print_row = [&header_printed](
                       const ListTabletServersResponsePB::Entry& server,
                       const std::string& location) {
    if (!header_printed) {
      cout << RightPadToUuidWidth("TS UUID") << kColumnSep << kRpcHostPortHeading << kColumnSep
           << "LogLocation" << endl;
      header_printed = true;
    }
    cout << server.instance_id().permanent_uuid() << kColumnSep
         << FormatFirstHostPort(server.registration().common().private_rpc_addresses())
         << kColumnSep << location << endl;
  };

  // An unreachable tserver is reported as N/A rather than failing the listing.
  return ForEachLiveTabletServer(
      [&](const ListTabletServersResponsePB::Entry& server, const HostPort& ts_addr) {
        TabletServerServiceProxy ts_proxy(proxy_cache_.get(), ts_addr);
        auto resp = InvokeRpc(
            &TabletServerServiceProxy::GetLogLocation, ts_proxy,
            tserver::GetLogLocationRequestPB());
        if (!resp.ok()) {
          LOG(WARNING) << "Unable to get log location from tablet server "
                       << server.instance_id().permanent_uuid() << " at " << ts_addr << ": "
                       << resp.status();
          print_row(server, "N/A");
          return;
        }
        print_row(server, resp->log_location());
      },
      [&](const ListTabletServersResponsePB::Entry& server, TabletServerSkipReason reason) {
        switch (reason) {
          case TabletServerSkipReason::kMarkedDead:
            print_row(server, "N/A");
            return;
          case TabletServerSkipReason::kNoRpcAddress:
            LOG(WARNING) << "Tablet server " << server.instance_id().permanent_uuid()
                         << " has no RPC address registered";
            print_row(server, "N/A");
            return;
        }
        FATAL_INVALID_ENUM_VALUE(TabletServerSkipReason, reason);
      });
}

Status ClusterAdminClient::ClearRocksDBCache() {
  // Every reachable tserver is attempted; the last failure, if any, is returned.
  Status result;
  RETURN_NOT_OK(ForEachLiveTabletServer(
      [&](const ListTabletServersResponsePB::Entry& server, const HostPort& ts_addr) {
        const auto& ts_uuid = server.instance_id().permanent_uuid();
        TabletServerAdminServiceProxy ts_admin_proxy(proxy_cache_.get(), ts_addr);
        tserver::ClearRocksDBCacheRequestPB req;
        req.set_dest_uuid(ts_uuid);
        auto resp = InvokeRpc(
            &TabletServerAdminServiceProxy::ClearRocksDBCache, ts_admin_proxy, req);
        if (!resp.ok()) {
          result = resp.status().CloneAndPrepend(Format("tserver $0 at $1", ts_uuid, ts_addr));
          LOG(WARNING) << result;
          return;
        }
        cout << "Cleared RocksDB cache on tserver " << ts_uuid << " at " << ts_addr << ": closed "
             << resp->table_readers_evicted() << " table readers, "
             << (resp->has_block_cache_evicted_bytes()
                     ? Format(
                           "evicted $0 bytes from block cache", resp->block_cache_evicted_bytes())
                     : "block cache disabled")
             << endl;
      },
      [&](const ListTabletServersResponsePB::Entry& server, TabletServerSkipReason reason) {
        const auto& ts_uuid = server.instance_id().permanent_uuid();
        switch (reason) {
          case TabletServerSkipReason::kMarkedDead:
            cout << "Skipped tserver " << ts_uuid << ": marked DEAD by the master" << endl;
            return;
          case TabletServerSkipReason::kNoRpcAddress:
            // The process may well be running with a warm cache, so this is a failure of the
            // command.
            result = STATUS_FORMAT(NotFound, "tserver $0 has no RPC address registered", ts_uuid);
            LOG(WARNING) << result;
            return;
        }
        FATAL_INVALID_ENUM_VALUE(TabletServerSkipReason, reason);
      }));

  // Printed after the per-tserver lines so scripts that match those lines are unaffected.
  cout << "Note: the OS page cache and table readers still used by in-flight scans can still "
          "hold RocksDB data, so reads are warmer than after a restart; YSQL-level caches are "
          "untouched. To drop the page cache on Linux, run "
          "'sync; echo 3 > /proc/sys/vm/drop_caches' as root on each host." << endl;

  return result;
}

Status ClusterAdminClient::ListTables(bool include_db_type,
                                      bool include_table_id,
                                      bool include_table_type) {
  const auto tables = VERIFY_RESULT(yb_client_->ListTables());
  const auto& namespace_metadata = VERIFY_RESULT_REF(GetNamespaceMap());
  std::vector<string> names;
  for (const auto& table : tables) {
    std::stringstream str;
    if (include_db_type) {
      const auto db_type_iter = namespace_metadata.find(table.namespace_id());
      if (db_type_iter != namespace_metadata.end()) {
        str << DatabasePrefix(db_type_iter->second.id.database_type()) << '.';
      } else {
        LOG(WARNING) << "Table in unknown namespace found " << table.ToString();
        continue;
      }
    }
    str << table.ToString();
    if (include_table_id) {
      str << ' ' << table.table_id();
    }
    if (include_table_type) {
      std::optional<master::RelationType> relation_type = table.relation_type();
      switch (relation_type.value()) {
        case master::SYSTEM_TABLE_RELATION:
          str << " catalog";
          break;
        case master::USER_TABLE_RELATION:
          str << " table";
          break;
        case master::INDEX_TABLE_RELATION:
          str << " index";
          break;
        case master::MATVIEW_TABLE_RELATION:
          str << " matview";
          break;
        case master::COLOCATED_PARENT_TABLE_RELATION:
          str << " parent_table";
          break;
        default:
          str << " other";
      }
    }
    names.push_back(str.str());
  }
  sort(names.begin(), names.end());
  copy(names.begin(), names.end(), std::ostream_iterator<string>(cout, "\n"));
  return Status::OK();
}

struct FollowerDetails {
  string uuid;
  string host_port;
  string peer_role;
  FollowerDetails(const string &u, const string &hp, const string &role) :
    uuid(u), host_port(hp), peer_role(role) {}
};

namespace {

Status DoListTablets(
    const client::YBTableInfo& table_info,
    const std::vector<TabletId>& tablet_uuids,
    const std::vector<master::TabletLocationsPB>& locations,
    bool json, bool followers) {
  rapidjson::Document document(rapidjson::kObjectType);
  rapidjson::Value json_tablets(rapidjson::kArrayType);
  CHECK(json_tablets.IsArray());

  if (!json) {
    std::cout << RightPadToUuidWidth("Tablet-UUID") << kColumnSep
              << RightPadToWidth("Range", kPartitionRangeColWidth) << kColumnSep
              << RightPadToWidth("Leader-IP", kLongColWidth) << kColumnSep << "Leader-UUID";
    if (followers) {
      std::cout << kColumnSep << "Followers";
    }
    std::cout << std::endl;
  }

  const auto table_schema = client::internal::GetSchema(table_info.schema);
  auto stringify_partition = [&table_info, &table_schema](const PartitionPB& partition) {
    dockv::Partition dockv_partition;
    dockv::Partition::FromPB(partition, &dockv_partition);
    return table_info.partition_schema.PartitionDebugString(dockv_partition, table_schema);
  };

  for (size_t i = 0; i < tablet_uuids.size(); i++) {
    const string& tablet_uuid = tablet_uuids[i];
    std::string leader_host_port;
    std::string leader_uuid;
    std::string follower_host_port;
    std::vector<FollowerDetails> follower_list;
    std::string follower_list_str;
    const auto& locations_of_this_tablet = locations[i];
    for (const auto& replica : locations_of_this_tablet.replicas()) {
      if (replica.role() == PeerRole::LEADER) {
        if (leader_host_port.empty()) {
          leader_host_port = HostPortPBToString(replica.ts_info().private_rpc_addresses(0));
          leader_uuid = replica.ts_info().permanent_uuid();
        } else {
          LOG(DFATAL) << "Multiple leader replicas found for tablet " << tablet_uuid
                      << ": " << locations_of_this_tablet.ShortDebugString();
        }
      } else if (followers) {
        auto follower_host_port = HostPortPBToString(replica.ts_info().private_rpc_addresses(0));
        if (json) {
          follower_list.push_back(
              { replica.ts_info().permanent_uuid(),
                follower_host_port, PeerRole_Name(replica.role()) });
        } else {
          if (!follower_list_str.empty()) {
            follower_list_str += ",";
          }
          follower_list_str += follower_host_port;
        }
      }
    }

    // Get partition debug string (common for both JSON and non-JSON output)
    const auto& partition = locations_of_this_tablet.partition();
    const auto partition_debug_string = stringify_partition(partition);
    if (json) {
      rapidjson::Value json_tablet(rapidjson::kObjectType);
      AddStringField("id", tablet_uuid, &json_tablet, &document.GetAllocator());
      AddStringField(
          "partition_debug_string", partition_debug_string, &json_tablet, &document.GetAllocator());
      // Hex encodings of the raw partition keys. get_table_hash, and any driver built on it, pass
      // these through as [start, end) bounds (empty = unbounded). partition_key_end is already
      // exclusive.
      AddStringField(
          "partition_key_start_hex", strings::b2a_hex(partition.partition_key_start()),
          &json_tablet, &document.GetAllocator());
      AddStringField(
          "partition_key_end_hex", strings::b2a_hex(partition.partition_key_end()),
          &json_tablet, &document.GetAllocator());
      rapidjson::Value json_leader(rapidjson::kObjectType);
      AddStringField("uuid", leader_uuid, &json_leader, &document.GetAllocator());
      AddStringField("endpoint", leader_host_port, &json_leader, &document.GetAllocator());
      AddStringField(
          "role", PeerRole_Name(PeerRole::LEADER), &json_leader, &document.GetAllocator());
      json_tablet.AddMember(rapidjson::StringRef("leader"), json_leader, document.GetAllocator());
      if (followers) {
        rapidjson::Value json_followers(rapidjson::kArrayType);
        CHECK(json_followers.IsArray());
        for (const FollowerDetails &follower : follower_list) {
          rapidjson::Value json_follower(rapidjson::kObjectType);
          AddStringField("uuid", follower.uuid, &json_follower, &document.GetAllocator());
          AddStringField("endpoint", follower.host_port, &json_follower, &document.GetAllocator());
          AddStringField("role", follower.peer_role, &json_follower, &document.GetAllocator());
          json_followers.PushBack(json_follower, document.GetAllocator());
        }
        json_tablet.AddMember(
            rapidjson::StringRef("followers"), json_followers, document.GetAllocator());
      }
      json_tablets.PushBack(json_tablet, document.GetAllocator());
    } else {
      // Format partition keys as inclusive range [start, end] in hex format
      std::cout << tablet_uuid << kColumnSep
                << RightPadToWidth(partition_debug_string, kPartitionRangeColWidth) << kColumnSep
                << RightPadToWidth(leader_host_port, kLongColWidth) << kColumnSep << leader_uuid;
      if (followers) {
        std::cout << kColumnSep << follower_list_str;
      }
      std::cout << std::endl;
    }
  }

  if (json) {
    document.AddMember("tablets", json_tablets, document.GetAllocator());
    std::cout << common::PrettyWriteRapidJsonToString(document) << std::endl;
  }

  return Status::OK();
}

template <typename TableIdentifier>
struct TableTraits;

template <>
struct TableTraits<yb::client::YBTableName> {
  using TableIdentifier = yb::client::YBTableName;

  static Result<client::YBTableInfo> GetInfo(
      client::YBClient& client, const TableIdentifier& table_name) {
    return client.GetYBTableInfo(table_name);
  }

  static Status GetTablets(
      client::YBClient& client,
      const TableIdentifier& table_name,
      const int32_t max_tablets,
      std::vector<TabletId>& tablet_uuids,
      std::vector<master::TabletLocationsPB>* locations) {
    std::vector<string> ranges;
    return client.GetTablets(table_name, max_tablets, &tablet_uuids, &ranges, locations);
  }
};

template <>
struct TableTraits<TableId> {
  using TableIdentifier = TableId;

  static Result<client::YBTableInfo> GetInfo(
        client::YBClient& client, const TableIdentifier& table_id) {
    return client.GetYBTableInfoById(table_id, /* include_hidden = */ false);
  }

  static Status GetTablets(
      client::YBClient& client,
      const TableIdentifier& table_id,
      const int32_t max_tablets,
      std::vector<TabletId>& tablet_uuids,
      std::vector<master::TabletLocationsPB>* locations) {
    std::vector<std::string> ranges;
    return client.GetTabletsFromTableId(table_id, max_tablets, &tablet_uuids, &ranges, locations);
  }
};

template <typename TableIdentifier>
Status DoListTablets(
    client::YBClient& client, const TableIdentifier& table_identifier,
    int max_tablets, bool json, bool followers) {
  // Get table info (works for both regular tables and indexes) to access partition schema.
  const auto table_info = VERIFY_RESULT(
      TableTraits<TableIdentifier>::GetInfo(client, table_identifier));

  // Vector indexes are colocated on the indexed table tablets, so we need to list
  // the tablets of the indexed table.
  if (table_info.index_info && table_info.index_info->is_vector_index()) {
    const auto indexed_table_id = table_info.index_info->indexed_table_id();
    return DoListTablets(client, indexed_table_id, max_tablets, json, followers);
  }

  std::vector<TabletId> tablet_uuids;
  std::vector<master::TabletLocationsPB> locations;
  RETURN_NOT_OK(TableTraits<TableIdentifier>::GetTablets(
      client, table_identifier, max_tablets, tablet_uuids, &locations));

  return DoListTablets(table_info, tablet_uuids, locations, json, followers);
}

} // namespace

Status ClusterAdminClient::ListTablets(
    const YBTableName& table_name, int max_tablets, bool json, bool followers) {
  return DoListTablets(*yb_client_, table_name, max_tablets, json, followers);
}

Status ClusterAdminClient::GetTableTierInfo(const YBTableName& table_name) {
  std::vector<TabletId> tablet_uuids;
  std::vector<master::TabletLocationsPB> locations;
  RETURN_NOT_OK(TableTraits<YBTableName>::GetTablets(
      *yb_client_, table_name, 0 /* max_tablets: all */, tablet_uuids, &locations));

  const int kTierColWidth = 10;
  std::cout << RightPadToUuidWidth("Tablet-UUID") << kColumnSep
            << RightPadToUuidWidth("TS-UUID") << kColumnSep
            << RightPadToWidth("Role", kTierColWidth) << kColumnSep
            << RightPadToWidth("Tier", kTierColWidth) << kColumnSep
            << RightPadToWidth("Target", kTierColWidth) << kColumnSep << "Migration" << std::endl;
  size_t replicas = 0, on_target = 0, migrating = 0, failed = 0, untargeted = 0;
  for (size_t i = 0; i < tablet_uuids.size(); ++i) {
    for (const auto& replica : locations[i].replicas()) {
      ++replicas;
      // No tier while the replica straddles two: a migration is moving its files.
      const auto tier = replica.has_current_storage_tier() ? replica.current_storage_tier() : "-";
      std::string target = "-";
      std::string migration = "-";
      if (replica.has_target_storage_tier()) {
        target = replica.target_storage_tier();
        migration = tserver::TierMigrationStatusPB::State_Name(replica.tier_migration_state());
        if (replica.tier_migration_state() == tserver::TierMigrationStatusPB::FAILED) {
          ++failed;
        } else if (replica.current_storage_tier() == target) {
          ++on_target;
        } else {
          ++migrating;
        }
      } else {
        ++untargeted;
      }
      std::cout << tablet_uuids[i] << kColumnSep
                << replica.ts_info().permanent_uuid() << kColumnSep
                << RightPadToWidth(PeerRole_Name(replica.role()), kTierColWidth) << kColumnSep
                << RightPadToWidth(tier, kTierColWidth) << kColumnSep
                << RightPadToWidth(target, kTierColWidth) << kColumnSep << migration << std::endl;
    }
  }
  std::cout << replicas << " replica(s): " << on_target << " on their target tier, " << migrating
            << " migrating, " << failed << " failed, " << untargeted << " without a target"
            << std::endl;
  return Status::OK();
}

Status ClusterAdminClient::LaunchBackfillIndexForTable(const YBTableName& table_name) {
  master::LaunchBackfillIndexForTableRequestPB req;
  table_name.SetIntoTableIdentifierPB(req.mutable_table_identifier());
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterDdlProxy::LaunchBackfillIndexForTable, *master_ddl_proxy_, req));
  if (resp.has_error()) {
    return STATUS(RemoteError, resp.error().DebugString());
  }
  return Status::OK();
}

Status ClusterAdminClient::ReleaseObjectLocksGlobal(
    const TransactionId& txn_id, uint32_t subtxn_id) {
  master::ReleaseObjectLocksGlobalRequestPB req;
  req.set_txn_id(txn_id.data(), txn_id.size());
  if (subtxn_id != 0) {
    req.set_subtxn_id(subtxn_id);
  }
  req.set_wait_for_completion(true);
  const auto resp = VERIFY_RESULT(
      InvokeRpc(&master::MasterDdlProxy::ReleaseObjectLocksGlobal, *master_ddl_proxy_, req));
  if (resp.has_error()) {
    return STATUS(RemoteError, resp.error().DebugString());
  }
  return Status::OK();
}

Status ClusterAdminClient::ListPerTabletTabletServers(const TabletId& tablet_id) {
  master::GetTabletLocationsRequestPB req;
  req.add_tablet_ids(tablet_id);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClientProxy::GetTabletLocations, *master_client_proxy_, req));

  if (resp.tablet_locations_size() != 1) {
    if (resp.tablet_locations_size() > 0) {
      std::cerr << "List of all incorrect locations - " << resp.tablet_locations_size()
                << " : " << endl;
      const auto limit = std::min(resp.tablet_locations_size(), MAX_NUM_ELEMENTS_TO_SHOW_ON_ERROR);
      for (int i = 0; i < limit; ++i) {
        std::cerr << i << " : " << resp.tablet_locations(i).DebugString();
      }
      std::cerr << endl;
    }
    return STATUS_FORMAT(IllegalState,
                         "Incorrect number of locations $0 for tablet $1.",
                         resp.tablet_locations_size(), tablet_id);
  }

  TabletLocationsPB locs = resp.tablet_locations(0);
  if (!locs.replicas().empty()) {
    cout << RightPadToUuidWidth("Server UUID") << kColumnSep
         << RightPadToWidth(kRpcHostPortHeading, kHostPortColWidth) << kColumnSep
         << "Role" << endl;
  }
  for (const auto& replica : locs.replicas()) {
    cout << replica.ts_info().permanent_uuid() << kColumnSep
         << RightPadToWidth(HostPortPBToString(replica.ts_info().private_rpc_addresses(0)),
                            kHostPortColWidth) << kColumnSep
         << PBEnumToString(replica.role()) << endl;
  }

  return Status::OK();
}

Status ClusterAdminClient::DeleteTable(const YBTableName& table_name) {
  RETURN_NOT_OK(yb_client_->DeleteTable(table_name));
  cout << "Deleted table " << table_name.ToString() << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteTableById(const TableId& table_id) {
  RETURN_NOT_OK(yb_client_->DeleteTable(table_id));
  cout << "Deleted table " << table_id << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteIndex(const YBTableName& table_name) {
  YBTableName indexed_table_name;
  RETURN_NOT_OK(yb_client_->DeleteIndexTable(table_name, &indexed_table_name));
  cout << "Deleted index " << table_name.ToString() << " from table " <<
      indexed_table_name.ToString() << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteIndexById(const TableId& table_id) {
  YBTableName indexed_table_name;
  RETURN_NOT_OK(yb_client_->DeleteIndexTable(table_id, &indexed_table_name));
  cout << "Deleted index " << table_id << " from table " <<
      indexed_table_name.ToString() << endl;
  return Status::OK();
}

Status ClusterAdminClient::ListAllNamespaces(bool include_nonrunning) {
  cout << "name | UUID | language | state | colocated" << endl << endl;
  const auto namespaces = VERIFY_RESULT_REF(GetNamespaceMap(include_nonrunning));
  const auto list_namespaces = [&] (bool for_system_namespace) -> void {
    cout << (for_system_namespace ? "System Namespaces:" : "User Namespaces:") << endl;
    for (const auto& namespace_info_pair : namespaces) {
      const auto namespace_info = namespace_info_pair.second;
      if (for_system_namespace == master::IsSystemNamespace(namespace_info.id.name())) {
        cout << namespace_info.id.name()
        << " " << namespace_info.id.id()
        << " " << DatabasePrefix(namespace_info.id.database_type())
        << " " << SysNamespaceEntryPB_State_Name(namespace_info.state)
        << " " << (namespace_info.colocated ? "true" : "false")
        << endl;
      }
    }
  };

  list_namespaces(false /* for_system_namespace */);
  cout << endl;
  list_namespaces(true /* for_system_namespace */);
  return Status::OK();
}

Status ClusterAdminClient::DeleteNamespace(const TypedNamespaceName& namespace_name) {
  RETURN_NOT_OK(yb_client_->DeleteNamespace(namespace_name.name, namespace_name.db_type));
  cout << "Deleted namespace " << namespace_name.name << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteNamespaceById(const NamespaceId& namespace_id) {
  RETURN_NOT_OK(yb_client_->DeleteNamespace(
      std::string() /* name */, std::nullopt /* database type */, namespace_id));
  cout << "Deleted namespace " << namespace_id << endl;
  return Status::OK();
}

Status ClusterAdminClient::ListTabletsForTabletServer(const PeerId& ts_uuid) {
  auto ts_addr = VERIFY_RESULT(GetFirstRpcAddressForTS(ts_uuid));

  TabletServerServiceProxy ts_proxy(proxy_cache_.get(), ts_addr);

  const auto resp = VERIFY_RESULT(InvokeRpc(
      &TabletServerServiceProxy::ListTabletsForTabletServer, ts_proxy,
      tserver::ListTabletsForTabletServerRequestPB()));

  cout << RightPadToWidth("Table name", kTableNameColWidth) << kColumnSep
       << RightPadToUuidWidth("Tablet ID") << kColumnSep
       << "Is Leader" << kColumnSep
       << "State" << kColumnSep
       << "Num SST Files" << kColumnSep
       << "Num Log Segments" << kColumnSep
       << "Num Memtables (Intents/Regular)" << endl;
  for (const auto& entry : resp.entries()) {
    cout << RightPadToWidth(entry.table_name(), kTableNameColWidth) << kColumnSep
         << RightPadToUuidWidth(entry.tablet_id()) << kColumnSep
         << entry.is_leader() << kColumnSep
         << PBEnumToString(entry.state()) << kColumnSep
         << entry.num_sst_files() << kColumnSep
         << entry.num_log_segments() << kColumnSep
         << entry.num_memtables_intents() << "/" << entry.num_memtables_regular() << endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::SetLoadBalancerEnabled(bool is_enabled) {
  const auto list_resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::ListMasters, *master_cluster_proxy_,
      ListMastersRequestPB()));

  master::ChangeLoadBalancerStateRequestPB req;
  req.set_is_enabled(is_enabled);
  for (const auto& master : list_resp.masters()) {

    if (master.role() == PeerRole::LEADER) {
      RETURN_NOT_OK(InvokeRpc(
          &master::MasterClusterProxy::ChangeLoadBalancerState, *master_cluster_proxy_,
          req));
    } else {
      const auto hp_pb = SelectServerAddress(master.registration());
      SCHECK_FORMAT(
          !hp_pb.host().empty(), NotFound, "Master $0 has no RPC address registered",
          master.instance_id().permanent_uuid());

      master::MasterClusterProxy proxy(proxy_cache_.get(), HostPortFromPB(hp_pb));
      RETURN_NOT_OK(InvokeRpc(
          &master::MasterClusterProxy::ChangeLoadBalancerState, proxy, req));
    }
  }

  return Status::OK();
}

Status ClusterAdminClient::GetLoadBalancerState() {
  const auto list_resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterClusterProxy::ListMasters, *master_cluster_proxy_,
      ListMastersRequestPB()));

  if (list_resp.has_error()) {
    LOG(ERROR) << "Error: querying leader master for live master info : "
               << list_resp.error().DebugString() << endl;
    return STATUS(RemoteError, list_resp.error().DebugString());
  }

  cout << RightPadToUuidWidth("Master UUID") << kColumnSep
       << RightPadToWidth(kRpcHostPortHeading, kHostPortColWidth) << kColumnSep
       << RightPadToWidth("State", kSmallColWidth) << kColumnSep
       << RightPadToWidth("Role", kSmallColWidth) << kColumnSep
       << "Load Balancer State" << endl;


  master::GetLoadBalancerStateRequestPB req;
  master::GetLoadBalancerStateResponsePB resp;
  string error;
  for (const auto& master : list_resp.masters()) {
    error.clear();
    master::MasterClusterProxy* proxy = nullptr;
    std::unique_ptr<master::MasterClusterProxy> follower_proxy;
    if (master.role() == PeerRole::LEADER) {
      proxy = master_cluster_proxy_.get();
    } else {
      const auto hp_pb = SelectServerAddress(master.registration());
      if (hp_pb.host().empty()) {
        error = "No RPC address registered with the Master";
      } else {
        follower_proxy = std::make_unique<master::MasterClusterProxy>(
            proxy_cache_.get(), HostPortFromPB(hp_pb));
        proxy = follower_proxy.get();
      }
    }
    if (proxy != nullptr) {
      auto result = InvokeRpc(&master::MasterClusterProxy::GetLoadBalancerState, *proxy, req);
      if (!result) {
        error = result.ToString();
      } else {
        resp = *result;
        if (!resp.has_error()) {
          error = resp.error().status().message();
        }
      }
    }
    const auto master_reg = master.has_registration() ? &master.registration() : nullptr;
    cout << (master.has_instance_id() ? master.instance_id().permanent_uuid()
                                      : RightPadToUuidWidth("UNKNOWN_UUID")) << kColumnSep;
    cout << RightPadToWidth(
        master_reg ? FormatFirstHostPort(master_reg->private_rpc_addresses())
                   : "UNKNOWN", kHostPortColWidth)
         << kColumnSep;
    cout << RightPadToWidth((master.has_error() ?
                             PBEnumToString(master.error().code()) : "ALIVE"), kSmallColWidth)
         << kColumnSep;
    cout << RightPadToWidth((master.has_role() ?
                             PBEnumToString(master.role()) : "UNKNOWN"), kSmallColWidth)
         << kColumnSep;
    cout << (!error.empty() ? "Error: " + error : (resp.is_enabled() ? "ENABLED" : "DISABLED"))
         << std::endl;
  }

  return Status::OK();
}

namespace {

auto StringifyIndexes(bool add_indexes, bool add_vector_indexes) {
  std::vector<std::string> indexes;
  indexes.reserve(add_indexes + add_vector_indexes);
  if (add_indexes) {
    indexes.push_back("indexes");
  }
  if (add_vector_indexes) {
    indexes.push_back("vector indexes");
  }
  return indexes;
}

void ReportFlushedOrCompacted(
    const std::string& tables_info, bool add_indexes, bool add_vector_indexes, bool is_compaction) {
  std::cout << (is_compaction ? "Compacted" : "Flushed") << " " << tables_info << " tables";
  if (auto indexes = StringifyIndexes(add_indexes, add_vector_indexes); !indexes.empty()) {
    std::cout << " and associated " << JoinStrings(indexes, " and ");
  }
  std::cout << "." << std::endl;
}

} // namespace

Status ClusterAdminClient::FlushTables(
    const std::vector<YBTableName>& table_names, MonoDelta timeout, bool add_indexes) {
  RETURN_NOT_OK(yb_client_->FlushTables(table_names, timeout, add_indexes));
  ReportFlushedOrCompacted(
      yb::ToString(table_names), add_indexes,
      /* add_vector_indexes = */ false, /* is_compaction = */ false);
  return Status::OK();
}

Status ClusterAdminClient::FlushTablesById(
    const TableIds& table_ids, MonoDelta timeout, bool add_indexes) {
  RETURN_NOT_OK(yb_client_->FlushTables(table_ids, timeout, add_indexes));
  ReportFlushedOrCompacted(
      yb::ToString(table_ids), add_indexes,
      /* add_vector_indexes = */ false, /* is_compaction = */ false);
  return Status::OK();
}

Status ClusterAdminClient::CompactTables(
    const std::vector<YBTableName>& table_names, MonoDelta timeout,
    bool add_indexes, bool add_vector_indexes) {
  RETURN_NOT_OK(yb_client_->CompactTables(table_names, timeout, add_indexes, add_vector_indexes));
  ReportFlushedOrCompacted(
      yb::ToString(table_names), add_indexes, add_vector_indexes, /* is_compaction = */ true);
  return Status::OK();
}

Status ClusterAdminClient::CompactTablesById(
    const TableIds& table_ids, MonoDelta timeout,
    bool add_indexes, bool add_vector_indexes) {
  RETURN_NOT_OK(yb_client_->CompactTables(table_ids, timeout, add_indexes, add_vector_indexes));
  ReportFlushedOrCompacted(
      yb::ToString(table_ids), add_indexes, add_vector_indexes, /* is_compaction = */ true);
  return Status::OK();
}

Status ClusterAdminClient::CompactionStatus(const YBTableName& table_name, bool show_tablets) {
  const auto compaction_status =
      VERIFY_RESULT(yb_client_->GetCompactionStatus(table_name, show_tablets));

  const auto ShowTablets = [&compaction_status]() {
    std::map<TabletServerId, std::vector<client::TabletReplicaFullCompactionStatus>>
        replica_statuses;
    for (const auto& replica_status : compaction_status.replica_statuses) {
      replica_statuses[replica_status.ts_id].push_back(replica_status);
    }

    for (const auto& [ts_id, statuses] : replica_statuses) {
      cout << "tserver uuid: " << ts_id << endl
           << " tablet id | full compaction state | last full compaction completion time" << endl
           << endl;
      for (const auto& status : statuses) {
        cout << " " << status.tablet_id << " ";
        if (status.full_compaction_state == tablet::FULL_COMPACTION_STATE_UNKNOWN) {
          cout << "UNKNOWN" << endl;
          continue;
        }
        cout << tablet::FullCompactionState_Name(status.full_compaction_state) << " ";
        if (status.last_full_compaction_time.ToUint64() == 0) {
          cout << "never been full compacted" << endl;
        } else {
          cout << HybridTimeToString(status.last_full_compaction_time) << endl;
        }
      }
      cout << endl;
    }
  };

  switch (compaction_status.full_compaction_state) {
    case tablet::FULL_COMPACTION_STATE_UNKNOWN:
      cout << "Compaction status unavailable. Waiting for heartbeats" << endl;
      break;
    case tablet::COMPACTING:
      cout << "A full compaction is currently ongoing" << endl;
      break;
    case tablet::IDLE:
      cout << "No full compaction taking place" << endl;
      break;
  }

  if (show_tablets) {
    cout << endl;
    ShowTablets();
  }

  if (compaction_status.full_compaction_state == tablet::COMPACTING ||
      compaction_status.full_compaction_state == tablet::IDLE) {
    if (compaction_status.last_full_compaction_time.ToUint64() == 0) {
      cout << "A full compaction has never been completed" << endl;
    } else {
      cout << "Last full compaction completion time: "
           << HybridTimeToString(compaction_status.last_full_compaction_time) << endl;
    }
  }

  if (compaction_status.last_request_time.ToUint64() == 0) {
    cout << "An admin compaction has never been requested" << endl;
  } else {
    cout << "Last admin compaction request time: "
         << HybridTimeToString(compaction_status.last_request_time) << endl;
  }
  return Status::OK();
}


Status ClusterAdminClient::FlushSysCatalog(bool all_peers) {
  master::FlushSysCatalogRequestPB req;
  auto invoke_flush_rpc = [this, &req](const HostPort& hp) {
    master::MasterAdminProxy proxy(proxy_cache_.get(), hp);
    auto res = InvokeRpc(
        &master::MasterAdminProxy::FlushSysCatalog, proxy, req);
    return res.ok() ? Status::OK() : res.status();
  };
  if (all_peers) {
    return InvokeRpcOnAllMasters(invoke_flush_rpc, "flush_sys_catalog");
  }
  return invoke_flush_rpc(leader_addr_);
}

Status ClusterAdminClient::CompactSysCatalog(bool all_peers) {
  master::CompactSysCatalogRequestPB req;
  auto invoke_compact_rpc = [this, &req](const HostPort& hp) {
    master::MasterAdminProxy proxy(proxy_cache_.get(), hp);
    auto res = InvokeRpc(
        &master::MasterAdminProxy::CompactSysCatalog, proxy, req);
    return res.ok() ? Status::OK() : res.status();
  };
  if (all_peers) {
    return InvokeRpcOnAllMasters(invoke_compact_rpc, "compact_sys_catalog");
  }
  return invoke_compact_rpc(leader_addr_);
}


Status ClusterAdminClient::WaitUntilMasterLeaderReady() {
  for (int iter = 0; iter < kNumberOfTryouts; ++iter) {
    const auto res_leader_ready = VERIFY_RESULT(InvokeRpcNoResponseCheck(
        &master::MasterClusterProxy::IsMasterLeaderServiceReady,
        *master_cluster_proxy_,  master::IsMasterLeaderReadyRequestPB(),
        "MasterServiceImpl::IsMasterLeaderServiceReady call failed."));
    if (!res_leader_ready.has_error()) {
      return Status::OK();
    }
    sleep(kSleepTimeSec);
  }
  return STATUS(TimedOut, "ClusterAdminClient::WaitUntilMasterLeaderReady timed out.");
}

Status ClusterAdminClient::AddReadReplicaPlacementInfo(
    const string& placement_info, int replication_factor, const std::string& optional_uuid) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");

  // Get the cluster config from the master leader.
  auto resp_cluster_config = VERIFY_RESULT(GetMasterClusterConfig());

  auto* cluster_config = resp_cluster_config.mutable_cluster_config();
  if (cluster_config->replication_info().read_replicas_size() > 0) {
    return STATUS(InvalidCommand, "Already have a read replica placement, cannot add another.");
  }
  auto* read_replica_config = cluster_config->mutable_replication_info()->add_read_replicas();

  // If optional_uuid is set, make that the placement info, otherwise generate a random one.
  string uuid_str = optional_uuid;
  if (optional_uuid.empty()) {
    uuid_str = RandomHumanReadableString(16);
  }
  read_replica_config->set_num_replicas(replication_factor);
  read_replica_config->set_placement_uuid(uuid_str);

  // Fill in the placement info with new stuff.
  RETURN_NOT_OK(FillPlacementInfo(read_replica_config, placement_info));

  master::ChangeMasterClusterConfigRequestPB req_new_cluster_config;

  *req_new_cluster_config.mutable_cluster_config() = *cluster_config;

  RETURN_NOT_OK(InvokeRpc(&master::MasterClusterProxy::ChangeMasterClusterConfig,
                          *master_cluster_proxy_, req_new_cluster_config,
                          "MasterServiceImpl::ChangeMasterClusterConfig call failed."));

  LOG(INFO) << "Created read replica placement with uuid: " << uuid_str;
  return Status::OK();
}

Status ClusterAdminClient::ModifyReadReplicaPlacementInfo(
    const std::string& placement_uuid, const std::string& placement_info, int replication_factor) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");

  // Get the cluster config from the master leader.
  auto master_resp = VERIFY_RESULT(GetMasterClusterConfig());
  auto* cluster_config = master_resp.mutable_cluster_config();

  auto* replication_info = cluster_config->mutable_replication_info();
  if (replication_info->read_replicas_size() == 0) {
    return STATUS(InvalidCommand, "No read replica placement info to modify.");
  }

  auto* read_replica_config = replication_info->mutable_read_replicas(0);

  std::string config_placement_uuid;
  if (placement_uuid.empty())  {
    // If there is no placement_uuid set, use the existing uuid.
    config_placement_uuid = read_replica_config->placement_uuid();
  } else {
    // Otherwise, use the passed in value.
    config_placement_uuid = placement_uuid;
  }

  read_replica_config->Clear();

  read_replica_config->set_num_replicas(replication_factor);
  read_replica_config->set_placement_uuid(config_placement_uuid);
  RETURN_NOT_OK(FillPlacementInfo(read_replica_config, placement_info));

  master::ChangeMasterClusterConfigRequestPB req_new_cluster_config;

  *req_new_cluster_config.mutable_cluster_config() = *cluster_config;

  RETURN_NOT_OK(InvokeRpc(&master::MasterClusterProxy::ChangeMasterClusterConfig,
                          *master_cluster_proxy_, req_new_cluster_config,
                          "MasterServiceImpl::ChangeMasterClusterConfig call failed."));

  LOG(INFO) << "Changed read replica placement.";
  return Status::OK();
}

Status ClusterAdminClient::DeleteReadReplicaPlacementInfo() {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");

  auto master_resp = VERIFY_RESULT(GetMasterClusterConfig());
  auto* cluster_config = master_resp.mutable_cluster_config();

  auto* replication_info = cluster_config->mutable_replication_info();
  if (replication_info->read_replicas_size() == 0) {
    return STATUS(InvalidCommand, "No read replica placement info to delete.");
  }

  replication_info->clear_read_replicas();

  master::ChangeMasterClusterConfigRequestPB req_new_cluster_config;

  *req_new_cluster_config.mutable_cluster_config() = *cluster_config;

  RETURN_NOT_OK(InvokeRpc(&master::MasterClusterProxy::ChangeMasterClusterConfig,
                          *master_cluster_proxy_, req_new_cluster_config,
                          "MasterServiceImpl::ChangeMasterClusterConfig call failed."));

  LOG(INFO) << "Deleted read replica placement.";
  return Status::OK();
}

Status ClusterAdminClient::FillPlacementInfo(
    PlacementInfoPB* placement_info_pb, const string& placement_str) {
  placement_info_pb->clear_placement_blocks();

  std::vector<std::string> placement_info_splits = strings::Split(
      placement_str, ",");
  // It is possible that placement_info_splits is empty, that is ok.
  // It just means we have no placement constraints on the total num replicas.

  struct ReplicaLimits {
    int64_t min_num_replicas = 0;
    std::optional<int64_t> max_num_replicas = 0;
  };
  std::unordered_map<std::string, ReplicaLimits> placement_to_replica_limits;
  for (auto& placement_info_split : placement_info_splits) {
    StripWhiteSpace(&placement_info_split);
    if (placement_info_split.empty()) {
      continue;
    }

    std::vector<std::string> placement_block_split =
        strings::Split(placement_info_split, ":", strings::AllowEmpty());

    if (placement_block_split.empty() || placement_block_split.size() > 3 ||
        std::any_of(
            placement_block_split.begin(), placement_block_split.end(),
            [](const auto& component) { return component.empty(); })) {
      return STATUS(
          InvalidCommand,
          "Each placement block must be of the form "
          "'cloud.region.zone[:min_replica_count[:max_replica_count]]'. "
          "Invalid placement block: " + placement_info_split);
    }

    int min_replicas = 1;
    if (placement_block_split.size() >= 2) {
      min_replicas = VERIFY_RESULT(CheckedStoi(placement_block_split[1]));
    }
    std::optional<int64_t> max_replicas;
    if (placement_block_split.size() == 3) {
      max_replicas = VERIFY_RESULT(CheckedStoi(placement_block_split[2]));
    }

    auto& replica_limits = placement_to_replica_limits[placement_block_split[0]];
    replica_limits.min_num_replicas += min_replicas;
    if (replica_limits.max_num_replicas && max_replicas) {
      *replica_limits.max_num_replicas += *max_replicas;
    } else {
      replica_limits.max_num_replicas.reset();
    }
  }

  for (const auto& [placement_block, replica_limits] : placement_to_replica_limits) {
    if (replica_limits.min_num_replicas < std::numeric_limits<int32_t>::min() ||
        replica_limits.min_num_replicas > std::numeric_limits<int32_t>::max()) {
      return STATUS_FORMAT(
          InvalidCommand, "Aggregated min replica count is out of range for placement block $0",
          placement_block);
    }
    if (replica_limits.max_num_replicas &&
        (*replica_limits.max_num_replicas < std::numeric_limits<int32_t>::min() ||
         *replica_limits.max_num_replicas > std::numeric_limits<int32_t>::max())) {
      return STATUS_FORMAT(
          InvalidCommand, "Aggregated max replica count is out of range for placement block $0",
          placement_block);
    }
    std::vector<std::string> blocks = strings::Split(placement_block, ".",
                                                    strings::AllowEmpty());
    auto* pb = placement_info_pb->add_placement_blocks();

    const std::string kDeprecationWarning = yb::Format(
      "All fields cloud/region/zone of the placement should be specified. "
      "To indicate that any region/zone is acceptable, use the wildcard "
      "placement $0. Omitting region/zone fields to indicate wildcard "
      "placement is deprecated and will not be supported in the future.",
      TablespaceParser::kWildcardPlacement
    );

    LOG_IF(WARNING, blocks.size() < 3) << kDeprecationWarning;

    if (blocks.empty() || blocks[0].empty() || blocks[0] == TablespaceParser::kWildcardPlacement) {
        return STATUS(InvalidCommand,
        "Cloud placement cannot be empty or wildcard. "
        "Invalid placement block: " + placement_block);
    }

    pb->mutable_cloud_info()->set_placement_cloud(blocks[0]);

    if (blocks.size() <= 1 || blocks[1].empty() ||
          blocks.size() <= 2 || blocks[2].empty()) {
      LOG(WARNING) << kDeprecationWarning << ". Placement block: " << placement_block;
    }

    if (blocks.size() > 1 && !blocks[1].empty() &&
          blocks[1] != TablespaceParser::kWildcardPlacement ) {
      pb->mutable_cloud_info()->set_placement_region(blocks[1]);
    }

    if (blocks.size() > 2 && !blocks[2].empty() &&
          blocks[2] != TablespaceParser::kWildcardPlacement) {
      pb->mutable_cloud_info()->set_placement_zone(blocks[2]);
    }

    pb->set_min_num_replicas(static_cast<int32_t>(replica_limits.min_num_replicas));
    if (replica_limits.max_num_replicas) {
      pb->set_max_num_replicas(static_cast<int32_t>(*replica_limits.max_num_replicas));
    }
  }

  // Explicit maxima require unambiguously attributing each tserver to one placement block, so
  // they cannot be combined with wildcard (partially-specified) blocks anywhere in the placement.
  // The master rejects this as well (CatalogManagerUtil::ValidateMaxNumReplicasFields), but
  // failing here gives a friendlier error.
  if (PlacementInfoHasMaxNumReplicas(*placement_info_pb)) {
    for (const auto& block : placement_info_pb->placement_blocks()) {
      if (IsWildcardCloudInfo(block.cloud_info())) {
        return STATUS(InvalidCommand,
            "Max replica counts are not supported in combination with wildcard placements. "
            "Invalid placement block: " + block.cloud_info().ShortDebugString());
      }
    }
  }

  return Status::OK();
}

Status ClusterAdminClient::ModifyTablePlacementInfo(
    const YBTableName& table_name, const std::string& placement_info, int replication_factor,
    const std::string& optional_uuid) {

  YBTableName global_transactions(
      YQL_DATABASE_CQL, master::kSystemNamespaceName, kGlobalTransactionsTableName);
  if (table_name == global_transactions) {
    return STATUS(InvalidCommand, "Placement cannot be modified for the global transactions table");
  }

  PlacementInfoPB live_replicas;
  live_replicas.set_num_replicas(replication_factor);
  RETURN_NOT_OK(FillPlacementInfo(&live_replicas, placement_info));

  if (!optional_uuid.empty()) {
    // If we have a placement uuid, set it.
    live_replicas.set_placement_uuid(optional_uuid);
  }

  return yb_client_->ModifyTablePlacementInfo(table_name, std::move(live_replicas));
}

Status ClusterAdminClient::ModifyPlacementInfo(
    std::string placement_info, int replication_factor, const std::string& optional_uuid) {

  // Wait to make sure that master leader is ready.
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");

  // Get the cluster config from the master leader.
  auto resp_cluster_config = VERIFY_RESULT(GetMasterClusterConfig());

  // Create a new cluster config.
  master::ChangeMasterClusterConfigRequestPB req_new_cluster_config;
  master::SysClusterConfigEntryPB* sys_cluster_config_entry =
      resp_cluster_config.mutable_cluster_config();
  PlacementInfoPB* live_replicas =
      sys_cluster_config_entry->mutable_replication_info()->mutable_live_replicas();
  live_replicas->set_num_replicas(replication_factor);
  RETURN_NOT_OK(FillPlacementInfo(live_replicas, placement_info));

  if (!optional_uuid.empty()) {
    // If we have an optional uuid, set it.
    live_replicas->set_placement_uuid(optional_uuid);
  } else if (sys_cluster_config_entry->replication_info().live_replicas().has_placement_uuid()) {
    // Otherwise, if we have an existing placement uuid, use that.
    live_replicas->set_placement_uuid(
        sys_cluster_config_entry->replication_info().live_replicas().placement_uuid());
  }

  req_new_cluster_config.mutable_cluster_config()->CopyFrom(*sys_cluster_config_entry);

  RETURN_NOT_OK(InvokeRpc(
      &master::MasterClusterProxy::ChangeMasterClusterConfig, *master_cluster_proxy_,
      req_new_cluster_config, "MasterServiceImpl::ChangeMasterClusterConfig call failed."));

  LOG(INFO) << "Changed master cluster config.";
  return Status::OK();
}

Status ClusterAdminClient::ClearPlacementInfo() {
  // Wait to make sure that master leader is ready.
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");

  // Get the cluster config from the master leader.
  auto resp_cluster_config = VERIFY_RESULT(GetMasterClusterConfig());

  master::SysClusterConfigEntryPB* sys_cluster_config_entry =
      resp_cluster_config.mutable_cluster_config();
  sys_cluster_config_entry->clear_replication_info();

  master::ChangeMasterClusterConfigRequestPB req_new_cluster_config;
  req_new_cluster_config.mutable_cluster_config()->CopyFrom(*sys_cluster_config_entry);

  RETURN_NOT_OK(InvokeRpc(
      &master::MasterClusterProxy::ChangeMasterClusterConfig, *master_cluster_proxy_,
      req_new_cluster_config, "MasterServiceImpl::ChangeMasterClusterConfig call failed."));

  LOG(INFO) << "Cleared master placement info config";
  return Status::OK();
}

Status ClusterAdminClient::GetUniverseConfig() {
  const auto cluster_config = VERIFY_RESULT(GetMasterClusterConfig());
  std::string output;
  MessageToJsonString(cluster_config.cluster_config(), &output);
  cout << output << endl;
  return Status::OK();
}

Status ClusterAdminClient::GetXClusterConfig() {
  const auto xcluster_config = VERIFY_RESULT(GetMasterXClusterConfig());
  const auto cluster_config = VERIFY_RESULT(GetMasterClusterConfig());
  std::string producer_registry_output;
  std::string consumer_registry_output;
  MessageToJsonString(
      xcluster_config.xcluster_config().xcluster_producer_registry(), &producer_registry_output);
  MessageToJsonString(
      cluster_config.cluster_config().consumer_registry(), &consumer_registry_output);
  cout << Format(
              "{\"version\":$0,\"xcluster_producer_registry\":$1,\"consumer_"
              "registry\":$2}",
              xcluster_config.xcluster_config().version(), producer_registry_output,
              consumer_registry_output)
       << endl;
  return Status::OK();
}

Status ClusterAdminClient::GetYsqlCatalogVersion(const TypedNamespaceName& ns) {
  uint64_t version = 0;
  if (ns.name.empty()) {
    RETURN_NOT_OK(yb_client_->DEPRECATED_GetYsqlCatalogMasterVersion(&version));
  } else {
    SCHECK_EQ(
        ns.db_type, YQL_DATABASE_PGSQL, InvalidArgument,
        Format("Wrong database type: $0", YQLDatabase_Name(ns.db_type)));
    RETURN_NOT_OK(yb_client_->GetYsqlDBCatalogMasterVersion(ns.name, &version));
  }

  cout << "Version: "  << version << endl;
  return Status::OK();
}

Result<rapidjson::Document> ClusterAdminClient::DdlLog() {
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::DdlLogRequestPB req;
  master::DdlLogResponsePB resp;

  RETURN_NOT_OK(master_admin_proxy_->DdlLog(req, &resp, &rpc));

  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  rapidjson::Document result;
  result.SetObject();
  rapidjson::Value json_entries(rapidjson::kArrayType);
  for (const auto& entry : resp.entries()) {
    rapidjson::Value json_entry(rapidjson::kObjectType);
    AddStringField("table_type", TableType_Name(entry.table_type()), &json_entry,
                   &result.GetAllocator());
    AddStringField("namespace", entry.namespace_name(), &json_entry, &result.GetAllocator());
    AddStringField("table", entry.table_name(), &json_entry, &result.GetAllocator());
    AddStringField("action", entry.action(), &json_entry, &result.GetAllocator());
    AddStringField("time", HybridTimeToString(HybridTime(entry.time())),
                   &json_entry, &result.GetAllocator());
    json_entries.PushBack(json_entry, result.GetAllocator());
  }
  result.AddMember("log", json_entries, result.GetAllocator());
  return result;
}

Status ClusterAdminClient::UpgradeYsql(bool use_single_connection) {
  {
    master::IsInitDbDoneRequestPB req;
    auto res = InvokeRpc(
        &master::MasterAdminProxy::IsInitDbDone, *master_admin_proxy_, req);
    if (!res.ok()) {
      return res.status();
    }
    if (!res->done()) {
      cout << "Upgrade is not needed since YSQL is disabled" << endl;
      return Status::OK();
    }
    if (res->done() && res->has_error()) {
      return STATUS_FORMAT(IllegalState,
                           "YSQL is not ready, initdb finished with an error: $0",
                           res->error());
    }
    // Otherwise, we can proceed.
  }

  // Ask the master to forward the upgrade to ensure that the closest tserver is used
  master::ClientUpgradeYsqlRequestPB req;
  req.set_use_single_connection(use_single_connection);
  const auto resp_result = InvokeRpc(
      &master::MasterAdminProxy::ClientUpgradeYsql, *master_admin_proxy_, req);
  if (!resp_result.ok()) {
    return resp_result.status();
  }
  if (resp_result->has_error()) {
    return StatusFromPB(resp_result->error().status());
  }

  cout << "YSQL successfully upgraded to the latest version" << endl;
  return Status::OK();
}

Status ClusterAdminClient::StartYsqlMajorCatalogUpgrade() {
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::StartYsqlMajorCatalogUpgradeRequestPB req;
  master::StartYsqlMajorCatalogUpgradeResponsePB resp;
  RETURN_NOT_OK(master_admin_proxy_->StartYsqlMajorCatalogUpgrade(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  } else {
    std::cout << "YSQL major catalog upgrade started\n";
  }
  return Status::OK();
}

Result<IsOperationDoneResult> ClusterAdminClient::IsYsqlMajorCatalogUpgradeDone() {
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::IsYsqlMajorCatalogUpgradeDoneRequestPB req;
  master::IsYsqlMajorCatalogUpgradeDoneResponsePB resp;
  RETURN_NOT_OK(master_admin_proxy_->IsYsqlMajorCatalogUpgradeDone(req, &resp, &rpc));

  if (!resp.done()) {
    return IsOperationDoneResult::NotDone();
  }

  if (resp.has_error()) {
    return IsOperationDoneResult::Done(StatusFromPB(resp.error().status()));
  }
  return IsOperationDoneResult::Done();
}

Status ClusterAdminClient::WaitForYsqlMajorCatalogUpgrade() {
  for (;;) {
    auto result = IsYsqlMajorCatalogUpgradeDone();
    if (!result.ok()) {
      cout << "Failed to check if YSQL major catalog version upgrade is done: " << result.status()
           << std::endl;
    } else if (result->done()) {
      if (!result->status().ok()) {
        return result->status();
      }
      std::cout << "YSQL major catalog upgrade completed successfully\n";
      return Status::OK();
    }

    std::this_thread::sleep_for(1s);
  }
}

Status ClusterAdminClient::FinalizeYsqlMajorCatalogUpgrade() {
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::FinalizeYsqlMajorCatalogUpgradeRequestPB req;
  master::FinalizeYsqlMajorCatalogUpgradeResponsePB resp;
  RETURN_NOT_OK(master_admin_proxy_->FinalizeYsqlMajorCatalogUpgrade(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  } else {
    std::cout << "Finalize successful\n";
  }
  return Status::OK();
}

Status ClusterAdminClient::RollbackYsqlMajorCatalogVersion() {
  std::cout << "YSQL major catalog rollback started\n";
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::RollbackYsqlMajorCatalogVersionRequestPB req;
  master::RollbackYsqlMajorCatalogVersionResponsePB resp;
  RETURN_NOT_OK(master_admin_proxy_->RollbackYsqlMajorCatalogVersion(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  } else {
    std::cout << "YSQL major catalog rollback completed successfully\n";
  }
  return Status::OK();
}

Status ClusterAdminClient::GetYsqlMajorCatalogUpgradeState() {
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::GetYsqlMajorCatalogUpgradeStateRequestPB req;
  master::GetYsqlMajorCatalogUpgradeStateResponsePB resp;
  RETURN_NOT_OK(master_admin_proxy_->GetYsqlMajorCatalogUpgradeState(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  switch (resp.state()) {
    case master::YSQL_MAJOR_CATALOG_UPGRADE_UNINITIALIZED:
      // Bad enum, fail the call.
      break;
    case master::YSQL_MAJOR_CATALOG_UPGRADE_DONE:
      std::cout << "YSQL major catalog upgrade already completed, or is not required.\n";
      return Status::OK();
    case master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING:
      std::cout << "YSQL major catalog upgrade for YSQL major upgrade has not yet started.\n"
                   "Run `upgrade_ysql_major_version_catalog` to start the catalog upgrade\n";
      return Status::OK();
    case master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_ROLLBACK:
      std::cout << "YSQL major catalog upgrade failed.\n"
                   "Roll back the catalog upgrade using `rollback_ysql_major_version_catalog`. "
                   "After that you can either retry the catalog upgrade or roll back yb-masters to "
                   "the older version.\n";
      return Status::OK();
    case master::YSQL_MAJOR_CATALOG_UPGRADE_IN_PROGRESS:
      std::cout << "YSQL major catalog upgrade is in progress.\n";
      return Status::OK();
    case master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_FINALIZE_OR_ROLLBACK:
      std::cout << "YSQL major catalog awaiting finalization or rollback.\n";
      return Status::OK();
    case master::YSQL_MAJOR_CATALOG_UPGRADE_ROLLBACK_IN_PROGRESS:
      std::cout << "YSQL major catalog rollback is in progress.\n";
      return Status::OK();
  }

  return STATUS_FORMAT(IllegalState, "Unknown YSQL major upgrade state: $0", resp.state());
}

Status ClusterAdminClient::FinalizeUpgrade(bool use_single_connection) {
  RpcController rpc;
  rpc.set_timeout(timeout_);
  master::GetYsqlMajorCatalogUpgradeStateRequestPB req;
  master::GetYsqlMajorCatalogUpgradeStateResponsePB resp;
  RETURN_NOT_OK(master_admin_proxy_->GetYsqlMajorCatalogUpgradeState(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  if (resp.state() == master::YSQL_MAJOR_CATALOG_UPGRADE_PENDING_FINALIZE_OR_ROLLBACK) {
    std::cout << "Finalizing YSQL major catalog upgrade" << std::endl;
    RETURN_NOT_OK(FinalizeYsqlMajorCatalogUpgrade());
  } else {
    SCHECK_FORMAT(
        resp.state() == master::YSQL_MAJOR_CATALOG_UPGRADE_DONE, IllegalState,
        "Unexpected YSQL major version catalog upgrade state: $0",
        master::YsqlMajorCatalogUpgradeState_Name(resp.state()));
  }

  std::cout << std::endl << "Promoting auto flags" << std::endl;
  RETURN_NOT_OK(PromoteAutoFlags(ToString(AutoFlagClass::kExternal), /*force=*/false));

  std::cout << std::endl << "Upgrading YSQL" << std::endl;
  RETURN_NOT_OK(UpgradeYsql(use_single_connection));

  std::cout << std::endl << "Upgrade successfully finalized" << std::endl;

  return Status::OK();
}

Status ClusterAdminClient::ChangeBlacklist(const std::vector<HostPort>& servers, bool add,
    bool blacklist_leader) {
  auto config = VERIFY_RESULT(GetMasterClusterConfig());
  auto& cluster_config = *config.mutable_cluster_config();
  auto& blacklist = (blacklist_leader) ?
    *cluster_config.mutable_leader_blacklist() :
    *cluster_config.mutable_server_blacklist();
  std::vector<HostPort> result_blacklist;
  for (const auto& host : blacklist.hosts()) {
    const HostPort hostport(host.host(), host.port());
    if (std::find(servers.begin(), servers.end(), hostport) == servers.end()) {
      result_blacklist.emplace_back(host.host(), host.port());
    }
  }
  if (add) {
    result_blacklist.insert(result_blacklist.end(), servers.begin(), servers.end());
  }
  auto result_begin = result_blacklist.begin(), result_end = result_blacklist.end();
  std::sort(result_begin, result_end);
  result_blacklist.erase(std::unique(result_begin, result_end), result_end);
  blacklist.clear_hosts();
  for (const auto& hostport : result_blacklist) {
    auto& new_host = *blacklist.add_hosts();
    new_host.set_host(hostport.host());
    new_host.set_port(hostport.port());
  }
  master::ChangeMasterClusterConfigRequestPB req_new_cluster_config;
  req_new_cluster_config.mutable_cluster_config()->Swap(&cluster_config);
  return ResultToStatus(InvokeRpc(&master::MasterClusterProxy::ChangeMasterClusterConfig,
                                  *master_cluster_proxy_, req_new_cluster_config,
                                  "MasterServiceImpl::ChangeMasterClusterConfig call failed."));
}

Result<const master::NamespaceIdentifierPB&> ClusterAdminClient::GetNamespaceInfo(
    YQLDatabase db_type, const NamespaceName& namespace_name) {
  VLOG(1) << Format(
      "Resolving namespace id for '$0' of type '$1'", namespace_name, DatabasePrefix(db_type));
  for (const auto& item : VERIFY_RESULT_REF(GetNamespaceMap())) {
    const auto& namespace_info = item.second;
    if (namespace_info.id.database_type() == db_type &&
        namespace_name == namespace_info.id.name()) {
      return namespace_info.id;
    }
  }
  return STATUS_FORMAT(
      NotFound, "Namespace '$0' of type '$1' not found", namespace_name, DatabasePrefix(db_type));
}

Result<master::GetMasterClusterConfigResponsePB> ClusterAdminClient::GetMasterClusterConfig() {
  return InvokeRpc(&master::MasterClusterProxy::GetMasterClusterConfig,
                   *master_cluster_proxy_, master::GetMasterClusterConfigRequestPB(),
                   "MasterServiceImpl::GetMasterClusterConfig call failed.");
}

Result<master::GetMasterXClusterConfigResponsePB> ClusterAdminClient::GetMasterXClusterConfig() {
  return InvokeRpc(&master::MasterClusterProxy::GetMasterXClusterConfig,
                   *master_cluster_proxy_, master::GetMasterXClusterConfigRequestPB(),
                   "MasterServiceImpl::GetMasterXClusterConfig call failed.");
}

Status ClusterAdminClient::SplitTablet(const TabletId& tablet_id, int split_factor) {
  master::SplitTabletRequestPB req;
  req.set_tablet_id(tablet_id);
  if (split_factor > 1) {
    req.set_split_factor(split_factor);
  }

  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterAdminProxy::SplitTablet, *master_admin_proxy_, req));
  if (resp.has_error()) {
    std::cout << "Response: " << AsString(resp);
  } else {
    std::cout << "split_tablet \"" << tablet_id << "\" was sent asynchronously. "
                 "Check master logs for more details about the status of the task.";
  }
  std::cout << std::endl;
  return Status::OK();
}

Status ClusterAdminClient::DisableTabletSplitting(
    int64_t disable_duration_ms, const std::string& feature_name) {
  master::DisableTabletSplittingRequestPB req;
  req.set_disable_duration_ms(disable_duration_ms);
  req.set_feature_name(feature_name);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterAdminProxy::DisableTabletSplitting, *master_admin_proxy_, req));
  std::cout << "Response: " << AsString(resp) << std::endl;
  return Status::OK();
}

Status ClusterAdminClient::IsTabletSplittingComplete(bool wait_for_parent_deletion) {
  master::IsTabletSplittingCompleteRequestPB req;
  req.set_wait_for_parent_deletion(wait_for_parent_deletion);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterAdminProxy::IsTabletSplittingComplete, *master_admin_proxy_, req));
  std::cout << "Response: " << AsString(resp) << std::endl;
  return Status::OK();
}

Status ClusterAdminClient::CreateTransactionsStatusTable(const std::string& table_name) {
  return yb_client_->CreateTransactionsStatusTable(table_name);
}

Status ClusterAdminClient::AddTransactionStatusTablet(const TableId& table_id) {
  return yb_client_->AddTransactionStatusTablet(table_id);
}

template<class Response, class Request, class Object>
Result<Response> ClusterAdminClient::InvokeRpcNoResponseCheck(
    Status (Object::*func)(const Request&, Response*, rpc::RpcController*) const,
    const Object& obj, const Request& req, const char* error_message, const MonoDelta timeout) {
  rpc::RpcController rpc;
  rpc.set_timeout(timeout.Initialized() ? timeout : timeout_);
  Response response;
  auto result = (obj.*func)(req, &response, &rpc);
  if (error_message) {
    RETURN_NOT_OK_PREPEND(result, error_message);
  } else {
    RETURN_NOT_OK(result);
  }
  return std::move(response);
}

template<class Response, class Request, class Object>
Result<Response> ClusterAdminClient::InvokeRpc(
    Status (Object::*func)(const Request&, Response*, rpc::RpcController*) const,
    const Object& obj, const Request& req, const char* error_message, const MonoDelta timeout) {
  return ResponseResult(
      VERIFY_RESULT(InvokeRpcNoResponseCheck(func, obj, req, error_message, timeout)));
}

Result<const ClusterAdminClient::NamespaceMap&> ClusterAdminClient::GetNamespaceMap(
    bool include_nonrunning) {
  if (namespace_map_.empty()) {
    auto v = VERIFY_RESULT(
        yb_client_->ListNamespaces(client::IncludeNonrunningNamespaces(include_nonrunning)));
    for (auto& ns : v) {
      auto ns_id = ns.id.id();
      namespace_map_.emplace(std::move(ns_id), std::move(ns));
    }
  }
  return const_cast<const ClusterAdminClient::NamespaceMap&>(namespace_map_);
}

Result<TableNameResolver> ClusterAdminClient::BuildTableNameResolver(
    TableNameResolver::Values* tables) {
      const auto namespaces = VERIFY_RESULT(yb_client_->ListNamespaces());
      std::vector<master::NamespaceIdentifierPB> namespace_ids;
      for (const auto& ns : namespaces) {
        namespace_ids.push_back(ns.id);
      }
  return TableNameResolver(
      tables, VERIFY_RESULT(yb_client_->ListTables()), std::move(namespace_ids));
}

Result<ListSnapshotsResponsePB> ClusterAdminClient::ListSnapshots(
    const ListSnapshotsFlags& flags, const TxnSnapshotId& snapshot_id,
    bool prepare_for_backup, bool include_ddl_in_progress_tables) {
  ListSnapshotsResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    ListSnapshotsRequestPB req;
    if (!snapshot_id.IsNil()) {
      req.set_snapshot_id(snapshot_id.data(), snapshot_id.size());
    }
    req.set_list_deleted_snapshots(flags.Test(ListSnapshotsFlag::SHOW_DELETED));
    req.set_prepare_for_backup(prepare_for_backup);
    req.set_include_ddl_in_progress_tables(include_ddl_in_progress_tables);
    auto* flags_pb = req.mutable_detail_options();
    // Explicitly set all boolean fields as the defaults of this proto are inconsistent.
    if (flags.Test(ListSnapshotsFlag::SHOW_DETAILS)) {
      flags_pb->set_show_namespace_details(true);
      flags_pb->set_show_udtype_details(true);
      flags_pb->set_show_table_details(true);
      flags_pb->set_show_tablet_details(false);
    } else {
      flags_pb->set_show_namespace_details(false);
      flags_pb->set_show_udtype_details(false);
      flags_pb->set_show_table_details(false);
      flags_pb->set_show_tablet_details(false);
    }
    return master_backup_proxy_->ListSnapshots(req, &resp, rpc);
  }));
  return resp;
}

Status ClusterAdminClient::CreateSnapshot(
    const std::vector<YBTableName>& tables, std::optional<int32_t> retention_duration_hours,
    const bool add_indexes, const int flush_timeout_secs) {
  if (flush_timeout_secs > 0) {
    const auto status = FlushTables(
        tables, MonoDelta::FromSeconds(flush_timeout_secs), add_indexes);
    if (status.IsTimedOut()) {
      cout << status.ToString(false) << " (ignored)" << endl;
    } else if (!status.ok() && !status.IsNotFound()) {
      return status;
    }
  }

  CreateSnapshotResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    CreateSnapshotRequestPB req;
    for (const YBTableName& table_name : tables) {
      table_name.SetIntoTableIdentifierPB(req.add_tables());
    }

    req.set_add_indexes(add_indexes);
    req.set_add_ud_types(true);  // No-op for YSQL.
    if (retention_duration_hours && *retention_duration_hours <= 0) {
      req.set_retention_duration_hours(-1);
    } else if (retention_duration_hours) {
      req.set_retention_duration_hours(*retention_duration_hours);
    }
    return master_backup_proxy_->CreateSnapshot(req, &resp, rpc);
  }));

  cout << "Started snapshot creation: " << SnapshotIdToString(resp.snapshot_id()) << endl;
  return Status::OK();
}

Status ClusterAdminClient::CreateNamespaceSnapshot(
    const TypedNamespaceName& ns, std::optional<int32_t> retention_duration_hours,
    bool add_indexes) {
  ListTablesResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    ListTablesRequestPB req;

    req.mutable_namespace_()->set_name(ns.name);
    req.mutable_namespace_()->set_database_type(ns.db_type);
    req.set_exclude_system_tables(true);
    req.add_relation_type_filter(master::USER_TABLE_RELATION);
    if (add_indexes) {
      req.add_relation_type_filter(master::INDEX_TABLE_RELATION);
    }
    req.add_relation_type_filter(master::MATVIEW_TABLE_RELATION);
    return master_ddl_proxy_->ListTables(req, &resp, rpc);
  }));

  if (resp.tables_size() == 0) {
    return STATUS_FORMAT(InvalidArgument, "No tables found in namespace: $0", ns.name);
  }

  std::vector<YBTableName> tables(resp.tables_size());
  for (int i = 0; i < resp.tables_size(); ++i) {
    const auto& table = resp.tables(i);
    tables[i].set_table_id(table.id());
    tables[i].set_namespace_id(table.namespace_().id());
    if (!table.pgschema_name().empty()) {
      tables[i].set_pgschema_name(table.pgschema_name());
    }

    RSTATUS_DCHECK(
        table.relation_type() == master::USER_TABLE_RELATION ||
            table.relation_type() == master::INDEX_TABLE_RELATION ||
            table.relation_type() == master::MATVIEW_TABLE_RELATION,
        InternalError, Format("Invalid relation type: $0", table.relation_type()));
    RSTATUS_DCHECK_EQ(
        table.namespace_().name(), ns.name, InternalError,
        Format("Invalid namespace name: $0", table.namespace_().name()));
    RSTATUS_DCHECK_EQ(
        table.namespace_().database_type(), ns.db_type, InternalError,
        Format(
            "Invalid namespace type: $0",
            YQLDatabase_Name(table.namespace_().database_type())));
  }

  return CreateSnapshot(tables, retention_duration_hours, /* add_indexes */ false);
}

Result<ListSnapshotRestorationsResponsePB> ClusterAdminClient::ListSnapshotRestorations(
    const TxnSnapshotRestorationId& restoration_id) {
  master::ListSnapshotRestorationsResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    master::ListSnapshotRestorationsRequestPB req;
    if (restoration_id) {
      req.set_restoration_id(restoration_id.data(), restoration_id.size());
    }
    return master_backup_proxy_->ListSnapshotRestorations(req, &resp, rpc);
  }));
  return resp;
}

Result<rapidjson::Document> ClusterAdminClient::CreateSnapshotSchedule(
    const client::YBTableName& keyspace, MonoDelta interval, MonoDelta retention) {
  master::CreateSnapshotScheduleResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    master::CreateSnapshotScheduleRequestPB req;

    auto& options = *req.mutable_options();
    auto& filter_tables = *options.mutable_filter()->mutable_tables()->mutable_tables();
    keyspace.SetIntoTableIdentifierPB(filter_tables.Add());

    options.set_interval_sec(interval.ToSeconds());
    options.set_retention_duration_sec(retention.ToSeconds());
    return master_backup_proxy_->CreateSnapshotSchedule(req, &resp, rpc);
  }));

  rapidjson::Document document;
  document.SetObject();

  AddStringField(
      "schedule_id",
      VERIFY_RESULT(FullyDecodeSnapshotScheduleId(resp.snapshot_schedule_id())).ToString(),
      &document, &document.GetAllocator());
  return document;
}

Result<rapidjson::Document> ClusterAdminClient::ListSnapshotSchedules(
    const SnapshotScheduleId& schedule_id) {
  master::ListSnapshotSchedulesResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [this, &resp, &schedule_id](RpcController* rpc) {
    master::ListSnapshotSchedulesRequestPB req;
    if (schedule_id) {
      req.set_snapshot_schedule_id(schedule_id.data(), schedule_id.size());
    }
    return master_backup_proxy_->ListSnapshotSchedules(req, &resp, rpc);
  }));

  rapidjson::Document result;
  result.SetObject();
  rapidjson::Value json_schedules(rapidjson::kArrayType);
  for (const auto& schedule : resp.schedules()) {
    json_schedules.PushBack(
        VERIFY_RESULT(SnapshotScheduleInfoToJson(schedule, &result.GetAllocator())),
        result.GetAllocator());
  }
  result.AddMember("schedules", json_schedules, result.GetAllocator());
  return result;
}

Result<rapidjson::Document> ClusterAdminClient::DeleteSnapshotSchedule(
    const SnapshotScheduleId& schedule_id) {
  master::DeleteSnapshotScheduleResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [this, &resp, &schedule_id](RpcController* rpc) {
    master::DeleteSnapshotScheduleRequestPB req;
    req.set_snapshot_schedule_id(schedule_id.data(), schedule_id.size());

    return master_backup_proxy_->DeleteSnapshotSchedule(req, &resp, rpc);
  }));

  rapidjson::Document document;
  document.SetObject();
  AddStringField("schedule_id", schedule_id.ToString(), &document, &document.GetAllocator());
  return document;
}

Result<rapidjson::Document> ClusterAdminClient::RestoreSnapshotSchedule(
    const SnapshotScheduleId& schedule_id, HybridTime restore_at) {
  auto deadline = CoarseMonoClock::now() + timeout_;

  RpcController rpc;
  rpc.set_deadline(deadline);
  master::RestoreSnapshotScheduleRequestPB req;
  req.set_snapshot_schedule_id(schedule_id.data(), schedule_id.size());
  req.set_restore_ht(restore_at.ToUint64());

  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterBackupProxy::RestoreSnapshotSchedule, *master_backup_proxy_, req,
      Format("Failed to restore snapshot from schedule: $0", schedule_id.ToString()).c_str()));

  auto snapshot_id = VERIFY_RESULT(FullyDecodeTxnSnapshotId(resp.snapshot_id()));
  auto restoration_id = VERIFY_RESULT(FullyDecodeTxnSnapshotRestorationId(resp.restoration_id()));

  rapidjson::Document document;
  document.SetObject();

  AddStringField("snapshot_id", snapshot_id.ToString(), &document, &document.GetAllocator());
  AddStringField("restoration_id", restoration_id.ToString(), &document, &document.GetAllocator());

  return document;
}

Result<rapidjson::Document> ClusterAdminClient::CloneNamespace(
    const TypedNamespaceName& source_namespace, const string& target_namespace_name,
    HybridTime restore_at) {
  auto deadline = CoarseMonoClock::now() + timeout_;

  RpcController rpc;
  rpc.set_deadline(deadline);
  master::CloneNamespaceRequestPB req;
  master::NamespaceIdentifierPB source_namespace_identifier;
  source_namespace_identifier.set_name(source_namespace.name);
  source_namespace_identifier.set_database_type(source_namespace.db_type);
  *req.mutable_source_namespace() = source_namespace_identifier;
  req.set_target_namespace_name(target_namespace_name);
  req.set_restore_ht(restore_at.ToUint64());

  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterBackupProxy::CloneNamespace, *master_backup_proxy_, req,
      Format("Failed to clone namespace $0", source_namespace.name).c_str()));

  rapidjson::Document document;
  document.SetObject();
  AddStringField(
      "source_namespace_id", resp.source_namespace_id(), &document, &document.GetAllocator());
  AddStringField("seq_no", std::to_string(resp.seq_no()), &document, &document.GetAllocator());
  return document;
}

Result<rapidjson::Document> ClusterAdminClient::ListClones(
    const NamespaceId& source_namespace_id, std::optional<uint32_t> seq_no) {
  auto deadline = CoarseMonoClock::now() + timeout_;

  RpcController rpc;
  rpc.set_deadline(deadline);
  master::ListClonesRequestPB req;
  req.set_source_namespace_id(source_namespace_id);
  if (seq_no.has_value()) {
    req.set_seq_no(*seq_no);
  }

  const auto error_msg = Format(
      "Failed to get clone status for namespace $0", source_namespace_id) +
      (req.has_seq_no() ? Format(" and seq_no $0", seq_no) : "");
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterBackupProxy::ListClones, *master_backup_proxy_, req, error_msg.c_str()));

  rapidjson::Document document;
  document.SetArray();
  for (const auto& entry : resp.entries()) {
    rapidjson::Value json_entry(rapidjson::kObjectType);
    AddStringField(
        "aggregate_state", master::SysCloneStatePB::State_Name(entry.aggregate_state()),
        &json_entry, &document.GetAllocator());
    AddStringField(
        "source_namespace_id", entry.source_namespace_id(), &json_entry, &document.GetAllocator());
    AddStringField(
        "seq_no", std::to_string(entry.clone_request_seq_no()), &json_entry,
        &document.GetAllocator());
    AddStringField(
        "target_namespace_name", entry.target_namespace_name(), &json_entry,
        &document.GetAllocator());
    AddStringField(
        "restore_time", HybridTimeToString(HybridTime(entry.restore_time())), &json_entry,
        &document.GetAllocator());
    if (entry.has_abort_message()) {
      AddStringField("abort_message", entry.abort_message(), &json_entry, &document.GetAllocator());
    }
    document.PushBack(json_entry, document.GetAllocator());
  }
  return document;
}

Result<rapidjson::Document> ClusterAdminClient::EditSnapshotSchedule(
    const SnapshotScheduleId& schedule_id, std::optional<MonoDelta> new_interval,
    std::optional<MonoDelta> new_retention) {
  master::EditSnapshotScheduleResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    master::EditSnapshotScheduleRequestPB req;
    req.set_snapshot_schedule_id(schedule_id.data(), schedule_id.size());
    if (new_interval) {
      req.set_interval_sec(new_interval->ToSeconds());
    }
    if (new_retention) {
      req.set_retention_duration_sec(new_retention->ToSeconds());
    }
    return master_backup_proxy_->EditSnapshotSchedule(req, &resp, rpc);
  }));
  if (resp.has_error()) {
        return StatusFromPB(resp.error().status());
  }
  rapidjson::Document document;
  document.SetObject();
  rapidjson::Value json_schedule =
      VERIFY_RESULT(SnapshotScheduleInfoToJson(resp.schedule(), &document.GetAllocator()));
  document.AddMember("schedule", json_schedule, document.GetAllocator());
  return document;
}

Status ClusterAdminClient::RestoreSnapshot(const string& snapshot_id, HybridTime timestamp) {
  RestoreSnapshotResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    RestoreSnapshotRequestPB req;
    req.set_snapshot_id(StringToSnapshotId(snapshot_id));
    if (timestamp) {
      req.set_restore_ht(timestamp.ToUint64());
    }
    return master_backup_proxy_->RestoreSnapshot(req, &resp, rpc);
  }));

  cout << "Started restoring snapshot: " << snapshot_id << endl
       << "Restoration id: " << FullyDecodeTxnSnapshotRestorationId(resp.restoration_id()) << endl;
  if (timestamp) {
        cout << "Restore at: " << timestamp << endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::DeleteSnapshot(const std::string& snapshot_id) {
  DeleteSnapshotResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    DeleteSnapshotRequestPB req;
    req.set_snapshot_id(StringToSnapshotId(snapshot_id));
    return master_backup_proxy_->DeleteSnapshot(req, &resp, rpc);
  }));

  cout << "Deleted snapshot: " << snapshot_id << endl;
  return Status::OK();
}

Status ClusterAdminClient::AbortSnapshotRestore(const TxnSnapshotRestorationId& restoration_id) {
  AbortSnapshotRestoreResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    AbortSnapshotRestoreRequestPB req;
    req.set_restoration_id(restoration_id.data(), restoration_id.size());
    return master_backup_proxy_->AbortSnapshotRestore(req, &resp, rpc);
  }));

  cout << "Aborted snapshot restore: " << restoration_id.ToString() << endl;
  return Status::OK();
}

Status ClusterAdminClient::CreateSnapshotMetaFile(
    const string& snapshot_id, const string& file_name) {
  ListSnapshotsResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    ListSnapshotsRequestPB req;
    req.set_snapshot_id(StringToSnapshotId(snapshot_id));

    if (FLAGS_TEST_metadata_file_format_version == 0 ||
        FLAGS_TEST_metadata_file_format_version >= 2) {
      req.set_prepare_for_backup(true);
    }
    return master_backup_proxy_->ListSnapshots(req, &resp, rpc);
  }));

  if (resp.snapshots_size() > 1) {
    LOG(WARNING) << "Requested snapshot metadata for snapshot '" << snapshot_id << "', but got "
                 << resp.snapshots_size() << " snapshots in the response";
  }

  SnapshotInfoPB* snapshot = nullptr;
  for (SnapshotInfoPB& snapshot_entry : *resp.mutable_snapshots()) {
    if (SnapshotIdToString(snapshot_entry.id()) == snapshot_id) {
      snapshot = &snapshot_entry;
      break;
    }
  }
  if (!snapshot) {
    return STATUS_FORMAT(
        InternalError, "Response contained $0 entries but no entry for snapshot '$1'",
        resp.snapshots_size(), snapshot_id);
  }

  if (FLAGS_TEST_metadata_file_format_version == -1) {
        // Remove 'namespace_name' from SysTablesEntryPB.
        SysSnapshotEntryPB& sys_entry = *snapshot->mutable_entry();
        for (SysRowEntry& entry : *sys_entry.mutable_entries()) {
      if (entry.type() == SysRowEntryType::TABLE) {
        auto meta = VERIFY_RESULT(ParseFromSlice<SysTablesEntryPB>(entry.data()));
        meta.clear_namespace_name();
        entry.set_data(meta.SerializeAsString());
      }
    }
  }

  cout << "Exporting snapshot " << snapshot_id << " (" << snapshot->entry().state() << ") to file "
       << file_name << endl;

  // Serialize snapshot protobuf to given path.
  RETURN_NOT_OK(pb_util::WritePBContainerToPath(
      Env::Default(), file_name, *snapshot, pb_util::OVERWRITE, pb_util::SYNC));

  cout << "Snapshot metadata was saved into file: " << file_name << endl;
  return Status::OK();
}

string ClusterAdminClient::GetDBTypeName(const SysNamespaceEntryPB& pb) {
  const YQLDatabase db_type = GetDatabaseType(pb);
  switch (db_type) {
        case YQL_DATABASE_UNKNOWN:
      return "UNKNOWN DB TYPE";
        case YQL_DATABASE_CQL:
      return "YCQL keyspace";
        case YQL_DATABASE_PGSQL:
      return "YSQL database";
        case YQL_DATABASE_REDIS:
      return "YEDIS namespace";
  }
  FATAL_INVALID_ENUM_VALUE(YQLDatabase, db_type);
}

Status ClusterAdminClient::UpdateUDTypes(
    QLTypePB* pb_type, bool* update_meta, const NSNameToNameMap& ns_name_to_name) {
  return IterateAndDoForUDT(
      pb_type, [update_meta, &ns_name_to_name](QLTypePB::UDTypeInfo* udtype_info) -> Status {
        auto ns_it = ns_name_to_name.find(udtype_info->keyspace_name());
        if (ns_it == ns_name_to_name.end()) {
          return STATUS_FORMAT(
              InvalidArgument, "No metadata for keyspace '$0' referenced in UDType '$1'",
              udtype_info->keyspace_name(), udtype_info->name());
        }

        if (udtype_info->keyspace_name() != ns_it->second) {
          udtype_info->set_keyspace_name(ns_it->second);
          *DCHECK_NOTNULL(update_meta) = true;
        }
        return Status::OK();
      });
}

class ImportSnapshotTableFilter {
 public:
  typedef std::unique_ptr<ImportSnapshotTableFilter> Ptr;

  explicit ImportSnapshotTableFilter(SnapshotInfoPB* req_snapshot_info) :
    req_snapshot_info_(req_snapshot_info), table_index_(0) {}
  virtual ~ImportSnapshotTableFilter() {}

  virtual YBTableName CurrentInputTable() const { return YBTableName(); }
  virtual bool IsDatabaseTypeSupported(YQLDatabase type) const { return true; }
  virtual bool ShouldProcessTable(const string &table_name, const string &table_id) {
    // Default is to process all tables
    table_index_++;
    return true;
  }
  virtual Status UpdateRequestSnapshotInfo() { return Status::OK(); }
  virtual SnapshotInfoPB* WorkingSnapshotInfo() { return req_snapshot_info_; }
  virtual size_t CurrentTableIndex() const { return table_index_; }
 protected:
  SnapshotInfoPB* req_snapshot_info_;
  size_t table_index_;
};

class ImportSnapshotRenameAllTables : public ImportSnapshotTableFilter {
 public:
  ImportSnapshotRenameAllTables(
      SnapshotInfoPB* req_snapshot_info, const std::vector<YBTableName> tables) :
    ImportSnapshotTableFilter(req_snapshot_info), tables_(tables) {}

  virtual YBTableName CurrentInputTable() const {
    return table_index_ < tables_.size() ? tables_[table_index_] : YBTableName();
  }
 protected:
  std::vector<YBTableName> tables_;
};

class ImportSnapshotSelectiveTableFilter : public ImportSnapshotTableFilter {
 public:
  ImportSnapshotSelectiveTableFilter(
      SnapshotInfoPB* req_snapshot_info, const std::vector<YBTableName> tables) :
    ImportSnapshotTableFilter(req_snapshot_info) {
    for (auto &t : tables) {
      table_name_map_[t.table_name()] = t;
    }
  }
  virtual bool IsDatabaseTypeSupported(YQLDatabase type) const {
    return type == YQL_DATABASE_CQL ? true : false;
  }

  virtual bool ShouldProcessTable(const string &table_name, const string &table_id) {
    auto table_it = table_name_map_.find(table_name);
    if (table_it == table_name_map_.end()) {
      return false;
    }
    table_it->second.set_table_id(table_id);
    table_id_map_[table_id] = table_name;
    table_index_++;
    return true;
  }
  virtual SnapshotInfoPB* WorkingSnapshotInfo() { return &snapshot_info_; }
  virtual Status UpdateRequestSnapshotInfo();
 private:
  std::unordered_map<string, YBTableName> table_name_map_;
  std::unordered_map<string, string> table_id_map_;
  master::SnapshotInfoPB snapshot_info_;
};

Status ImportSnapshotSelectiveTableFilter::UpdateRequestSnapshotInfo() {
  // Do sanity checks
  for (auto& it : table_name_map_) {
    if (!it.second.has_table_id()) {
      return STATUS_FORMAT(
          InvalidArgument, "Table $0 not found in backup", it.second.table_name());
    }
    auto id_it = table_id_map_.find(it.second.table_id());
    if (id_it == table_id_map_.end()) {
      return STATUS_FORMAT(
          InvalidArgument, "Table id $0 not found in map", it.second.table_id());
    }
    CHECK_EQ(id_it->second, it.second.table_name());
  }

  for (BackupRowEntryPB& backup_entry : *snapshot_info_.mutable_backup_entries()) {
    SysRowEntry& entry = *backup_entry.mutable_entry();
    if (entry.type() == SysRowEntryType::TABLET) {
      auto meta = VERIFY_RESULT(ParseFromSlice<SysTabletsEntryPB>(entry.data()));
      auto id_it = table_id_map_.find(meta.table_id());
      if (id_it == table_id_map_.end()) {
        entry.set_data("");
      }
    }
    if (entry.data().length()) {
      req_snapshot_info_->add_backup_entries()->CopyFrom(backup_entry);
    }
  }
  if (snapshot_info_.has_id()) {
    req_snapshot_info_->set_id(snapshot_info_.id());
  }
  if (snapshot_info_.has_entry()) {
    req_snapshot_info_->mutable_entry()->CopyFrom(snapshot_info_.entry());
  }
  if (snapshot_info_.has_format_version()) {
    req_snapshot_info_->set_format_version(snapshot_info_.format_version());
  }
  return Status::OK();
}

Status ClusterAdminClient::ProcessSnapshotInfoPBFile(
    const string& file_name,
    const TypedNamespaceName& keyspace,
    ImportSnapshotTableFilter *table_filter) {
  SnapshotInfoPB* snapshot_info = table_filter->WorkingSnapshotInfo();
  // Read snapshot protobuf from given path.
  RETURN_NOT_OK(pb_util::ReadPBContainerFromPath(Env::Default(), file_name, snapshot_info));

  if (!snapshot_info->has_format_version()) {
    SCHECK_EQ(
        0, snapshot_info->backup_entries_size(), InvalidArgument,
        Format( "Metadata file in Format 1 has backup entries from Format 2: $0",
          snapshot_info->backup_entries_size()));

    // Repack PB data loaded in the old format.
    // Init BackupSnapshotPB based on loaded SnapshotInfoPB.
    SysSnapshotEntryPB& sys_entry = *snapshot_info->mutable_entry();
    snapshot_info->mutable_backup_entries()->Reserve(sys_entry.entries_size());
    for (SysRowEntry& entry : *sys_entry.mutable_entries()) {
      snapshot_info->add_backup_entries()->mutable_entry()->Swap(&entry);
    }

    sys_entry.clear_entries();
    snapshot_info->set_format_version(2);
  }

  cout << "Importing snapshot " << SnapshotIdToString(snapshot_info->id()) << " ("
       << snapshot_info->entry().state() << ")" << endl;

  // Map: Old namespace ID -> [Old name, New name] pair.
  using NSNamePair = std::pair<NamespaceName, NamespaceName>;
  using NSIdToNameMap = std::unordered_map<NamespaceId, NSNamePair>;
  NSIdToNameMap ns_id_to_name;
  NSNameToNameMap ns_name_to_name;

  bool was_table_renamed = false;
  for (BackupRowEntryPB& backup_entry : *snapshot_info->mutable_backup_entries()) {
    SysRowEntry& entry = *backup_entry.mutable_entry();
    YBTableName table_name = table_filter->CurrentInputTable();

    switch (entry.type()) {
      case SysRowEntryType::NAMESPACE: {
        auto meta = VERIFY_RESULT(ParseFromSlice<SysNamespaceEntryPB>(entry.data()));
        if (!table_filter->IsDatabaseTypeSupported(meta.database_type())) {
          return STATUS_FORMAT(
              InvalidArgument, "Selective restore is supported only for YCQL keyspaces");
        }
        const string db_type = GetDBTypeName(meta);
        cout << "Target imported " << db_type
             << " name: " << (keyspace.name.empty() ? meta.name() : keyspace.name) << endl
             << db_type << " being imported: " << meta.name() << endl;

        if (!keyspace.name.empty() && keyspace.name != meta.name()) {
          ns_id_to_name[entry.id()] = NSNamePair(meta.name(), keyspace.name);
          ns_name_to_name[meta.name()] = keyspace.name;

          meta.set_name(keyspace.name);
          entry.set_data(meta.SerializeAsString());
        } else {
          ns_id_to_name[entry.id()] = NSNamePair(meta.name(), meta.name());
          ns_name_to_name[meta.name()] = meta.name();
        }
        break;
      }
      case SysRowEntryType::UDTYPE: {
        // Note: UDT renaming is not supported.
        auto meta = VERIFY_RESULT(ParseFromSlice<SysUDTypeEntryPB>(entry.data()));
        const auto ns_it = ns_id_to_name.find(meta.namespace_id());
        cout << "Target imported user-defined type name: "
             << (ns_it == ns_id_to_name.end() ? "[" + meta.namespace_id() + "]"
                                              : ns_it->second.second)
             << "." << meta.name() << endl
             << "User-defined type being imported: "
             << (ns_it == ns_id_to_name.end() ? "[" + meta.namespace_id() + "]"
                                              : ns_it->second.first)
             << "." << meta.name() << endl;

        bool update_meta = false;
        // Update QLTypePB::UDTypeInfo::keyspace_name in the UDT params.
        for (int i = 0; i < meta.field_names_size(); ++i) {
          RETURN_NOT_OK(UpdateUDTypes(meta.mutable_field_types(i), &update_meta, ns_name_to_name));
        }

        if (update_meta) {
          entry.set_data(meta.SerializeAsString());
        }
        break;
      }
      case SysRowEntryType::TABLE: {
        if (was_table_renamed && table_name.empty()) {
          // Renaming is allowed for all tables OR for no one table.
          return STATUS_FORMAT(
              InvalidArgument,
              "There is no name for table (including indexes) number: $0",
              table_filter->CurrentTableIndex());
        }

        auto meta = VERIFY_RESULT(ParseFromSlice<SysTablesEntryPB>(entry.data()));
        if (!table_filter->ShouldProcessTable(meta.name(), entry.id())) {
          entry.set_data("");
          break;
        }
        const auto colocated_prefix = meta.colocated() ? "colocated " : "";

        if (meta.indexed_table_id().empty()) {
          cout << "Table type: " << colocated_prefix << "table" << endl;
        } else {
          cout << "Table type: " << colocated_prefix << "index (attaching to the old table id "
               << meta.indexed_table_id() << ")" << endl;
        }

        if (!table_name.empty()) {
          DCHECK(table_name.has_namespace());
          DCHECK(table_name.has_table());
          cout << "Target imported " << colocated_prefix << "table name: " << table_name.ToString()
               << endl;
        } else if (!keyspace.name.empty()) {
          if (IsColocatedDbParentTableName(meta.name())) {
            // Check whether the import_snapshot command is invoked for a colocation migration.
            // And adjust the output message if a colocation migration happens.
            master::GetNamespaceInfoResponsePB ns_resp;
            RETURN_NOT_OK(RequestMasterLeader(&ns_resp, [&](RpcController* rpc) {
              master::GetNamespaceInfoRequestPB req;
              req.mutable_namespace_()->set_name(keyspace.name);
              req.mutable_namespace_()->set_database_type(YQL_DATABASE_PGSQL);
              return master_ddl_proxy_->GetNamespaceInfo(req, &ns_resp, rpc);
            }));
            if (ns_resp.has_legacy_colocated_database()
                && !ns_resp.legacy_colocated_database()) {
              master::ListTablegroupsResponsePB resp;
              RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
                master::ListTablegroupsRequestPB req;
                req.set_namespace_id(ns_resp.namespace_().id());
                return master_ddl_proxy_->ListTablegroups(req, &resp, rpc);
              }));
              // For colocation migration, there should be only one default tablegroup in the target
              // imported database because we don't support tablespace in a legacy colocated
              // database.
              DCHECK_EQ(resp.tablegroups().size(), 1);
              cout << "Target imported " << colocated_prefix << "table name: "
                   << keyspace.name << "."
                   << GetColocationParentTableName(resp.tablegroups()[0].id()) << endl;
            }
          } else {
            cout << "Target imported " << colocated_prefix << "table name: " << keyspace.name << "."
                 << meta.name() << endl;
          }
        }

        // Print old table name before the table renaming in the code below.
        cout << (meta.colocated() ? "Colocated t" : "T") << "able being imported: "
             << (meta.namespace_name().empty() ? "[" + meta.namespace_id() + "]"
                                               : meta.namespace_name())
             << "." << meta.name() << endl;

        bool update_meta = false;
        if (!table_name.empty() && table_name.table_name() != meta.name()) {
          meta.set_name(table_name.table_name());
          update_meta = true;
          was_table_renamed = true;
        }
        if (!keyspace.name.empty() && keyspace.name != meta.namespace_name()) {
          meta.set_namespace_name(keyspace.name);
          update_meta = true;
        }

        if (meta.name().empty()) {
          return STATUS(IllegalState, "Could not find table name from snapshot metadata");
        }

        // Update QLTypePB::UDTypeInfo::keyspace_name in all UDT params in the table Schema.
        SchemaPB* const schema = meta.mutable_schema();
        // Recursively update ids in used user-defined types.
        for (int i = 0; i < schema->columns_size(); ++i) {
          QLTypePB* const pb_type = schema->mutable_columns(i)->mutable_type();
          RETURN_NOT_OK(UpdateUDTypes(pb_type, &update_meta, ns_name_to_name));
        }

        // Update the table name if needed.
        if (update_meta) {
          entry.set_data(meta.SerializeAsString());
        }

        break;
      }
      default:
        break;
    }
  }

  RETURN_NOT_OK(table_filter->UpdateRequestSnapshotInfo());
  return Status::OK();
}

Status ClusterAdminClient::ImportSnapshotMetaFile(
    const string& file_name,
    const TypedNamespaceName& keyspace,
    const std::vector<YBTableName>& tables,
    bool selective_import) {
  ImportSnapshotMetaRequestPB req;
  SnapshotInfoPB* snapshot_info = req.mutable_snapshot();

  ImportSnapshotTableFilter::Ptr table_filter_ptr;
  if (!tables.size()) {
    table_filter_ptr = std::make_unique<ImportSnapshotTableFilter>(snapshot_info);
  } else if (!selective_import) {
    table_filter_ptr = std::make_unique<ImportSnapshotRenameAllTables>(snapshot_info, tables);
  } else {
    table_filter_ptr = std::make_unique<ImportSnapshotSelectiveTableFilter>(snapshot_info, tables);
  }
  cout << "Read snapshot meta file " << file_name << endl;

  RETURN_NOT_OK(ProcessSnapshotInfoPBFile(file_name, keyspace, table_filter_ptr.get()));
  size_t table_index = table_filter_ptr->CurrentTableIndex();

  // RPC timeout is a function of the number of tables that needs to be imported.
  ImportSnapshotMetaResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(
      &resp,
      [&](RpcController* rpc) { return master_backup_proxy_->ImportSnapshotMeta(req, &resp, rpc); },
      timeout_ * std::max(static_cast<size_t>(1), table_index)));

  const int kObjectColumnWidth = 16;
  const auto pad_object_type = [](const string& s) {
    return RightPadToWidth(s, kObjectColumnWidth);
  };

  cout << "Successfully applied snapshot." << endl
       << pad_object_type("Object") << kColumnSep << RightPadToUuidWidth("Old ID") << kColumnSep
       << RightPadToUuidWidth("New ID") << endl;

  const RepeatedPtrField<ImportSnapshotMetaResponsePB_TableMetaPB>& tables_meta =
      resp.tables_meta();
  CreateSnapshotRequestPB snapshot_req;
  CreateSnapshotResponsePB snapshot_resp;

  for (int i = 0; i < tables_meta.size(); ++i) {
    const ImportSnapshotMetaResponsePB_TableMetaPB& table_meta = tables_meta.Get(i);
    const TableId& new_table_id = table_meta.table_ids().new_id();

    cout << pad_object_type("Keyspace") << kColumnSep << table_meta.namespace_ids().old_id()
          << kColumnSep << table_meta.namespace_ids().new_id() << endl;

    if (!ImportSnapshotMetaResponsePB_TableType_IsValid(table_meta.table_type())) {
      return STATUS_FORMAT(InternalError, "Found unknown table type: ",
          table_meta.table_type());
    }

    const string table_type = AllCapsToCamelCase(
        ImportSnapshotMetaResponsePB_TableType_Name(table_meta.table_type()));
    cout << pad_object_type(table_type) << kColumnSep << table_meta.table_ids().old_id()
          << kColumnSep << new_table_id << endl;

    const RepeatedPtrField<IdPairPB>& udts_map = table_meta.ud_types_ids();
    for (int j = 0; j < udts_map.size(); ++j) {
      const IdPairPB& pair = udts_map.Get(j);
      cout << pad_object_type("UDType") << kColumnSep << pair.old_id() << kColumnSep
        << pair.new_id() << endl;
    }

    const RepeatedPtrField<IdPairPB>& tablets_map = table_meta.tablets_ids();
    for (int j = 0; j < tablets_map.size(); ++j) {
      const IdPairPB& pair = tablets_map.Get(j);
      cout << pad_object_type(Format("Tablet $0", j)) << kColumnSep << pair.old_id()
        << kColumnSep << pair.new_id() << endl;
    }

    RETURN_NOT_OK(yb_client_->WaitForCreateTableToFinish(
        new_table_id,
        CoarseMonoClock::Now() +
            MonoDelta::FromSeconds(FLAGS_yb_client_admin_operation_timeout_sec)));

    snapshot_req.mutable_tables()->Add()->set_table_id(new_table_id);
  }

  // All indexes already are in the request. Do not add them twice.
  snapshot_req.set_add_indexes(false);
  snapshot_req.set_imported(true);
  // Create new snapshot.
  RETURN_NOT_OK(RequestMasterLeader(&snapshot_resp, [&](RpcController* rpc) {
    return master_backup_proxy_->CreateSnapshot(snapshot_req, &snapshot_resp, rpc);
  }));

  cout << pad_object_type("Snapshot") << kColumnSep << SnapshotIdToString(snapshot_info->id())
       << kColumnSep << SnapshotIdToString(snapshot_resp.snapshot_id()) << endl;

  return Status::OK();
}

Status ClusterAdminClient::ListReplicaTypeCounts(const YBTableName& table_name) {
  std::vector<std::string> tablet_ids, ranges;
  RETURN_NOT_OK(yb_client_->GetTablets(table_name, 0, &tablet_ids, &ranges));
  master::GetTabletLocationsResponsePB resp;
  RETURN_NOT_OK(RequestMasterLeader(&resp, [&](RpcController* rpc) {
    master::GetTabletLocationsRequestPB req;
    for (const auto& tablet_id : tablet_ids) {
      req.add_tablet_ids(tablet_id);
    }
    return master_client_proxy_->GetTabletLocations(req, &resp, rpc);
  }));

  struct ReplicaCounts {
    int live_count;
    int read_only_count;
    string placement_uuid;
  };
  std::map<TabletServerId, ReplicaCounts> replica_map;

  std::cout << "Tserver ID\t\tPlacement ID\t\tLive count\t\tRead only count\n";

  for (int tablet_idx = 0; tablet_idx < resp.tablet_locations_size(); tablet_idx++) {
    const master::TabletLocationsPB& locs = resp.tablet_locations(tablet_idx);
    for (int replica_idx = 0; replica_idx < locs.replicas_size(); replica_idx++) {
      const auto& replica = locs.replicas(replica_idx);
      const string& ts_uuid = replica.ts_info().permanent_uuid();
      const string& placement_uuid =
          replica.ts_info().has_placement_uuid() ? replica.ts_info().placement_uuid() : "";
      bool is_replica_read_only =
          replica.member_type() == consensus::PeerMemberType::PRE_OBSERVER ||
          replica.member_type() == consensus::PeerMemberType::OBSERVER;
      int live_count = is_replica_read_only ? 0 : 1;
      int read_only_count = 1 - live_count;
      if (replica_map.count(ts_uuid) == 0) {
        replica_map[ts_uuid].live_count = live_count;
        replica_map[ts_uuid].read_only_count = read_only_count;
        replica_map[ts_uuid].placement_uuid = placement_uuid;
      } else {
        ReplicaCounts* counts = &replica_map[ts_uuid];
        counts->live_count += live_count;
        counts->read_only_count += read_only_count;
      }
    }
  }

  for (auto const& tserver : replica_map) {
    std::cout << tserver.first << "\t\t" << tserver.second.placement_uuid << "\t\t"
              << tserver.second.live_count << "\t\t" << tserver.second.read_only_count
              << std::endl;
  }

  return Status::OK();
}

Status ClusterAdminClient::SetPreferredZones(const std::vector<string>& preferred_zones) {
  rpc::RpcController rpc;
  master::SetPreferredZonesRequestPB req;
  master::SetPreferredZonesResponsePB resp;
  rpc.set_timeout(timeout_);

  std::set<string> zones;
  std::set<int> visited_priorities;

  for (const string& zone : preferred_zones) {
    if (zones.find(zone) != zones.end()) {
      return STATUS_FORMAT(
          InvalidArgument, "Invalid argument for preferred zone $0, values should not repeat",
          zone);
    }

    std::vector<std::string> zone_priority_split =
        strings::Split(zone, ":", strings::AllowEmpty());
    if (zone_priority_split.size() == 0 || zone_priority_split.size() > 2) {
      return STATUS_FORMAT(
          InvalidArgument,
          "Invalid argument for preferred zone $0, should have format cloud.region.zone[:priority]",
          zone);
    }

    std::vector<string> tokens =
            strings::Split(zone_priority_split[0], ".", strings::AllowEmpty());
    if (tokens.size() != 3) {
      return STATUS_FORMAT(
          InvalidArgument,
          "Invalid argument for preferred zone $0, should have format cloud.region.zone:[priority]",
          zone);
    }

    uint priority = 1;

    if (zone_priority_split.size() == 2) {
      auto result = CheckedStoi(zone_priority_split[1]);
      if (!result.ok() || result.get() < 1) {
        return STATUS_FORMAT(
            InvalidArgument,
            "Invalid argument for preferred zone $0, priority should be non-zero positive integer",
            zone);
      }
      priority = static_cast<uint>(result.get());
    }

    // Max priority if each zone has a unique priority value can only be the size of the input
    // array
    if (priority > preferred_zones.size()) {
      return STATUS(
          InvalidArgument,
          "Priority value cannot be more than the number of zones in the preferred list since each "
          "priority should be associated with at least one zone from the list");
    }

    CloudInfoPB* cloud_info = nullptr;
    visited_priorities.insert(priority);

    while (req.multi_preferred_zones_size() < static_cast<int>(priority)) {
      req.add_multi_preferred_zones();
    }

    auto current_list = req.mutable_multi_preferred_zones(priority - 1);
    cloud_info = current_list->add_zones();

    cloud_info->set_placement_cloud(tokens[0]);
    if (tokens[1] != TablespaceParser::kWildcardPlacement) {
      cloud_info->set_placement_region(tokens[1]);
      if (tokens[2] != TablespaceParser::kWildcardPlacement) {
        cloud_info->set_placement_zone(tokens[2]);
      }
    }

    zones.emplace(zone);

    if (priority == 1) {
      // Handle old clusters which can only handle a single priority. New clusters will ignore this
      // member as multi_preferred_zones is already set.
      cloud_info = req.add_preferred_zones();
      cloud_info->set_placement_cloud(tokens[0]);
      if (tokens[1] != TablespaceParser::kWildcardPlacement) {
        cloud_info->set_placement_region(tokens[1]);
        if (tokens[2] != TablespaceParser::kWildcardPlacement) {
          cloud_info->set_placement_zone(tokens[2]);
        }
      }
    }
  }

  int size = static_cast<int>(visited_priorities.size());
  if (size > 0 && (*(visited_priorities.rbegin()) != size)) {
    return STATUS_FORMAT(
        InvalidArgument, "Invalid argument, each priority should have at least one zone");
  }

  RETURN_NOT_OK(master_cluster_proxy_->SetPreferredZones(req, &resp, &rpc));

  if (resp.has_error()) {
    return STATUS(ServiceUnavailable, resp.error().status().message());
  }

  return Status::OK();
}

Status ClusterAdminClient::RotateUniverseKey(const std::string& key_path) {
  return SendEncryptionRequest(key_path, true);
}

Status ClusterAdminClient::DisableEncryption() { return SendEncryptionRequest("", false); }

Status ClusterAdminClient::SendEncryptionRequest(
    const std::string& key_path, bool enable_encryption) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  // Get the cluster config from the master leader.
  master::ChangeEncryptionInfoRequestPB encryption_info_req;
  master::ChangeEncryptionInfoResponsePB encryption_info_resp;
  encryption_info_req.set_encryption_enabled(enable_encryption);
  if (key_path != "") {
    encryption_info_req.set_key_path(key_path);
  }
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->ChangeEncryptionInfo(
          encryption_info_req, &encryption_info_resp, &rpc),
      "MasterServiceImpl::ChangeEncryptionInfo call fails.")

  if (encryption_info_resp.has_error()) {
    return StatusFromPB(encryption_info_resp.error().status());
  }
  return Status::OK();
}

Status ClusterAdminClient::IsEncryptionEnabled() {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::IsEncryptionEnabledRequestPB req;
  master::IsEncryptionEnabledResponsePB resp;
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->IsEncryptionEnabled(req, &resp, &rpc),
      "MasterServiceImpl::IsEncryptionEnabled call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "Encryption status: "
            << (resp.encryption_enabled() ? Format("ENABLED with key id $0", resp.key_id())
                                          : "DISABLED")
            << std::endl;
  return Status::OK();
}

Status ClusterAdminClient::AddUniverseKeyToAllMasters(
    const std::string& key_id, const std::string& universe_key) {
  RETURN_NOT_OK(encryption::EncryptionParams::IsValidKeySize(
      universe_key.size() - encryption::EncryptionParams::kBlockSize));

  master::AddUniverseKeysRequestPB req;
  master::AddUniverseKeysResponsePB resp;
  auto* universe_keys = req.mutable_universe_keys();
  (*universe_keys->mutable_map())[key_id] = universe_key;

  for (auto hp : VERIFY_RESULT(HostPort::ParseStrings(master_addr_list_, 7100))) {
    rpc::RpcController rpc;
    rpc.set_timeout(timeout_);
    master::MasterEncryptionProxy proxy(proxy_cache_.get(), hp);
    RETURN_NOT_OK_PREPEND(
        proxy.AddUniverseKeys(req, &resp, &rpc),
        Format("MasterServiceImpl::AddUniverseKeys call fails on host $0.", hp.ToString()));
    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    std::cout << Format("Successfully added key to the node $0.\n", hp.ToString());
  }

  return Status::OK();
}

Status ClusterAdminClient::AllMastersHaveUniverseKeyInMemory(const std::string& key_id) {
  master::HasUniverseKeyInMemoryRequestPB req;
  master::HasUniverseKeyInMemoryResponsePB resp;
  req.set_version_id(key_id);

  for (auto hp : VERIFY_RESULT(HostPort::ParseStrings(master_addr_list_, 7100))) {
    rpc::RpcController rpc;
    rpc.set_timeout(timeout_);
    master::MasterEncryptionProxy proxy(proxy_cache_.get(), hp);
    RETURN_NOT_OK_PREPEND(
        proxy.HasUniverseKeyInMemory(req, &resp, &rpc),
        "MasterServiceImpl::ChangeEncryptionInfo call fails.");

    if (resp.has_error()) {
      return StatusFromPB(resp.error().status());
    }
    if (!resp.has_key()) {
      return STATUS_FORMAT(TryAgain, "Node $0 does not have universe key in memory", hp);
    }

    std::cout << Format("Node $0 has universe key in memory: $1\n", hp.ToString(), resp.has_key());
  }

  return Status::OK();
}

Status ClusterAdminClient::RotateUniverseKeyInMemory(const std::string& key_id) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::ChangeEncryptionInfoRequestPB req;
  master::ChangeEncryptionInfoResponsePB resp;
  req.set_encryption_enabled(true);
  req.set_in_memory(true);
  req.set_version_id(key_id);
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->ChangeEncryptionInfo(req, &resp, &rpc),
      "MasterServiceImpl::ChangeEncryptionInfo call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "Rotated universe key in memory\n";
  return Status::OK();
}

Status ClusterAdminClient::SetEncryptionAlgorithm(encryption::EncryptionAlgorithmPB algorithm) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::SetEncryptionAlgorithmRequestPB req;
  master::SetEncryptionAlgorithmResponsePB resp;
  req.set_algorithm(algorithm);
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->SetEncryptionAlgorithm(req, &resp, &rpc),
      "MasterServiceImpl::SetEncryptionAlgorithm call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "Encryption algorithm for new files set to "
            << encryption::EncryptionAlgorithmName(algorithm) << "\n";
  return Status::OK();
}

Result<master::GetUniverseKeyUsageResponsePB> ClusterAdminClient::GetUniverseKeyUsage() {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::GetUniverseKeyUsageRequestPB req;
  master::GetUniverseKeyUsageResponsePB resp;
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->GetUniverseKeyUsage(req, &resp, &rpc),
      "MasterServiceImpl::GetUniverseKeyUsage call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return resp;
}

Status ClusterAdminClient::RemoveUniverseKeys(const std::vector<std::string>& key_ids) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::RemoveUniverseKeysRequestPB req;
  master::RemoveUniverseKeysResponsePB resp;
  for (const auto& key_id : key_ids) {
    req.add_universe_key_ids(key_id);
  }
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->RemoveUniverseKeys(req, &resp, &rpc),
      "MasterServiceImpl::RemoveUniverseKeys call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return Status::OK();
}

Status ClusterAdminClient::DisableEncryptionInMemory() {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::ChangeEncryptionInfoRequestPB req;
  master::ChangeEncryptionInfoResponsePB resp;
  req.set_encryption_enabled(false);
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->ChangeEncryptionInfo(req, &resp, &rpc),
      "MasterServiceImpl::ChangeEncryptionInfo call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  std::cout << "Encryption disabled\n";
  return Status::OK();
}

Status ClusterAdminClient::WriteUniverseKeyToFile(
    const std::string& key_id, const std::string& file_name) {
  RETURN_NOT_OK_PREPEND(WaitUntilMasterLeaderReady(), "Wait for master leader failed!");
  rpc::RpcController rpc;
  rpc.set_timeout(timeout_);

  master::GetUniverseKeyRegistryRequestPB req;
  master::GetUniverseKeyRegistryResponsePB resp;
  RETURN_NOT_OK_PREPEND(
      master_encryption_proxy_->GetUniverseKeyRegistry(req, &resp, &rpc),
      "MasterServiceImpl::ChangeEncryptionInfo call fails.");
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  auto universe_keys = resp.universe_keys();
  const auto& it = universe_keys.map().find(key_id);
  if (it == universe_keys.map().end()) {
    return STATUS_FORMAT(NotFound, "Could not find key with id $0", key_id);
  }

  RETURN_NOT_OK(WriteStringToFile(Env::Default(), Slice(it->second), file_name));

  std::cout << "Finished writing to file\n";
  return Status::OK();
}

Status ClusterAdminClient::CreateCDCSDKDBStream(
    const TypedNamespaceName& ns, const std::string& checkpoint_type,
    const cdc::CDCRecordType record_type,
    const std::string& consistent_snapshot_option,
    const bool& is_dynamic_tables_enabled,
    const std::unordered_set<std::string>& bound_table_ids) {
  HostPort ts_addr = VERIFY_RESULT(GetFirstRpcAddressForTS());
  auto cdc_proxy = std::make_unique<cdc::CDCServiceProxy>(proxy_cache_.get(), ts_addr);

  cdc::CreateCDCStreamRequestPB req;
  cdc::CreateCDCStreamResponsePB resp;

  req.set_namespace_name(ns.name);
  req.set_db_type(ns.db_type);
  req.set_record_type(record_type);

  req.set_record_format(cdc::CDCRecordFormat::PROTO);
  req.set_source_type(cdc::CDCRequestSource::CDCSDK);
  if (checkpoint_type == yb::ToString("EXPLICIT")) {
    req.set_checkpoint_type(cdc::CDCCheckpointType::EXPLICIT);
  } else {
    cout << "WARNING: Creation of streams with IMPLICIT checkpointing is deprecated and will be "
            "removed in a future release. Consider creating a stream with EXPLICIT checkpointing."
         << endl;
    req.set_checkpoint_type(cdc::CDCCheckpointType::IMPLICIT);
  }

  auto option = CDCSDKSnapshotOption::NOEXPORT_SNAPSHOT;
  if (consistent_snapshot_option == "USE_SNAPSHOT") {
    option = CDCSDKSnapshotOption::USE_SNAPSHOT;
  } else if (consistent_snapshot_option == "EXPORT_SNAPSHOT") {
    option = CDCSDKSnapshotOption::EXPORT_SNAPSHOT;
  }
  req.set_cdcsdk_consistent_snapshot_option(option);

  auto stream_create_options = req.mutable_cdcsdk_stream_create_options();
  if (is_dynamic_tables_enabled) {
    stream_create_options->set_cdcsdk_dynamic_tables_option(
        CDCSDKDynamicTablesOption::DYNAMIC_TABLES_ENABLED);
  } else {
    stream_create_options->set_cdcsdk_dynamic_tables_option(
        CDCSDKDynamicTablesOption::DYNAMIC_TABLES_DISABLED);
  }

  if (!bound_table_ids.empty()) {
    if (ns.db_type != YQLDatabase::YQL_DATABASE_PGSQL) {
      return STATUS(
          InvalidArgument, "Bound table CDC streams are only supported for YSQL namespaces");
    }

    if (is_dynamic_tables_enabled) {
      return STATUS(
          InvalidArgument, "Bound table CDC streams cannot be created with dynamic tables enabled");
    }

    auto* bound = stream_create_options->mutable_bound_table_ids();
    for (const auto& id : bound_table_ids) {
      bound->add_table_ids(id);
    }
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(cdc_proxy->CreateCDCStream(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error creating stream: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "CDC Stream ID: " << resp.db_stream_id() << endl;
  cout << "WARNING: yb-admin create_change_data_stream is deprecated. "
       << "Use pg_create_logical_replication_slot('<slot>', 'yb_grpc') instead." << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteCDCSDKDBStream(const std::string& db_stream_id) {
  master::DeleteCDCStreamRequestPB req;
  master::DeleteCDCStreamResponsePB resp;
  req.add_stream_id(db_stream_id);

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->DeleteCDCStream(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error deleting stream: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Successfully deleted Change Data Stream ID: " << db_stream_id << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteCDCStream(const std::string& stream_id, bool force_delete) {
  master::DeleteCDCStreamRequestPB req;
  master::DeleteCDCStreamResponsePB resp;
  req.add_stream_id(stream_id);
  req.set_force_delete(force_delete);

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->DeleteCDCStream(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error deleting stream: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Successfully deleted CDC Stream ID: " << stream_id << endl;
  return Status::OK();
}

Status ClusterAdminClient::ListCDCStreams(const TableId& table_id) {
  master::ListCDCStreamsRequestPB req;
  master::ListCDCStreamsResponsePB resp;
  req.set_id_type(yb::master::IdTypePB::TABLE_ID);
  if (!table_id.empty()) {
    req.set_table_id(table_id);
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->ListCDCStreams(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error getting CDC stream list: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "CDC Streams: \r\n" << resp.DebugString();
  return Status::OK();
}

Status ClusterAdminClient::ListCDCSDKStreams(const std::string& namespace_name) {
  master::ListCDCStreamsRequestPB req;
  master::ListCDCStreamsResponsePB resp;
  req.set_id_type(yb::master::IdTypePB::NAMESPACE_ID);

  if (!namespace_name.empty()) {
    cout << "Filtering out DB streams for the namespace: " << namespace_name << "\n\n";
    master::GetNamespaceInfoResponsePB namespace_info_resp;
    RETURN_NOT_OK(
        yb_client_->GetNamespaceInfo(namespace_name, YQL_DATABASE_PGSQL, &namespace_info_resp));
    req.set_namespace_id(namespace_info_resp.namespace_().id());
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->ListCDCStreams(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error getting CDC stream list: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "CDC Streams: \r\n" << resp.DebugString();
  return Status::OK();
}

Status ClusterAdminClient::GetCDCDBStreamInfo(const std::string& db_stream_id) {
  master::GetCDCDBStreamInfoRequestPB req;
  master::GetCDCDBStreamInfoResponsePB resp;
  req.set_db_stream_id(db_stream_id);

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->GetCDCDBStreamInfo(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error getting info corresponding to CDC db stream : "
          << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "CDC DB Stream Info: \r\n" << resp.DebugString();
  return Status::OK();
}

Status ClusterAdminClient::PrepareReplicationSlotsForTransactionalDDL(
    const std::string& slot_name) {
  master::PrepareReplicationSlotsForTransactionalDDLRequestPB req;
  master::PrepareReplicationSlotsForTransactionalDDLResponsePB resp;
  if (!slot_name.empty()) {
    req.set_replication_slot_name(slot_name);
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->PrepareReplicationSlotsForTransactionalDDL(
      req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  if (!resp.skipped_slots().empty()) {
    cout << "Skipped replication slots: "
         << CollectionToString(
                resp.skipped_slots(),
                [](const auto& s) {
                  return Format("$0 ($1)", s.replication_slot_name(), s.reason());
                })
         << "\n";
  }
  if (resp.slots().empty()) {
    cout << "No replication slots to prepare\n";
    return Status::OK();
  }
  RETURN_NOT_OK(InvalidateCDCStreamMetadataCaches());
  cout << "Prepared replication slots for transactional DDL: "
       << CollectionToString(resp.slots(), [](const auto& s) { return s.replication_slot_name(); })
       << "\n";
  return Status::OK();
}

Status ClusterAdminClient::InvalidateCDCStreamMetadataCaches() {
  // The added tables are all on the sys catalog tablet, which only the masters serve. A tserver
  // reloads the stream from the master leader at VWAL init.
  std::vector<std::pair<std::string, HostPort>> servers;
  std::vector<std::string> failures;
  const auto masters = VERIFY_RESULT(GetAllMasters());
  for (const auto& master : masters.masters()) {
    const auto& uuid = master.instance_id().permanent_uuid();
    if (master.has_error()) {
      failures.push_back(Format("master $0: $1", uuid, StatusFromPB(master.error())));
      continue;
    }
    auto host_port = HostPortFromPB(SelectServerAddress(master.registration()));
    servers.emplace_back(Format("master $0 at $1", uuid, host_port), host_port);
  }
  cdc::InvalidateStreamMetadataCacheRequestPB req;
  std::vector<std::unique_ptr<cdc::CDCServiceProxy>> proxies;
  std::vector<cdc::InvalidateStreamMetadataCacheResponsePB> resps(servers.size());
  std::vector<RpcController> controllers(servers.size());
  CountDownLatch latch(servers.size());
  for (size_t i = 0; i != servers.size(); ++i) {
    proxies.push_back(
        std::make_unique<cdc::CDCServiceProxy>(proxy_cache_.get(), servers[i].second));
    controllers[i].set_timeout(timeout_);
    proxies[i]->InvalidateStreamMetadataCacheAsync(
        req, &resps[i], &controllers[i], [&latch] { latch.CountDown(); });
  }
  latch.Wait();

  for (size_t i = 0; i != servers.size(); ++i) {
    auto status = controllers[i].status();
    if (status.ok() && resps[i].has_error()) {
      status = StatusFromPB(resps[i].error().status());
    }
    if (!status.ok()) {
      failures.push_back(Format("$0: $1", servers[i].first, status));
    }
  }
  SCHECK_FORMAT(failures.empty(), ServiceUnavailable, "$0", JoinStrings(failures, "; "));

  cout << "Invalidated the CDC stream metadata caches on " << servers.size() << " masters\n";
  return Status::OK();
}

Status ClusterAdminClient::DisableDynamicTableAdditionOnCDCSDKStream(const std::string& stream_id) {
  master::DisableDynamicTableAdditionOnCDCSDKStreamRequestPB req;
  master::DisableDynamicTableAdditionOnCDCSDKStreamResponsePB resp;

  req.set_stream_id(stream_id);

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(
      master_replication_proxy_->DisableDynamicTableAdditionOnCDCSDKStream(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error disabling dynamic table addition from CDC stream: "
         << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Successfully disabled dynamic table addition on CDC stream: " << stream_id << "\n";

  return Status::OK();
}

Status ClusterAdminClient::SetReplicationSlotCatalogBarrier(const std::string& slot_name) {
  master::SetReplicationSlotCatalogBarrierRequestPB req;
  req.set_replication_slot_name(slot_name);
  const auto resp = VERIFY_RESULT(InvokeRpc(
      &master::MasterReplicationProxy::SetReplicationSlotCatalogBarrier,
      *master_replication_proxy_, req));

  cout << "Catalog barrier of replication slot " << slot_name << " is at "
       << HybridTime(resp.barrier_ht()) << endl;
  return Status::OK();
}

Status ClusterAdminClient::PauseReplicationSlot(
    const std::string& slot_name, MonoDelta timeout) {
  master::PauseReplicationSlotRequestPB req;
  req.set_replication_slot_name(slot_name);

  const auto deadline = CoarseMonoClock::Now() + timeout;
  bool waiting = false;
  while (true) {
    const auto resp = VERIFY_RESULT(InvokeRpcNoResponseCheck(
        &master::MasterReplicationProxy::PauseReplicationSlot, *master_replication_proxy_, req));
    if (!resp.has_error()) {
      break;
    }
    auto status = StatusFromPB(resp.error().status());
    if (!status.IsTryAgain()) {
      return status;
    }
    if (CoarseMonoClock::Now() >= deadline) {
      return STATUS_FORMAT(
          TimedOut, "$0. Waited $1 seconds; rerun the command until it succeeds",
          status.message().ToBuffer(), timeout.ToSeconds());
    }
    if (!waiting) {
      cout << "Waiting up to " << timeout.ToSeconds() << " seconds for the restart time of "
           << "replication slot " << slot_name << " to reach its catalog barrier time" << endl;
      waiting = true;
    }
    SleepFor(1s);
  }

  cout << "Paused replication slot " << slot_name << endl;
  return Status::OK();
}

Status ClusterAdminClient::ReleaseReplicationSlot(const std::string& slot_name) {
  master::ReleaseReplicationSlotRequestPB req;
  req.set_replication_slot_name(slot_name);
  RETURN_NOT_OK(InvokeRpc(
      &master::MasterReplicationProxy::ReleaseReplicationSlot, *master_replication_proxy_, req));

  cout << "Released replication slot " << slot_name << endl;
  return Status::OK();
}

Status ClusterAdminClient::RemoveUserTableFromCDCSDKStream(
    const std::string& stream_id, const std::string& table_id) {
  master::RemoveUserTableFromCDCSDKStreamRequestPB req;
  master::RemoveUserTableFromCDCSDKStreamResponsePB resp;

  req.set_stream_id(stream_id);
  req.set_table_id(table_id);

  RpcController rpc;
  // Set a higher timeout since this RPC verifies that each cdc state table entry for the stream
  // belongs to one of the tables in the stream metadata.
  rpc.set_timeout(MonoDelta::FromSeconds(std::max(timeout_.ToSeconds(), 120.0)));
  RETURN_NOT_OK(master_replication_proxy_->RemoveUserTableFromCDCSDKStream(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error removing user table from CDC stream: " << resp.error().status().message()
         << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Request to remove table: " << table_id << " from the stream: " << stream_id
       << " sent asynchronously.\n"
       << "For confirmation, please run get_change_data_stream_info yb-admin command after "
          "sometime. The output should not contain the removed table under \'table_info\'. \n";

  return Status::OK();
}

Status ClusterAdminClient::ValidateAndSyncCDCStateEntriesForCDCSDKStream(
    const std::string& stream_id) {
  master::ValidateAndSyncCDCStateEntriesForCDCSDKStreamRequestPB req;
  master::ValidateAndSyncCDCStateEntriesForCDCSDKStreamResponsePB resp;

  req.set_stream_id(stream_id);

  RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(std::max(timeout_.ToSeconds(), 120.0)));
  RETURN_NOT_OK(
      master_replication_proxy_->ValidateAndSyncCDCStateEntriesForCDCSDKStream(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error validating CDC state table entries on CDC stream: "
         << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Successfully validated and synced CDC state table entries on CDC stream: " << stream_id
       << "\n";
  if (resp.deleted_tablet_entries().size() > 0) {
    cout << "Deleted cdc state table entries for the stream for following tablet_ids: "
         << AsString(resp.deleted_tablet_entries()) << "\n";
  } else {
    cout << "No additional entries found in cdc state table that requires deletion. \n";
  }

  return Status::OK();
}

Status ClusterAdminClient::CleanupStaleCDCStreams(bool dry_run) {
  master::CleanupStaleCDCStreamsRequestPB req;
  master::CleanupStaleCDCStreamsResponsePB resp;

  req.set_dry_run(dry_run);

  RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(std::max(timeout_.ToSeconds(), 120.0)));
  RETURN_NOT_OK(master_replication_proxy_->CleanupStaleCDCStreams(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error cleaning up stale CDC streams: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Found " << resp.stale_entries_size() << " stale cdc_state entries";
  if (dry_run) {
    cout << " (dry run)";
  }
  cout << ".\n";
  for (const auto& entry : resp.stale_entries()) {
    cout << "  tablet_id: " << entry.tablet_id()
         << ", stream_id: " << entry.stream_id();
    if (entry.has_colocated_table_id()) {
      cout << ", colocated_table_id: " << entry.colocated_table_id();
    }
    for (const auto& table : entry.tables()) {
      cout << ", table_id: " << table.table_id();
      if (table.has_table_name()) {
        cout << ", table_name: " << table.table_name();
      }
    }
    cout << ", reason: " << entry.reason() << "\n";
  }

  if (!dry_run) {
    cout << "Deleted " << resp.deleted_entries_size() << " stale cdc_state entries.\n";
  }

  return Status::OK();
}

Status ClusterAdminClient::WaitForSetupUniverseReplicationToFinish(
    const string& replication_group_id) {
  master::IsSetupUniverseReplicationDoneRequestPB req;
  req.set_replication_group_id(replication_group_id);
  for (;;) {
    master::IsSetupUniverseReplicationDoneResponsePB resp;
    RpcController rpc;
    rpc.set_timeout(timeout_);
    Status s = master_replication_proxy_->IsSetupUniverseReplicationDone(req, &resp, &rpc);

    if (!s.ok() || resp.has_error()) {
      LOG(WARNING) << "Encountered error while waiting for setup_universe_replication to complete"
                   << " : " << (!s.ok() ? s.ToString() : resp.error().status().message());
    }
    if (resp.has_done() && resp.done()) {
      return StatusFromPB(resp.replication_error());
    }

    // Still processing, wait and then loop again.
    std::this_thread::sleep_for(100ms);
  }
}

using ReplicationBootstrapState = master::SysUniverseReplicationBootstrapEntryPB::State;
Status ClusterAdminClient::WaitForReplicationBootstrapToFinish(const std::string& replication_id) {
  const auto initial_delay = MonoDelta::FromMilliseconds(100);
  const auto delay_increment = MonoDelta::FromMilliseconds(250);
  const auto max_delay_time = MonoDelta::FromSeconds(5);
  auto delay_time = initial_delay;

  master::IsSetupNamespaceReplicationWithBootstrapDoneRequestPB req;
  ReplicationBootstrapState state =
      ReplicationBootstrapState::SysUniverseReplicationBootstrapEntryPB_State_INITIALIZING;
  req.set_replication_group_id(replication_id);
  for (;;) {
    master::IsSetupNamespaceReplicationWithBootstrapDoneResponsePB resp;
    RpcController rpc;
    rpc.set_timeout(timeout_);
    Status s = master_replication_proxy_->IsSetupNamespaceReplicationWithBootstrapDone(
        req, &resp, &rpc);

    if (!s.ok() || resp.has_error()) {
      LOG(WARNING) << Format(
          "Encountered error while waiting for setup_namespace_replication_with_bootstrap to "
          "complete : $0",
          !s.ok() ? s.ToString() : resp.error().status().message());
    }
    if (resp.has_done() && resp.done()) {
      return StatusFromPB(resp.bootstrap_error());
    }
    if (resp.state() != state) {
      state = resp.state();
      delay_time = initial_delay;
      cout << Format(
          "Replication bootstrap in state $0",
          master::SysUniverseReplicationBootstrapEntryPB_State_Name(state)) << endl;
    } else {
      delay_time = std::min(max_delay_time, delay_time + delay_increment);
    }
    // Still processing, wait and then loop again.
    SleepFor(delay_time);
  }
}

Status ClusterAdminClient::SetupNamespaceReplicationWithBootstrap(
    const std::string& replication_id, const std::vector<std::string>& producer_addresses,
    const TypedNamespaceName& ns, bool transactional) {
  if (ns.db_type == YQL_DATABASE_CQL && transactional) {
    return STATUS(
        InvalidArgument, "Transactional replication is not supported for non-YSQL namespace");
  }

  master::SetupNamespaceReplicationWithBootstrapRequestPB req;
  master::SetupNamespaceReplicationWithBootstrapResponsePB resp;
  req.set_replication_id(replication_id);
  req.set_transactional(transactional);
  req.mutable_producer_namespace()->set_name(ns.name);
  req.mutable_producer_namespace()->set_database_type(ns.db_type);

  req.mutable_producer_master_addresses()->Reserve(narrow_cast<int>(producer_addresses.size()));
  for (const auto& addr : producer_addresses) {
    // HostPort::FromString() expects a default port.
    auto hp = VERIFY_RESULT(HostPort::FromString(addr, master::kMasterDefaultPort));
    HostPortToPB(hp, req.add_producer_master_addresses());
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  auto setup_result_status =
      master_replication_proxy_->SetupNamespaceReplicationWithBootstrap(req, &resp, &rpc);

  setup_result_status = WaitForReplicationBootstrapToFinish(replication_id);

  if (resp.has_error()) {
    cout << "Error bootstrapping replication: " << resp.error().status().message() << endl;
    Status status_from_error = StatusFromPB(resp.error().status());

    return status_from_error;
  }

  if (!setup_result_status.ok()) {
    cout << "Error waiting for bootstrap replication to complete: "
          << setup_result_status.message().ToBuffer() << endl;
    return setup_result_status;
  }

  cout << "Replication bootstrap completed successfully, waiting for setup universe replication"
       << endl;

  setup_result_status = WaitForSetupUniverseReplicationToFinish(replication_id);

  if (resp.has_error()) {
    cout << "Error setting up universe replication: " << resp.error().status().message()
          << endl;
    Status status_from_error = StatusFromPB(resp.error().status());

    return status_from_error;
  }

  if (!setup_result_status.ok()) {
    cout << "Error waiting for universe replication setup to complete: "
          << setup_result_status.message().ToBuffer() << endl;
    return setup_result_status;
  }

  cout << "Replication setup successfully" << endl;

  return Status::OK();
}

Status ClusterAdminClient::SetupUniverseReplication(
    const string& replication_group_id, const std::vector<string>& producer_addresses,
    const std::vector<TableId>& tables, const std::vector<string>& producer_bootstrap_ids,
    bool transactional) {
  master::SetupUniverseReplicationRequestPB req;
  master::SetupUniverseReplicationResponsePB resp;
  req.set_replication_group_id(replication_group_id);
  req.set_transactional(transactional);

  req.mutable_producer_master_addresses()->Reserve(narrow_cast<int>(producer_addresses.size()));
  for (const auto& addr : producer_addresses) {
    // HostPort::FromString() expects a default port.
    auto hp = VERIFY_RESULT(HostPort::FromString(addr, master::kMasterDefaultPort));
    HostPortToPB(hp, req.add_producer_master_addresses());
  }

  req.mutable_producer_table_ids()->Reserve(narrow_cast<int>(tables.size()));
  for (const auto& table : tables) {
    req.add_producer_table_ids(table);
  }

  for (const auto& producer_bootstrap_id : producer_bootstrap_ids) {
    req.add_producer_bootstrap_ids(producer_bootstrap_id);
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  auto setup_result_status = master_replication_proxy_->SetupUniverseReplication(req, &resp, &rpc);

  setup_result_status = WaitForSetupUniverseReplicationToFinish(replication_group_id);

  if (resp.has_error()) {
    cout << "Error setting up universe replication: " << resp.error().status().message()
         << endl;
    Status status_from_error = StatusFromPB(resp.error().status());

    return status_from_error;
  }

  // Clean up config files if setup fails to complete.
  if (!setup_result_status.ok()) {
    cout << "Error waiting for universe replication setup to complete: "
         << setup_result_status.message().ToBuffer() << endl;
    return setup_result_status;
  }

  cout << "Replication setup successfully" << endl;
  return Status::OK();
}

Status ClusterAdminClient::DeleteUniverseReplication(
    const std::string& replication_group_id, bool ignore_errors) {
  master::DeleteUniverseReplicationRequestPB req;
  master::DeleteUniverseReplicationResponsePB resp;
  req.set_replication_group_id(replication_group_id);
  req.set_ignore_errors(ignore_errors);

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->DeleteUniverseReplication(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error deleting universe replication: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  if (resp.warnings().size() > 0) {
    cout << "Encountered the following warnings while running delete_universe_replication:"
         << endl;
    for (const auto& warning : resp.warnings()) {
      cout << " - " << warning.message() << endl;
    }
  }

  cout << "Replication deleted successfully" << endl;
  return Status::OK();
}

Status ClusterAdminClient::AlterUniverseReplication(
    const std::string& replication_group_id, const std::vector<std::string>& producer_addresses,
    const std::vector<TableId>& add_tables, const std::vector<TableId>& remove_tables,
    const std::vector<std::string>& producer_bootstrap_ids_to_add,
    const NamespaceId& source_namespace_to_remove, bool remove_table_ignore_errors) {
  master::AlterUniverseReplicationRequestPB req;
  master::AlterUniverseReplicationResponsePB resp;
  req.set_replication_group_id(replication_group_id);
  req.set_remove_table_ignore_errors(remove_table_ignore_errors);

  if (!producer_addresses.empty()) {
    req.mutable_producer_master_addresses()->Reserve(narrow_cast<int>(producer_addresses.size()));
    for (const auto& addr : producer_addresses) {
      // HostPort::FromString() expects a default port.
      auto hp = VERIFY_RESULT(HostPort::FromString(addr, master::kMasterDefaultPort));
      HostPortToPB(hp, req.add_producer_master_addresses());
    }
  }

  if (!add_tables.empty()) {
    req.mutable_producer_table_ids_to_add()->Reserve(narrow_cast<int>(add_tables.size()));
    for (const auto& table : add_tables) {
      req.add_producer_table_ids_to_add(table);
    }

    if (!producer_bootstrap_ids_to_add.empty()) {
      // There must be a bootstrap id for every table id.
      if (producer_bootstrap_ids_to_add.size() != add_tables.size()) {
        cout << "The number of bootstrap ids must equal the number of table ids. "
             << "Use separate alter commands if only some tables are being bootstrapped." << endl;
        return STATUS(InternalError, "Invalid number of bootstrap ids");
      }

      req.mutable_producer_bootstrap_ids_to_add()->Reserve(
          narrow_cast<int>(producer_bootstrap_ids_to_add.size()));
      for (const auto& bootstrap_id : producer_bootstrap_ids_to_add) {
        req.add_producer_bootstrap_ids_to_add(bootstrap_id);
      }
    }
  }

  if (!remove_tables.empty()) {
    req.mutable_producer_table_ids_to_remove()->Reserve(narrow_cast<int>(remove_tables.size()));
    for (const auto& table : remove_tables) {
      req.add_producer_table_ids_to_remove(table);
    }
  }

  if (!source_namespace_to_remove.empty()) {
    req.set_producer_namespace_id_to_remove(source_namespace_to_remove);
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->AlterUniverseReplication(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error altering universe replication: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  if (!add_tables.empty()) {
    // If we are adding tables, then wait for the altered producer to be deleted (this happens
    // once it is merged with the original).
    RETURN_NOT_OK(WaitForSetupUniverseReplicationToFinish(
        xcluster::GetAlterReplicationGroupId(xcluster::ReplicationGroupId(replication_group_id))
            .ToString()));
  }

  cout << "Replication altered successfully" << endl;
  return Status::OK();
}

Status ClusterAdminClient::SetUniverseReplicationEnabled(
    const std::string& replication_group_id, bool is_enabled) {
  master::SetUniverseReplicationEnabledRequestPB req;
  master::SetUniverseReplicationEnabledResponsePB resp;
  req.set_replication_group_id(replication_group_id);
  req.set_is_enabled(is_enabled);
  const string toggle = (is_enabled ? "enabl" : "disabl");

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->SetUniverseReplicationEnabled(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error " << toggle << "ing "
         << "universe replication: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Replication " << toggle << "ed successfully" << endl;
  return Status::OK();
}

Status ClusterAdminClient::PauseResumeXClusterProducerStreams(
    const std::vector<std::string>& stream_ids, bool is_paused) {
  master::PauseResumeXClusterProducerStreamsRequestPB req;
  master::PauseResumeXClusterProducerStreamsResponsePB resp;
  for (const auto& stream_id : stream_ids) {
    req.add_stream_ids(stream_id);
  }
  req.set_is_paused(is_paused);
  const auto toggle = (is_paused ? "paus" : "resum");

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->PauseResumeXClusterProducerStreams(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error " << toggle << "ing "
         << "replication: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << "Replication " << toggle << "ed successfully" << endl;
  return Status::OK();
}

Result<HostPort> ClusterAdminClient::GetFirstRpcAddressForTS() {
  RepeatedPtrField<ListTabletServersResponsePB::Entry> servers;
  RETURN_NOT_OK(ListTabletServers(&servers));
  const auto rpc_address = SelectTabletServerAddress(servers);
  if (rpc_address.host().empty()) {
    return STATUS(NotFound, "Didn't find a server registered with the Master");
  }

  return HostPortFromPB(rpc_address);
}

Status ClusterAdminClient::BootstrapProducer(const TableIds& table_ids) {
  HostPort ts_addr = VERIFY_RESULT(GetFirstRpcAddressForTS());
  auto cdc_proxy = std::make_unique<cdc::CDCServiceProxy>(proxy_cache_.get(), ts_addr);

  cdc::BootstrapProducerRequestPB bootstrap_req;
  cdc::BootstrapProducerResponsePB bootstrap_resp;
  for (const auto& table_id : table_ids) {
    bootstrap_req.add_table_ids(table_id);
  }
  RpcController rpc;
  rpc.set_timeout(MonoDelta::FromSeconds(std::max(timeout_.ToSeconds(), 120.0)));
  RETURN_NOT_OK(cdc_proxy->BootstrapProducer(bootstrap_req, &bootstrap_resp, &rpc));

  if (bootstrap_resp.has_error()) {
    cout << "Error bootstrapping consumer: " << bootstrap_resp.error().status().message()
         << endl;
    return StatusFromPB(bootstrap_resp.error().status());
  }

  if (implicit_cast<size_t>(bootstrap_resp.cdc_bootstrap_ids().size()) != table_ids.size()) {
    cout << "Received invalid number of bootstrap ids: " << bootstrap_resp.ShortDebugString();
    return STATUS(InternalError, "Invalid number of bootstrap ids");
  }

  int i = 0;
  for (const auto& bootstrap_id : bootstrap_resp.cdc_bootstrap_ids()) {
    cout << "table id: " << table_ids[i++] << ", CDC bootstrap id: " << bootstrap_id << endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::WaitForReplicationDrain(
    const std::vector<xrepl::StreamId>& stream_ids, const std::string& target_time) {
  master::WaitForReplicationDrainRequestPB req;
  master::WaitForReplicationDrainResponsePB resp;
  for (const auto& stream_id : stream_ids) {
        req.add_stream_ids(stream_id.ToString());
  }
  // If target_time is not provided, it will be set to current time in the master API.
  if (!target_time.empty()) {
    auto result = HybridTime::ParseHybridTime(target_time);
    if (!result.ok()) {
      return STATUS(InvalidArgument, "Error parsing target_time: " + result.ToString());
    }
    req.set_target_time(result->GetPhysicalValueMicros());
  }
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->WaitForReplicationDrain(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error waiting for replication drain: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  std::unordered_map<xrepl::StreamId, std::vector<TabletId>> undrained_streams;
  for (const auto& stream_info : resp.undrained_stream_info()) {
    undrained_streams[VERIFY_RESULT(xrepl::StreamId::FromString(stream_info.stream_id()))]
        .push_back(stream_info.tablet_id());
  }
  if (!undrained_streams.empty()) {
    cout << "Found undrained replications:" << endl;
    for (const auto& stream_to_tablets : undrained_streams) {
      cout << "- Under Stream " << stream_to_tablets.first << ":" << endl;
      for (const auto& tablet_id : stream_to_tablets.second) {
        cout << "  - Tablet: " << tablet_id << endl;
      }
    }
  } else {
    cout << "All replications are caught-up." << endl;
  }
  return Status::OK();
}

Status ClusterAdminClient::GetReplicationInfo(const std::string& replication_group_id) {
  master::GetReplicationStatusRequestPB req;
  master::GetReplicationStatusResponsePB resp;

  if (!replication_group_id.empty()) {
    req.set_replication_group_id(replication_group_id);
  }

  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->GetReplicationStatus(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error getting replication status: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  cout << resp.DebugString();
  return Status::OK();
}

Result<rapidjson::Document> ClusterAdminClient::GetPersistenceBlockMap() {
  const auto catalog_entry = VERIFY_RESULT(XClusterClient().GetPersistenceBlockMap());

  // Construct database OID->name mapping.
  std::unordered_map<uint32_t, NamespaceName> database_names;
  // A dropped database keeps its entry until master erases it in some corner cases, so name
  // non-running ones too.
  for (const auto& namespace_info : VERIFY_RESULT(yb_client_->ListNamespaces(
           client::IncludeNonrunningNamespaces::kTrue, YQL_DATABASE_PGSQL))) {
    if (auto db_oid = GetPgsqlDatabaseOid(namespace_info.id.id()); db_oid.ok()) {
      database_names[*db_oid] = namespace_info.id.name();
    }
  }

  rapidjson::Document document;
  document.SetObject();
  auto& allocator = document.GetAllocator();
  AddStringField("version", std::to_string(catalog_entry.version()), &document, &allocator);
  rapidjson::Value databases(rapidjson::kArrayType);
  for (const auto& [db_oid, blocked_through_ht_repr] :
       catalog_entry.persistence_block_map().blocked_through_ht()) {
    rapidjson::Value json_entry(rapidjson::kObjectType);
    AddStringField("database_oid", std::to_string(db_oid), &json_entry, &allocator);
    auto it = database_names.find(db_oid);
    AddStringField(
        "database_name", it == database_names.end() ? "" : it->second, &json_entry, &allocator);
    const auto blocked_through_ht = HybridTime::FromPB(blocked_through_ht_repr);
    AddStringField(
        "blocked_through",
        blocked_through_ht == HybridTime::kMax ? "max" : HybridTimeToString(blocked_through_ht),
        &json_entry, &allocator);
    databases.PushBack(json_entry, allocator);
  }
  document.AddMember("databases", databases, allocator);
  return document;
}

Result<rapidjson::Document> ClusterAdminClient::GetXClusterSafeTime(bool include_lag_and_skew) {
  master::GetXClusterSafeTimeRequestPB req;
  master::GetXClusterSafeTimeResponsePB resp;
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->GetXClusterSafeTime(req, &resp, &rpc));

  if (resp.has_error()) {
    cout << "Error getting xCluster safe time values: " << resp.error().status().message() << endl;
    return StatusFromPB(resp.error().status());
  }

  rapidjson::Document document;
  document.SetArray();
  for (const auto& safe_time : resp.namespace_safe_times()) {
    rapidjson::Value json_entry(rapidjson::kObjectType);
    AddStringField("namespace_id", safe_time.namespace_id(), &json_entry, &document.GetAllocator());
    AddStringField(
        "namespace_name", safe_time.namespace_name(), &json_entry, &document.GetAllocator());
    const auto& safe_time_ht = HybridTime::FromPB(safe_time.safe_time_ht());
    AddStringField(
        "safe_time", HybridTimeToString(safe_time_ht), &json_entry, &document.GetAllocator());
    AddStringField(
        "safe_time_epoch", std::to_string(safe_time_ht.GetPhysicalValueMicros()), &json_entry,
        &document.GetAllocator());

    if (include_lag_and_skew) {
      // Print safe lag and skew in seconds with 2 decimal points.
      // Safe time lag is calculated as (current time - current safe time).
      std::string safe_time_lag = FormatDouble(
          MonoDelta::FromMicroseconds(safe_time.safe_time_lag()).ToMilliseconds() / 1000.0);
      AddStringField("safe_time_lag_sec", safe_time_lag, &json_entry, &document.GetAllocator());
      // Safe time skew is calculated as (safe time of most caught up tablet - safe time of
      // laggiest tablet).
      std::string safe_time_skew = FormatDouble(
          MonoDelta::FromMicroseconds(safe_time.safe_time_skew()).ToMilliseconds() / 1000.0);
      AddStringField("safe_time_skew_sec", safe_time_skew, &json_entry, &document.GetAllocator());
    }

    document.PushBack(json_entry, document.GetAllocator());
  }

  return document;
}

Status ClusterAdminClient::XClusterFailover(const std::string& replication_group_id) {
  master::XClusterFailoverRequestPB req;
  master::XClusterFailoverResponsePB resp;
  req.set_replication_group_id(replication_group_id);
  RpcController rpc;
  rpc.set_timeout(timeout_);
  RETURN_NOT_OK(master_replication_proxy_->XClusterFailover(req, &resp, &rpc));
  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }
  return WaitForXClusterFailoverToFinish(replication_group_id);
}

Status ClusterAdminClient::WaitForXClusterFailoverToFinish(
    const std::string& replication_group_id) {
  master::IsXClusterFailoverDoneRequestPB req;
  req.set_replication_group_id(replication_group_id);
  for (;;) {
    master::IsXClusterFailoverDoneResponsePB resp;
    RpcController rpc;
    rpc.set_timeout(timeout_);
    Status s = master_replication_proxy_->IsXClusterFailoverDone(req, &resp, &rpc);

    if (!s.ok() || resp.has_error()) {
      LOG(WARNING) << "Encountered error while waiting for xcluster_failover to complete"
                   << " : " << (!s.ok() ? s.ToString() : resp.error().status().message());
    } else if (resp.has_done() && resp.done()) {
      if (resp.has_failover_error()) {
        return StatusFromPB(resp.failover_error());
      }
      return Status::OK();
    }

    std::this_thread::sleep_for(100ms);
  }
}

Result<bool> ClusterAdminClient::IsXClusterBootstrapRequired(
    const xcluster::ReplicationGroupId& replication_group_id, const NamespaceId namespace_id) {
  SCHECK(!replication_group_id.empty(), InvalidArgument, "Replication group id is empty");

  auto deadline = CoarseMonoClock::now() + timeout_;
  auto promise = std::promise<Result<bool>>();
  RETURN_NOT_OK(XClusterClient().IsBootstrapRequired(
      deadline, replication_group_id, namespace_id,
      [&promise](Result<bool> result) { promise.set_value(std::move(result)); }));
  return promise.get_future().get();
}

Status ClusterAdminClient::WaitForCreateXClusterReplication(
    const xcluster::ReplicationGroupId& replication_group_id,
    const std::string& target_master_addresses) {
  SCHECK(!replication_group_id.empty(), InvalidArgument, "Replication group id is empty");

  for (;;) {
    auto result = XClusterClient().IsCreateXClusterReplicationDone(
        replication_group_id, target_master_addresses);
    if (result && result->done()) {
      return result->status();
    }

    std::this_thread::sleep_for(100ms);
  }
}

Status ClusterAdminClient::WaitForAlterXClusterReplication(
    const xcluster::ReplicationGroupId& replication_group_id,
    const std::string& target_master_addresses) {
  SCHECK(!replication_group_id.empty(), InvalidArgument, "Replication group id is empty");

  for (;;) {
    auto result = XClusterClient().IsAlterXClusterReplicationDone(
        replication_group_id, target_master_addresses);
    if (result && result->done()) {
      return result->status();
    }

    std::this_thread::sleep_for(100ms);
  }
}

Result<master::DumpSysCatalogEntriesResponsePB> ClusterAdminClient::DumpSysCatalogEntries(
    master::SysRowEntryType entry_type, const std::string& entity_id_filter) {
  master::DumpSysCatalogEntriesRequestPB req;
  master::DumpSysCatalogEntriesResponsePB resp;
  req.set_entry_type(entry_type);
  req.set_entity_id_filter(entity_id_filter);

  RpcController rpc;
  rpc.set_timeout(timeout_);

  RETURN_NOT_OK(master_admin_proxy_->DumpSysCatalogEntries(req, &resp, &rpc));

  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return resp;
}

Status ClusterAdminClient::DumpSysCatalogEntriesAction(
    master::SysRowEntryType entry_type, const std::string& folder_path,
    const std::string& entry_id_filter) {
  auto env = Env::Default();
  if (!env->DirExists(folder_path)) {
    RETURN_NOT_OK(env->CreateDir(folder_path));
  }

  const auto resp = VERIFY_RESULT(DumpSysCatalogEntries(entry_type, entry_id_filter));

  std::cout << "Found " << resp.entries().size() << " entries of type "
            << master::SysRowEntryType_Name(entry_type) << std::endl;

  for (const auto& entry : resp.entries()) {
    const auto entity_type = master::SysRowEntryType_Name(entry.entry_type());
    auto file_path = JoinPathSegments(folder_path, Format("$0-$1", entity_type, entry.entity_id()));

    std::cout << std::endl << "Entry Type: " << entity_type << std::endl;
    std::cout << "Entry ID: " << entry.entity_id() << std::endl;
    std::cout << "Path to entry data: " << file_path << std::endl;

    if (env->FileExists(file_path)) {
      RETURN_NOT_OK(env->DeleteFile(file_path));
    }

    RETURN_NOT_OK(WriteStringToFileSync(env, entry.pb_debug_string(), file_path));
  }

  return Status::OK();
}

Status ClusterAdminClient::WriteSysCatalogEntry(
    master::WriteSysCatalogEntryRequestPB::WriteOp operation, master::SysRowEntryType entry_type,
    const std::string& entity_id, const std::string& pb_debug_string) {
  master::WriteSysCatalogEntryRequestPB req;
  master::WriteSysCatalogEntryResponsePB resp;
  req.set_entry_type(entry_type);
  req.set_entity_id(entity_id);
  req.set_pb_debug_string(pb_debug_string);
  req.set_op_type(operation);

  RpcController rpc;
  rpc.set_timeout(timeout_);

  RETURN_NOT_OK(master_admin_proxy_->WriteSysCatalogEntry(req, &resp, &rpc));

  if (resp.has_error()) {
    return StatusFromPB(resp.error().status());
  }

  return Status::OK();
}

Status ClusterAdminClient::WriteSysCatalogEntryAction(
    master::WriteSysCatalogEntryRequestPB::WriteOp operation, master::SysRowEntryType entry_type,
    const std::string& entry_id, const std::string& file_path, bool force) {
  std::cout << "Operation: " << master::WriteSysCatalogEntryRequestPB::WriteOp_Name(operation)
            << std::endl;
  std::cout << "Entry Type: " << master::SysRowEntryType_Name(entry_type) << std::endl;
  std::cout << "Entry Id: " << entry_id << std::endl;

  std::string entity_data;
  if (operation != master::WriteSysCatalogEntryRequestPB::SYS_CATALOG_DELETE) {
    faststring contents;
    RETURN_NOT_OK(ReadFileToString(Env::Default(), file_path, &contents));
    entity_data = contents.ToString();

    auto new_pb = VERIFY_RESULT(master::DebugStringToCatalogEntityPB(entry_type, entity_data));

    if (operation == master::WriteSysCatalogEntryRequestPB::SYS_CATALOG_INSERT) {
      std::cout << "Entry Data: " << std::endl << new_pb->DebugString() << std::endl << std::endl;
    } else {
      const auto resp = VERIFY_RESULT(DumpSysCatalogEntries(entry_type, entry_id));
      SCHECK_EQ(
          resp.entries().size(), 1, InvalidArgument,
          "Invalid number of entries match the entity id");

      auto old_pb = VERIFY_RESULT(
          master::DebugStringToCatalogEntityPB(entry_type, resp.entries(0).pb_debug_string()));

      string diff_str;
      SCHECK(!pb_util::ArePBsEqual(*old_pb, *new_pb, &diff_str), InvalidArgument, "No changes");

      std::cout << "Entity diff: " << std::endl << diff_str << std::endl;
    }
  }
  std::cout << std::endl;

  if (!force) {
    std::cout << "WARNING: Incorrect modifications to the YugabyteDB system catalog can lead to "
                 "outages, corruptions or data loss!"
              << std::endl;
    std::cout << "Are you sure you want to proceed? (y/N)" << std::endl;
    std::string answer;
    std::cin >> answer;
    SCHECK(answer == "y" || answer == "Y", InvalidArgument, "Aborted");
  }

  RETURN_NOT_OK(WriteSysCatalogEntry(operation, entry_type, entry_id, entity_data));

  std::cout << std::endl << "Successfully updated the YugabyteDB system catalog." << std::endl;
  return Status::OK();
}

// Hashes [start_key, end_key) of one table at one read time, folding the per-tablet answers into a
// single total. Visits tablets in key order so a spent max_rows leaves nothing unhashed behind the
// continuation key, and fails rather than combine tablets that hashed under different schemes.
Result<TableHashTotals> ClusterAdminClient::ComputeTableXorHash(
    const TableId& table_id, uint64_t read_ht, Slice start_key, Slice end_key,
    std::ostream* verbose, uint64_t max_rows) {
  TableHashTotals totals;
  const bool has_key_range = !start_key.empty() || !end_key.empty();

  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablet_locations;
  RETURN_NOT_OK(yb_client_->GetTabletsFromTableId(table_id, /*max_tablets=*/0, &tablet_locations));
  if (verbose) {
    *verbose << "Processing " << tablet_locations.size() << " tablets for table " << table_id
             << std::endl;
  }

  // Bounds are compared against tablet partition keys below, so both have to live in the same byte
  // space. For a hash table a partition key is a bare 2-byte hash, while the continuation key a
  // capped scan hands back is a full encoded row key, which byte-compares as larger than almost
  // every 2-byte bound. Lift both sides into the encoded space first. GetEncodedPartitionKey is the
  // identity for a range table, so this is a no-op there.
  const auto table_info =
      VERIFY_RESULT(yb_client_->GetYBTableInfoById(table_id, /* include_hidden = */ false));
  const auto& partition_schema = table_info.partition_schema;
  // A 2-byte key is a partition key and gets encoded; anything else is either empty or already an
  // encoded continuation key, and passes through untouched.
  auto to_encoded_key = [&partition_schema](Slice key) -> Result<std::string> {
    if (key.size() != dockv::PartitionSchema::kPartitionKeySize) {
      return key.ToBuffer();
    }
    return partition_schema.GetEncodedPartitionKey(key.ToBuffer());
  };
  const auto encoded_start_key = VERIFY_RESULT(to_encoded_key(start_key));
  const auto encoded_end_key = VERIFY_RESULT(to_encoded_key(end_key));
  // start_key is inclusive and end_key exclusive, so a bounded range must have start < end. The
  // check belongs here rather than in the CLI because only the encoded forms are comparable: a
  // hash continuation key and a 2-byte hash bound order differently as raw bytes. An empty bound is
  // unbounded on that side and imposes no ordering constraint.
  SCHECK(
      encoded_start_key.empty() || encoded_end_key.empty() ||
          encoded_start_key < encoded_end_key,
      InvalidArgument,
      "start_key must be strictly less than end_key (start_key is inclusive, end_key exclusive)");

  HybridTime ht;
  if (!read_ht) {
    // Ask the cluster for the time, not this machine. yb-admin runs anywhere, and a fast local
    // clock would name a read time no replica has reached.
    server::ServerClockRequestPB clock_req;
    server::ServerClockResponsePB clock_resp;
    RpcController clock_rpc;
    clock_rpc.set_timeout(timeout_);
    server::GenericServiceProxy generic_proxy(proxy_cache_.get(), leader_addr_);
    RETURN_NOT_OK_PREPEND(
        generic_proxy.ServerClock(clock_req, &clock_resp, &clock_rpc),
        Format("Unable to read the cluster clock from master $0", leader_addr_));
    SCHECK_FORMAT(
        clock_resp.has_hybrid_time(), IllegalState, "Master $0 returned no hybrid time",
        leader_addr_);
    RETURN_NOT_OK(ht.FromUint64(clock_resp.hybrid_time()));
  } else {
    RETURN_NOT_OK(ht.FromUint64(read_ht));
  }
  totals.read_ht = ht.ToUint64();
  if (verbose) {
    *verbose << "Read HT: " << ht << std::endl;
  }

  // The first tablet to answer, whose scheme every later one is held to. Empty until then, which is
  // also how a range that hashed nothing leaves hash_scheme_version unset.
  TabletId scheme_source_tablet;

  // Each entry is (encoded partition_key_start, tablet). The encoded form is carried alongside so
  // the sort below orders tablets in the same byte space as every other comparison here.
  std::vector<std::pair<std::string, const master::TabletLocationsPB*>> overlapping;
  overlapping.reserve(tablet_locations.size());
  for (const auto& location : tablet_locations) {
    auto tablet_start = VERIFY_RESULT(to_encoded_key(location.partition().partition_key_start()));
    // When a key range is requested, skip tablets that do not overlap it. Each cluster resolves the
    // (logical) partition-key range to whatever tablets it happens to own, so this filtering is
    // cluster-independent even when tablet boundaries differ across clusters.
    if (has_key_range) {
      const auto tablet_end =
          VERIFY_RESULT(to_encoded_key(location.partition().partition_key_end()));
      if (!PartitionRangeOverlaps(tablet_start, tablet_end, encoded_start_key, encoded_end_key)) {
        continue;
      }
    }
    overlapping.emplace_back(std::move(tablet_start), &location);
  }
  // The cap has to be spent on tablets in key order, otherwise the continuation key would report a
  // resume point with unhashed tablets left behind it. Ordering is harmless when there is no cap.
  // Sorting on the encoded start keeps this in the same byte space as the bounds comparisons above.
  // Raw keys happen to sort the same way today, but relying on that would leave one comparison here
  // reading a different space from every other.
  std::sort(overlapping.begin(), overlapping.end(), [](const auto& lhs, const auto& rhs) {
    return lhs.first < rhs.first;
  });

  for (const auto& [encoded_tablet_start, location_ptr] : overlapping) {
    const auto& location = *location_ptr;
    if (max_rows > 0 && totals.row_count >= max_rows) {
      // Previous tablet hashed exactly the remaining budget. Continue from this tablet's start
      // if it is still inside the requested range. Report the encoded form, not the raw partition
      // key: a caller compares this against range bounds, which are encoded, and for a hash table
      // the two spaces order differently. Handing back the raw 2-byte key lets a bound read as
      // already passed, ending a range with tablets inside it still unhashed.
      if ((encoded_start_key.empty() || encoded_tablet_start >= encoded_start_key) &&
          (encoded_end_key.empty() || encoded_tablet_start < encoded_end_key)) {
        totals.next_key = encoded_tablet_start;
      }
      break;
    }

    auto leader_replica = std::find_if(
        location.replicas().begin(), location.replicas().end(),
        [](const auto& replica) { return replica.role() == PeerRole::LEADER; });
    SCHECK_FORMAT(
        leader_replica != location.replicas().end(), NotFound,
        "Leader replica not found for tablet $0", location.tablet_id());

    const auto rpc_address = SelectServerAddress(leader_replica->ts_info());
    SCHECK_FORMAT(
        !rpc_address.host().empty(), NotFound,
        "Leader replica for tablet $0 has no RPC address registered", location.tablet_id());

    auto addr = HostPort::FromPB(rpc_address);
    auto tserver_proxy =
        std::make_unique<tserver::TabletServerServiceProxy>(proxy_cache_.get(), addr);
    tserver::DumpTabletDataRequestPB req;
    tserver::DumpTabletDataResponsePB resp;
    RpcController rpc;
    rpc.set_timeout(timeout_);
    req.set_tablet_id(location.tablet_id());
    req.set_read_ht(ht.ToUint64());
    req.set_table_id(table_id);
    req.set_max_wait_ms(FLAGS_read_time_wait_ms);
    // The same global bounds are passed to every overlapping tablet unchanged: each tablet's scan
    // only sees rows within its own partition, so the bounds effectively clamp to that tablet.
    if (!start_key.empty()) {
      req.set_start_key(start_key.cdata(), start_key.size());
    }
    if (!end_key.empty()) {
      req.set_end_key(end_key.cdata(), end_key.size());
    }
    if (max_rows > 0) {
      req.set_max_rows(max_rows - totals.row_count);
    }
    RETURN_NOT_OK(tserver_proxy->DumpTabletData(req, &resp, &rpc));
    if (resp.has_error()) {
      // The server's message does not say which tablet or which server it came from.
      return StatusFromPB(resp.error().status())
          .CloneAndPrepend(Format("Tablet $0 on $1", location.tablet_id(), addr));
    }
    // A tserver that predates the field is reported as scheme 0, not as "same as everyone else":
    // during a rolling upgrade it really is hashing differently from its upgraded peers.
    const uint32_t tablet_scheme = resp.hash_scheme_version();
    if (verbose) {
      *verbose << "Tablet ID: " << location.tablet_id() << std::endl;
      *verbose << "\tRow count: " << resp.row_count() << std::endl;
      *verbose << "\tXOR hash: " << resp.xor_hash() << std::endl;
      *verbose << "\tHash scheme version: " << tablet_scheme << std::endl;
      *verbose << std::endl;
    }
    // Tablet hashes fold into one total only when every tablet hashed the same way. Mid-upgrade the
    // leaders of one table can sit on binaries of different versions, and xoring their hashes
    // together yields a number that matches nothing on either scheme.
    if (scheme_source_tablet.empty()) {
      totals.hash_scheme_version = tablet_scheme;
      scheme_source_tablet = location.tablet_id();
    } else if (tablet_scheme != *totals.hash_scheme_version) {
      return STATUS_FORMAT(
          IllegalState,
          "Tablets of table $0 hashed under different schemes, so their hashes cannot be combined: "
          "tablet $1 reports version $2, tablet $3 on $4 reports version $5. This is expected "
          "while an upgrade is in progress; re-run once every tserver is on the same version.",
          table_id, scheme_source_tablet, *totals.hash_scheme_version, location.tablet_id(), addr,
          tablet_scheme);
    }
    totals.xor_hash ^= resp.xor_hash();
    totals.row_count += resp.row_count();
    if (max_rows > 0 && resp.has_next_key() && !resp.next_key().empty()) {
      totals.next_key = resp.next_key();
      break;
    }
  }

  return totals;
}

// Prints the totals for `yb-admin get_table_hash`. ComputeTableXorHash does the hashing and streams
// the per-tablet lines; this only reports the summary.
Status ClusterAdminClient::GetTableXorHash(
    const TableId& table_id, uint64_t read_ht, Slice start_key, Slice end_key, uint64_t max_rows) {
  auto totals = VERIFY_RESULT(
      ComputeTableXorHash(table_id, read_ht, start_key, end_key, &std::cout, max_rows));
  std::cout << "Total row count: " << totals.row_count << std::endl;
  std::cout << "Total XOR hash: " << totals.xor_hash << std::endl;
  // Lets two hashes taken by hand be checked for comparability first. Absent when no tablet was
  // hashed.
  if (totals.hash_scheme_version) {
    std::cout << "Hash scheme version: " << *totals.hash_scheme_version << std::endl;
  }
  if (!totals.next_key.empty()) {
    std::cout << "Next key: " << strings::b2a_hex(totals.next_key) << std::endl;
  }
  return Status::OK();
}

Result<SchemaFingerprint> ClusterAdminClient::GetSchemaFingerprint(const TableId& table_id) {
  auto info = VERIFY_RESULT(yb_client_->GetYBTableInfoById(table_id, /* include_hidden = */ false));
  // A catalog schema always carries column ids, so rejecting one here means the
  // master returned something malformed. Prepended because its message names no table, and the
  // table is what an operator needs to act on it.
  return VERIFY_RESULT_PREPEND(
      BuildSchemaFingerprint(info.schema),
      Format("Cannot fingerprint schema of table $0", table_id));
}

Result<bool> ClusterAdminClient::IsVectorIndex(const TableId& table_id) {
  const auto info =
      VERIFY_RESULT(yb_client_->GetYBTableInfoById(table_id, /* include_hidden = */ false));
  return info.index_info && info.index_info->is_vector_index();
}

Result<std::vector<client::YBTableName>> ClusterAdminClient::ListUserTablesInNamespaceOf(
    const TableId& table_id) {
  const auto info =
      VERIFY_RESULT(yb_client_->GetYBTableInfoById(table_id, /* include_hidden = */ false));
  const auto& table_name = info.table_name;
  SCHECK_FORMAT(
      !table_name.namespace_id().empty(), IllegalState, "Table $0 reported no namespace id",
      table_id);
  master::NamespaceIdentifierPB ns;
  ns.set_id(table_name.namespace_id());
  // The id is what resolves the namespace. GetTableSchema leaves the type unset, so this carries
  // UNKNOWN, which the master ignores when an id is present.
  ns.set_database_type(table_name.namespace_type());
  return yb_client_->ListUserTables(ns, /* include_indexes = */ true);
}

Result<std::vector<KeyRange>> ClusterAdminClient::ListTableKeyRanges(const TableId& table_id) {
  google::protobuf::RepeatedPtrField<master::TabletLocationsPB> tablet_locations;
  RETURN_NOT_OK(yb_client_->GetTabletsFromTableId(table_id, /*max_tablets=*/0, &tablet_locations));
  const auto table_info =
      VERIFY_RESULT(yb_client_->GetYBTableInfoById(table_id, /* include_hidden = */ false));
  const auto& partition_schema = table_info.partition_schema;

  // Returned encoded, not as raw partition keys. A hash table's partition key is a bare 2-byte
  // hash, while the continuation key a capped scan hands back is a full encoded row key, and the
  // two do not byte-compare: an encoded key is larger than almost every 2-byte bound. Since a
  // range's end is compared against continuation keys to decide when the range is covered, a raw
  // bound would declare the range finished on its first capped slice. GetEncodedPartitionKey is the
  // identity for a range table, so this is a no-op there.
  auto encode = [&partition_schema](const std::string& key) -> Result<std::string> {
    if (key.size() != dockv::PartitionSchema::kPartitionKeySize) {
      return key;
    }
    return partition_schema.GetEncodedPartitionKey(key);
  };

  std::vector<KeyRange> ranges;
  ranges.reserve(tablet_locations.size());
  for (const auto& location : tablet_locations) {
    ranges.push_back(
        KeyRange{
            .start = VERIFY_RESULT(encode(location.partition().partition_key_start())),
            .end = VERIFY_RESULT(encode(location.partition().partition_key_end()))});
  }
  // Ranges are verified independently so order does not affect the result, but a stable order keeps
  // a sequential run's output reproducible.
  std::sort(ranges.begin(), ranges.end(), [](const KeyRange& lhs, const KeyRange& rhs) {
    return lhs.start < rhs.start;
  });
  return ranges;
}

Result<uint64_t> ClusterAdminClient::GetXClusterSafeTimeForTable(const TableId& table_id) {
  const auto info =
      VERIFY_RESULT(yb_client_->GetYBTableInfoById(table_id, /* include_hidden = */ false));
  const auto& namespace_id = info.table_name.namespace_id();
  // Defensive and untested: a table the master returned always carries a namespace id, and the
  // safe time RPC would fail obscurely on an empty one.
  SCHECK_FORMAT(
      !namespace_id.empty(), IllegalState, "Table $0 reported no namespace id", table_id);
  // Every way of not getting a usable time ends in the same advice, which the master's own wording
  // ("Could not find safe time entry for namespace ...") does not carry. This is what an operator
  // sees when the universe has no inbound transactional replication, the common way here.
  const auto no_safe_time_advice = Format(
      "no usable xCluster safe time for namespace $0. A read time is resolved from the target's "
      "xCluster safe time, which exists only while transactional (or automatic-mode) xCluster "
      "replication is inbound and has been computed; verification cannot safely distinguish "
      "replication lag from divergence without it",
      namespace_id);
  // NONE keeps every replicated table in the namespace in the minimum, including the ddl_queue
  // table. Filtering it out would hand back a time ahead of a pending DDL.
  const auto safe_time = VERIFY_RESULT_PREPEND(
      yb_client_->GetXClusterSafeTimeForNamespace(
          namespace_id, master::XClusterSafeTimeFilter::NONE),
      no_safe_time_advice);
  // kInvalid / kMin / kMax all mean some tablet of the namespace has not reported yet; reading at
  // one would fail obscurely or silently read where the data has not reached. Defensive and
  // untested: the master reports a namespace with no computed safe time as an error instead.
  SCHECK_FORMAT(
      !safe_time.is_special(), IllegalState, "$0 (safe time is $1)", no_safe_time_advice,
      safe_time);
  return safe_time.ToUint64();
}

Result<SliceVerifyOutcome> ClusterAdminClient::VerifyXClusterSliceAgainst(
    ClusterAdminClient* source, const SliceVerifyRequest& req) {
  SCHECK(source != nullptr, InvalidArgument, "source cluster client is required");
  auto fetch = [](ClusterAdminClient* client) {
    return [client](const TableId& table_id) { return client->GetSchemaFingerprint(table_id); };
  };
  auto hash = [](ClusterAdminClient* client) {
    return [client](
               const TableId& table_id, uint64_t read_ht, Slice start_key, Slice end_key,
               uint64_t max_rows) {
      return client->ComputeTableXorHash(
          table_id, read_ht, start_key, end_key, /* verbose = */ nullptr, max_rows);
    };
  };
  auto safe_time = GetXClusterSafeTimeForTable(req.target_table_id);
  if (!safe_time.ok()) {
    return BaseSliceOutcome(
        req, ClassifyStatus(safe_time.status(), XClusterClassifyContext::kHash),
        Format("unable to resolve the target's xCluster safe time: $0", safe_time.status()));
  }
  if (req.read_ht && req.read_ht > *safe_time) {
    return BaseSliceOutcome(
        req, XClusterVerifyResult::kTryAgain,
        Format(
            "requested read time $0 is ahead of the target's xCluster safe time $1, so the "
            "target has not necessarily applied everything the source holds at that time. "
            "Nothing was compared; retry once the target has caught up, or verify at a read time "
            "at or below the safe time.",
            req.read_ht, *safe_time));
  }
  // Drawn from the target rather than the source clock. The target's xCluster safe time is a
  // source-cluster hybrid time already applied here, so both sides can read it immediately. Naming
  // the source's current time instead would make every slice wait out the replication lag, and
  // report the ordinary lag that outlives the wait as kTryAgain.
  ResolveReadTimeFn resolve_read_time = [safe_time = *safe_time]() {
    return safe_time;
  };
  return VerifyXClusterSlice(
      req, fetch(source), fetch(this), hash(source), hash(this), resolve_read_time);
}

namespace {

// A colocation parent names the tables sharing its replicated tablet but contains no user rows.
template <typename AddPairFn>
Status ExpandColocationParent(
    ClusterAdminClient* source, ClusterAdminClient* target, const TableId& source_parent,
    const TableId& target_parent, const AddPairFn& add_pair,
    std::vector<std::string>* unpaired) {
  const auto source_tables = VERIFY_RESULT(source->ListUserTablesInNamespaceOf(source_parent));
  const auto target_tables = VERIFY_RESULT(target->ListUserTablesInNamespaceOf(target_parent));

  using TableKey = std::pair<std::string, std::string>;
  auto key_of = [](const client::YBTableName& name) {
    return TableKey(name.pgschema_name(), name.table_name());
  };
  auto describe = [](const client::YBTableName& name) {
    return name.pgschema_name().empty()
               ? name.table_name()
               : Format("$0.$1", name.pgschema_name(), name.table_name());
  };
  auto never_replicated = [](const client::YBTableName& name) {
    return name.pgschema_name() == xcluster::kDDLQueuePgSchemaName &&
           name.table_name() == xcluster::kDDLReplicatedTableName;
  };

  std::map<TableKey, client::YBTableName> target_by_key;
  std::set<TableKey> ambiguous;
  for (const auto& table : target_tables) {
    if (never_replicated(table)) {
      continue;
    }
    if (!target_by_key.emplace(key_of(table), table).second) {
      ambiguous.insert(key_of(table));
    }
  }

  for (const auto& table : source_tables) {
    if (never_replicated(table)) {
      continue;
    }
    if (ambiguous.contains(key_of(table))) {
      unpaired->push_back(Format(
          "$0 ($1) matches more than one table on the target by schema and name; it cannot be "
          "paired unambiguously", describe(table), table.table_id()));
      target_by_key.erase(key_of(table));
      continue;
    }
    const auto it = target_by_key.find(key_of(table));
    if (it == target_by_key.end()) {
      unpaired->push_back(Format(
          "$0 ($1) is on the source and not the target", describe(table), table.table_id()));
      continue;
    }
    RETURN_NOT_OK(add_pair(table.table_id(), it->second.table_id()));
    target_by_key.erase(it);
  }
  for (const auto& [key, table] : target_by_key) {
    unpaired->push_back(Format(
        "$0 ($1) is on the target and not the source", describe(table), table.table_id()));
  }
  return Status::OK();
}

}  // namespace

Status ClusterAdminClient::VerifyXClusterGroup(
    const xcluster::ReplicationGroupId& replication_group_id,
    const GroupVerifyOptions& options,
    const std::unordered_set<TableId>& skip_source_table_ids,
    const std::string& source_certs_dir) {
  const auto group_info = VERIFY_RESULT(
      XClusterClient().GetUniverseReplicationInfo(replication_group_id));
  SCHECK_FORMAT(
      !group_info.source_master_addrs.empty(), NotSupported,
      "replication group $0 does not report structured source master addresses; upgrade the target "
      "masters before verification",
      replication_group_id);
  SCHECK_FORMAT(
      group_info.automatic_ddl_mode, NotSupported,
      "verification of replication group $0 requires automatic-mode xCluster, because its "
      "certified safe time distinguishes replication lag from divergence",
      replication_group_id);
  const auto source_master_addrs =
      HostPort::ToCommaSeparatedString(group_info.source_master_addrs);
  ClusterAdminClient source(source_master_addrs, timeout_, source_certs_dir);
  RETURN_NOT_OK_PREPEND(
      source.Init(),
      Format("Unable to connect to source masters at [$0]", source_master_addrs));

  std::vector<TablePairToVerify> pairs;
  std::vector<std::string> unpaired;
  size_t skipped = 0;
  std::unordered_set<TableId> matched_skips;
  std::unordered_set<TableId> seen_source;
  auto add_pair = [&](const TableId& source_table_id, const TableId& target_table_id) -> Status {
    if (!seen_source.insert(source_table_id).second) {
      return Status::OK();
    }
    if (skip_source_table_ids.contains(source_table_id)) {
      ++skipped;
      matched_skips.insert(source_table_id);
      std::cerr << "Skipping table " << source_table_id
                << " (skip_source_table_ids); it will not be verified" << std::endl;
      return Status::OK();
    }
    if (target_table_id.empty()) {
      unpaired.push_back(Format(
          "$0 has no target table in this group; it may not be fully set up yet",
          source_table_id));
      return Status::OK();
    }
    const auto source_is_vector_index = VERIFY_RESULT(source.IsVectorIndex(source_table_id));
    const auto target_is_vector_index = VERIFY_RESULT(IsVectorIndex(target_table_id));
    if (source_is_vector_index || target_is_vector_index) {
      if (source_is_vector_index != target_is_vector_index) {
        unpaired.push_back(Format(
            "$0 and $1 disagree on whether the table is a vector index",
            source_table_id, target_table_id));
      } else {
        std::cerr << "Skipping vector index " << source_table_id
                  << "; verify does not hash vector index data" << std::endl;
      }
      return Status::OK();
    }
    pairs.push_back(TablePairToVerify{
        .source_table_id = source_table_id, .target_table_id = target_table_id});
    return Status::OK();
  };

  std::vector<std::pair<TableId, TableId>> colocation_parents;
  for (const auto& table : group_info.table_infos) {
    if (xcluster::IsSequencesDataAlias(table.source_table_id) ||
        xcluster::IsSequencesDataAlias(table.target_table_id)) {
      std::cerr << "Skipping sequences data for replication group " << replication_group_id
                << "; verify does not hash sequence data" << std::endl;
      continue;
    }
    if (IsColocationParentTableId(table.source_table_id) ||
        IsColocationParentTableId(table.target_table_id)) {
      colocation_parents.emplace_back(table.source_table_id, table.target_table_id);
      continue;
    }
    RETURN_NOT_OK(add_pair(table.source_table_id, table.target_table_id));
  }

  for (const auto& [source_parent, target_parent] : colocation_parents) {
    if (target_parent.empty()) {
      unpaired.push_back(Format(
          "$0 has no target colocation parent in this group; it may not be fully set up yet",
          source_parent));
      continue;
    }
    RETURN_NOT_OK_PREPEND(
        ExpandColocationParent(
            &source, this, source_parent, target_parent, add_pair, &unpaired),
        Format("Unable to expand colocation parent $0", source_parent));
  }

  for (const auto& id : skip_source_table_ids) {
    if (!matched_skips.contains(id)) {
      std::cerr << "Warning: skip_source_table_ids named " << id
                << ", which is not a source table in this group; it skipped nothing" << std::endl;
    }
  }
  SCHECK_FORMAT(
      !pairs.empty() || skipped == 0, InvalidArgument,
      "every table in replication group $0 was skipped by skip_source_table_ids, so nothing was "
      "verified", replication_group_id);
  const auto unpaired_detail = unpaired.empty() ? std::string() : Format(": $0", unpaired);
  SCHECK_FORMAT(
      !pairs.empty(), NotFound, "replication group $0 has no tables to verify$1",
      replication_group_id, unpaired_detail);

  auto summary = VERIFY_RESULT(VerifyXClusterTablePairs(
      pairs, options,
      [this, &source](const SliceVerifyRequest& req) {
        return VerifyXClusterSliceAgainst(&source, req);
      },
      [&source](const TableId& table_id) {
        return source.ListTableKeyRanges(table_id);
      },
      [](const SliceVerifyOutcome& outcome) {
        std::cout << SliceVerifyOutcomeToJsonLine(outcome) << std::endl;
      }));
  if (!unpaired.empty()) {
    summary.unpaired = std::move(unpaired);
    ApplyVerdict(&summary, XClusterVerifyResult::kSchemaMismatch);
  }
  std::cout << GroupVerifySummaryToJson(summary) << std::endl;
  SCHECK_FORMAT(
      summary.result == XClusterVerifyResult::kMatch, IllegalState,
      "verify finished as $0; see the summary above", ToCString(summary.result));
  return Status::OK();
}

Status ClusterAdminClient::AreNodesSafeToTakeDown(
    const std::vector<std::string>& tserver_uuids, const std::vector<std::string>& master_uuids,
    int follower_lag_bound_ms) {
  return yb_client_->AreNodesSafeToTakeDown(tserver_uuids, master_uuids, follower_lag_bound_ms);
}

client::XClusterClient ClusterAdminClient::XClusterClient() {
  return client::XClusterClient(*yb_client_);
}

string RightPadToUuidWidth(const string &s) {
  return RightPadToWidth(s, kNumCharactersInUuid);
}

Result<TypedNamespaceName> ParseNamespaceName(const std::string& full_namespace_name,
                                              const YQLDatabase default_if_no_prefix) {
  const auto parts = SplitByDot(full_namespace_name);
  return ResolveNamespaceName(parts.prefix, parts.value, default_if_no_prefix);
}

void AddStringField(
    const char* name, const std::string& value, rapidjson::Value* out,
    rapidjson::Value::AllocatorType* allocator) {
  rapidjson::Value json_value(value.c_str(), *allocator);
  out->AddMember(rapidjson::StringRef(name), json_value, *allocator);
}

string HybridTimeToString(HybridTime ht) {
  return Timestamp(ht.GetPhysicalValueMicros()).ToHumanReadableTime();
}

}  // namespace tools
}  // namespace yb
