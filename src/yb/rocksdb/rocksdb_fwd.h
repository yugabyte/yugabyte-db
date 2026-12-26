//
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
//

#pragma once

#include <memory>

#include <boost/container/container_fwd.hpp>

#include "yb/util/enums.h"
#include "yb/util/strongly_typed_bool.h"

namespace yb {
class WritableFile;
}

namespace rocksdb {

using yb::WritableFile;

class Arena;
class BoundaryValuesExtractor;
class Cache;
class CompactionContext;
class CompactionFeed;
class DataBlockAwareIndexInternalIterator;
class DB;
class DirectWriteHandler;
class Env;
class FilterPolicy;
class MemTable;
class InternalIterator;
class InternalKeyComparator;
class Iterator;
class ReadFileFilter;
class SstFileIndexIterators;
class Statistics;
class IteratorFilter;
class TableReader;
class WriteBatch;

struct BlockBasedTableOptions;
struct CompactionContextOptions;
struct CompactionInputFiles;
struct FilterKeyCache;
struct FileMetaData;
struct KeyValueEntry;
struct Options;
struct QueryOptions;
struct ReadOptions;
struct TableBuilderOptions;
struct TableProperties;

template <typename IteratorType, bool kSkipLastEntry>
class IteratorWrapperBase;
using IteratorWrapper = IteratorWrapperBase<InternalIterator, /* kSkipLastEntry = */ false>;

template <typename IteratorType>
class MergingIterator;

template <typename IteratorWrapperType>
class MergeIteratorBuilderBase;
using MergeIteratorBuilder = MergeIteratorBuilderBase<IteratorWrapper>;

using CompactionContextPtr = std::unique_ptr<CompactionContext>;

// Bits of groups of filter policies, see FilterPolicy::GroupMask().
using FilterGroupsMask = uint64_t;

using FilterPolicies = boost::container::small_vector<const FilterPolicy*, 2>;

class DirectWriteHandler;

YB_STRONGLY_TYPED_BOOL(AllowCompactionFailures);
YB_STRONGLY_TYPED_BOOL(SkipCorruptDataBlocksUnsafe);

} // namespace rocksdb
