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
#pragma once

#include <functional>
#include <memory>

#include "yb/common/common.fwd.h"

#include "yb/gutil/ref_counted.h"

#include "yb/tablet/tablet.fwd.h"

#include "yb/util/enums.h"
#include "yb/util/math_util.h"
#include "yb/util/status_fwd.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb::tablet {

class AbstractTablet;

class OperationDriver;
typedef scoped_refptr<OperationDriver> OperationDriverPtr;

class RaftGroupMetadata;
typedef scoped_refptr<RaftGroupMetadata> RaftGroupMetadataPtr;

class Tablet;
typedef std::shared_ptr<Tablet> TabletPtr;
typedef std::weak_ptr<Tablet> TabletWeakPtr;

struct TableInfo;
typedef std::shared_ptr<TableInfo> TableInfoPtr;

class TabletPeer;
typedef std::shared_ptr<TabletPeer> TabletPeerPtr;
typedef std::weak_ptr<TabletPeer> TabletPeerWeakPtr;

class ChangeMetadataOperation;
class CloneOperation;
class Operation;
class OperationFilter;
class PersistenceGate;
class SnapshotCoordinator;
class SnapshotOperation;
class SplitOperation;
class TabletContext;
class TabletMetrics;
class TabletMetricsHolder;
class TabletSnapshots;
class TabletSplitter;
class TabletStatusListener;
class TabletVectorIndexes;
class TransactionCoordinator;
class TransactionCoordinatorContext;
class TransactionIntentApplier;
class TransactionParticipant;
class TransactionParticipantContext;
class TransactionStatePB;
class TruncateOperation;
class TruncatePB;
class UpdateTxnOperation;
class VectorIndexCheckResultPB;
class VectorIndexList;
class WriteOperation;
class WriteQuery;
class WriteQueryContext;

struct CreateSnapshotData;
struct DocDbPersistentState;
struct VectorIndexPersistentState;
struct PgsqlReadRequestResult;
struct TierMigrationStatus;
struct QLReadRequestResult;
struct RemoveIntentsData;
struct TabletInitData;
struct TierMigrationHooks;
struct TransactionApplyData;
struct TransactionStatusInfo;

YB_DEFINE_ENUM(FlushMode, (kSync)(kAsync));
YB_DEFINE_ENUM(RequireLease, (kFalse)(kTrue)(kFallbackToFollower));
YB_STRONGLY_TYPED_BOOL(AbortOps);
YB_STRONGLY_TYPED_BOOL(AllowLogLookup);
YB_STRONGLY_TYPED_BOOL(Destroy);
YB_STRONGLY_TYPED_BOOL(DisableFlushOnShutdown);
YB_STRONGLY_TYPED_BOOL(IsSysCatalogTablet);
YB_STRONGLY_TYPED_BOOL(ResolveTransactionStatuses);
YB_STRONGLY_TYPED_BOOL(ShouldAbortActiveTransactions);
YB_STRONGLY_TYPED_BOOL(TransactionsEnabled);
YB_STRONGLY_TYPED_BOOL(IncludeVectorIndexes);
YB_STRONGLY_TYPED_BOOL(VectorIndexOnly);

enum class FlushFlags {
  kNone = 0,

  kRegular = 1,
  kIntents = 2,
  kNoScopedOperation = 4,
  kVectorIndexes = 8,

  kAllDbs = kRegular | kIntents | kVectorIndexes
};

// Selects which of the three CDC retention barriers a revision request should move.
// The default moves all of them, as was always done before per-barrier selection was added.
struct CDCRetentionBarrierMoveSelector {
  bool move_cdc_min_replicated_index = true;
  bool move_cdc_sdk_min_checkpoint_op_id = true;
  bool move_cdc_sdk_safe_time = true;
};

// Returns an error if a YSQL op with the given YSQL lease stamp must not be replicated.
using YsqlLeaseCheckFunc = std::function<Status(const LWYsqlLeaseStampPB& stamp)>;

} // namespace yb::tablet
