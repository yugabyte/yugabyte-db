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
#include <vector>

#include "yb/storage/storage_fwd.h"

#include "yb/util/scope_exit.h"
#include "yb/util/slice.h"
#include "yb/util/strongly_typed_bool.h"
#include "yb/util/strongly_typed_uuid.h"

namespace yb::vector_index {

struct SearchOptions;
class VectorPayloadMap;

// See VectorLSMInsertContext::chunk_holds.
using VectorLSMChunkHold = CancelableScopeExit<std::function<void()>>;
using VectorLSMChunkHolds = std::vector<VectorLSMChunkHold>;

// See VectorLSM::StartFlushDrain.
YB_STRONGLY_TYPED_BOOL(FlushMutableChunk);
// See VectorLSMInsertContext::wait_for_free_tasks.
YB_STRONGLY_TYPED_BOOL(WaitForFreeTasks);

// Vector Id is a unique identifier of a vector (unique inside a particular vector index table).
// A value of a vector id never gets reused, even if the same vector is deleted and re-inserted
// later.
YB_STRONGLY_TYPED_UUID_DECL(VectorId);

// Filter for search candidates. Receives the vector id and the payload attached to the vector
// (empty when the vector has no payload).
using VectorFilter = std::function<bool(const VectorId&, Slice)>;

using FrontiersModifier = std::function<void(storage::UserFrontiers&)>;

} // namespace yb::vector_index
