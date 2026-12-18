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

#include <atomic>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <utility>

#include "yb/rocksdb/util/heap.h"

#include "yb/util/atomic.h"
#include "yb/util/env.h"
#include "yb/util/flags.h"
#include "yb/util/mem_tracker.h"
#include "yb/util/status_format.h"
#include "yb/util/sync_point.h"
#include "yb/util/two_group_mutex.h"

#include "yb/vector_index/coordinate_types.h"
#include "yb/vector_index/vector_index_if.h"
#include "yb/vector_index/vector_payload_map.h"

namespace rocksdb {
class Cache;
}

DECLARE_bool(TEST_vector_index_exact);
DECLARE_bool(TEST_vector_index_insert_out_of_memory);

namespace yb::vector_index {

// RAII handle for space reserved in a block cache. While alive it keeps `bytes` of the cache's
// capacity consumed -- which forces the cache to evict other blocks -- and releases that space on
// destruction. Move-only.
class BlockCacheReservation {
 public:
  BlockCacheReservation() = default;
  BlockCacheReservation(BlockCacheReservation&& rhs) noexcept;
  BlockCacheReservation& operator=(BlockCacheReservation&& rhs) noexcept;

  BlockCacheReservation(const BlockCacheReservation&) = delete;
  void operator=(const BlockCacheReservation&) = delete;

  ~BlockCacheReservation();

  explicit operator bool() const {
    return cache_ != nullptr;
  }

  // Releases the reserved space back to the cache.
  void Reset();

  // Reserves `bytes` in `cache`. Returns an empty reservation if there is nothing to reserve or
  // reservations are disabled. In strict mode, returns TryAgain if the reservation cannot be made.
  static Result<BlockCacheReservation> Create(
    rocksdb::Cache* cache, size_t bytes, rocksdb::Cache::ReservationMode reservation_mode);

 private:
  BlockCacheReservation(rocksdb::Cache* cache, size_t bytes) : cache_(cache), bytes_(bytes) {}

  rocksdb::Cache* cache_ = nullptr;
  size_t bytes_ = 0;
};

// Base class for index wrappers.
// Contains common parts of index wrapper implementations.
// Has explicit children type, so routes calls via static_cast.
template<class Impl, IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class IndexWrapperBase : public VectorIndexIf<Vector, DistanceResult> {
 public:
  // mem_tracker, when set, tracks the deletions under its "deletions" child.
  explicit IndexWrapperBase(MemTrackerPtr mem_tracker)
      : mem_tracker_(std::move(mem_tracker)) {}

  Status Insert(VectorId vector_id, const Vector& v, Slice payload) override {
    if (immutable_) {
      return STATUS_FORMAT(IllegalState, "Attempt to insert value to immutable vector");
    }
    if (PREDICT_FALSE(FLAGS_TEST_vector_index_exact)) {
      std::unique_lock lock(TEST_search_exact_mutex_);
      return impl().DoInsert(vector_id, v, payload);
    }
    // Take the write side: concurrent inserts run together (the backend coordinates them via its
    // own per-node locks) but exclude searches, whose lock-free traversal must not observe a
    // half-applied insert.
    TwoGroupMutex::WriteLock lock(search_insert_mutex_);
    return impl().DoInsert(vector_id, v, payload);
  }

  Result<VectorIndexIfPtr<Vector, DistanceResult>> SaveToFile(const std::string& path) override {
    immutable_ = true;
    std::span<const VectorLSMDeletion> deletions = sorted_deletions_;
    VectorLSMDeletionList inserted_deletions;
    ScopedTrackedConsumption inserted_deletions_consumption;
    if (auto* map = deletions_.get()) {
      inserted_deletions = map->SortedList();
      inserted_deletions_consumption = TrackDeletions(inserted_deletions);
      deletions = inserted_deletions;
    }
    if (impl().Size() == 0 && deletions.empty()) {
      return STATUS_FORMAT(IllegalState, "Attempt to save empty index: $0", path);
    }
    // TODO(vector_index) Reload via memory mapped file
    return impl().DoSaveToFile(path, deletions);
  }

  void InsertDeletions(std::span<const VectorLSMDeletion> deletions) override {
    DCHECK(!immutable());
    DCHECK(sorted_deletions_.empty());
    auto* map = deletions_.get();
    if (!map) {
      // Created with the first deletion, since most indexes get none.
      std::lock_guard lock(deletions_mutex_);
      map = deletions_.get(std::memory_order_relaxed);
      if (!map) {
        map = new VectorLSMDeletionMap(DeletionsMemTracker());
        deletions_.reset(map);
      }
    }
    map->Insert(deletions);
  }

  Status SetSortedDeletions(VectorLSMDeletionList deletions) override {
    SCHECK(!immutable(), IllegalState, "Attempt to set deletions of immutable index");
    SCHECK(!deletions_.get() && sorted_deletions_.empty(), IllegalState,
           "The index already has deletions");
    sorted_deletions_ = std::move(deletions);
    sorted_deletions_consumption_ = TrackDeletions(sorted_deletions_);
    return Status::OK();
  }

  size_t NumDeletions() const override {
    auto* map = deletions_.get();
    return map ? map->size() : sorted_deletions_.size();
  }

  VectorDeletionsLookupPtr CreateDeletionsLookup() const override {
    if (auto* map = deletions_.get()) {
      return map->CreateLookup();
    }
    if (sorted_deletions_.empty()) {
      return nullptr;
    }
    return std::make_unique<VectorLSMSortedDeletionsLookup>(sorted_deletions_);
  }

  Status ForEachDeletion(const VectorLSMDeletionCallback& f) const override {
    SCHECK(!deletions_.get(), NotSupported, "Listing of the inserted deletions");
    for (const auto& deletion : sorted_deletions_) {
      RETURN_NOT_OK(f(deletion));
    }
    return Status::OK();
  }

  Status LoadFromFile(const std::string& path, size_t max_concurrent_reads) override {
    immutable_ = true;
    RETURN_NOT_OK(impl().DoLoadFromFile(path, max_concurrent_reads));
    return Status::OK();
  }

  Result<std::vector<VectorWithDistance<DistanceResult>>> Search(
      const Vector& query_vector, const SearchOptions& options)
      const override {
    if (PREDICT_FALSE(FLAGS_TEST_vector_index_exact)) {
      std::shared_lock lock(TEST_search_exact_mutex_);
      return SearchExact(query_vector, options);
    }
    // Take the read side while the index is still mutable, so searches never overlap an insert.
    // Immutable (flushed/loaded) indexes have no writers and are searched lock-free.
    std::optional<TwoGroupMutex::ReadLock> lock;
    if (!immutable()) {
      lock.emplace(search_insert_mutex_);
    }
    return impl().DoSearch(query_vector, options);
  }

  Result<std::vector<VectorWithDistance<DistanceResult>>> SearchExact(
      const Vector& query_vector, const SearchOptions& options) const {
    using Entry = VectorWithDistance<DistanceResult>;
    rocksdb::BinaryHeap<Entry> top;
    auto it = this->CreateIterator();
    for (; it->Valid(); it->Next()) {
      const auto& entry = it->Entry();
      if (options.filter && !options.filter(entry.vector_id, entry.payload)) {
        continue;
      }
      Entry element(entry, this->Distance(entry.vector, query_vector));
      if (top.size() < options.max_num_results) {
        top.push(element);
      } else if (element < top.top()) {
        top.replace_top(element);
      }
    }
    RETURN_NOT_OK(it->status());
    return MakeResult<DistanceResult>(options.max_num_results, top.data());
  }

  std::shared_ptr<void> Attach(std::shared_ptr<void> obj) override {
    std::swap(attached_, obj);
    return obj;
  }

 protected:
  // True once the index has been saved/loaded and can no longer be modified. Subclasses use this
  // to skip search-vs-insert coordination on immutable indexes (no concurrent writers possible).
  bool immutable() const {
    return immutable_.load(std::memory_order_acquire);
  }

  // Reserve `bytes` of `block_cache` space for this index's in-memory footprint, replacing any
  // prior reservation. Reserving lowers the cache's effective capacity, so the cache evicts other
  // blocks instead of letting the index grow total memory consumption past the limits (#32357).
  // Subclasses call this from their Reserve() with the backend-specific estimate of the chunk's
  // footprint; the reservation is a no-op when `block_cache` is null, `bytes` is zero, or disabled.
  Status ReserveBlockCacheSpace(
      rocksdb::Cache* block_cache, size_t bytes,
      rocksdb::Cache::ReservationMode reservation_mode) {
    // Release any prior reservation first so ConsumeSpace does not double-count it.
    block_cache_reservation_.Reset();

    block_cache_reservation_ = VERIFY_RESULT(
        BlockCacheReservation::Create(block_cache, bytes, reservation_mode));
    return Status::OK();
  }

  Impl& impl() {
    return *static_cast<Impl*>(this);
  }

  const Impl& impl() const {
    return *static_cast<const Impl*>(this);
  }

 private:
  MemTrackerPtr DeletionsMemTracker() const {
    return mem_tracker_ ? MemTracker::FindOrCreateTracker("deletions", mem_tracker_)
                        : MemTrackerPtr();
  }

  ScopedTrackedConsumption TrackDeletions(const VectorLSMDeletionList& deletions) const {
    auto mem_tracker = DeletionsMemTracker();
    if (!mem_tracker || deletions.empty()) {
      return {};
    }
    return ScopedTrackedConsumption(
        std::move(mem_tracker), deletions.capacity() * sizeof(VectorLSMDeletion));
  }

  std::atomic<bool> immutable_{false};
  std::shared_ptr<void> attached_;
  const MemTrackerPtr mem_tracker_;

  // Serializes the creation of deletions_.
  std::mutex deletions_mutex_;
  AtomicUniquePtr<VectorLSMDeletionMap> deletions_;
  // See SetSortedDeletions. An index has either these or deletions_.
  VectorLSMDeletionList sorted_deletions_;
  ScopedTrackedConsumption sorted_deletions_consumption_;
  mutable std::shared_mutex TEST_search_exact_mutex_;

  // Block cache space reserved for this index's footprint (#32357). Held for the index's lifetime
  // and released on destruction. Empty when no block cache is set or the feature is disabled.
  BlockCacheReservation block_cache_reservation_;

  // Coordinates lock-free searches against concurrent inserts on a mutable index: many inserts run
  // together and many searches run together, but a search phase and an insert phase never overlap,
  // so a search never observes a partially-applied insert. Backends whose concurrent inserts and
  // concurrent searches are each internally safe rely on this for cross-group exclusion. Taken only
  // while the index is mutable; immutable indexes have no writers and stay lock-free.
  mutable TwoGroupMutex search_insert_mutex_;
};

// Base class for index wrappers whose implementations cannot store attached vector payloads in
// their own format. Keeps the payloads in VectorPayloadMap, external to the wrapped
// implementation, and serializes them to a separate payload file next to the index file.
// Payloads are indexed by the slot the implementation assigns to the vector, so instead of
// Reserve/DoInsert/DoSaveToFile/DoLoadFromFile children implement DoReserve/DoInsertVector/
// DoSaveIndex/DoLoadIndex, which deal with the index only, while this class handles the payloads.
// DoInsertVector returns the slot assigned to the inserted vector, and gets the payload only to
// read data the index needs, e.g. the tenant. When the chunk stores payloads, it gets the stored
// copy, which lives as long as the index. Children attach payloads to search results themselves,
// since slots of the found vectors are only visible to them.
//
// Whether the chunk stores payloads is fixed at creation (see StoreVectorPayload) or, for loaded
// chunks, determined by the presence of the payload file. A chunk that stores payloads expects a
// non-empty payload for every inserted vector; a chunk that does not ignores payloads entirely.
template<class Impl, IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
class IndexWrapperWithExternalPayload : public IndexWrapperBase<Impl, Vector, DistanceResult> {
 public:
  IndexWrapperWithExternalPayload(
      StoreVectorPayload store_vector_payload, MemTrackerPtr mem_tracker)
      : IndexWrapperBase<Impl, Vector, DistanceResult>(std::move(mem_tracker)) {
    if (store_vector_payload) {
      payloads_.emplace();
    }
  }

  Status Reserve(
      size_t num_vectors, size_t max_concurrent_inserts, size_t max_concurrent_reads,
      rocksdb::Cache::ReservationMode reservation_mode) override {
    TEST_SYNC_POINT_CALLBACK("VectorIndex::Reserve:NumVectors", &num_vectors);

    RETURN_NOT_OK(this->impl().DoReserve(
        num_vectors, max_concurrent_inserts, max_concurrent_reads, reservation_mode));
    if (payloads_) {
      // The implementation could reserve more slots than requested, cover all of them.
      payloads_->Reserve(this->impl().Capacity());
    }
    return Status::OK();
  }

  Status DoInsert(VectorId vector_id, const Vector& v, Slice payload) {
    if (PREDICT_FALSE(FLAGS_TEST_vector_index_insert_out_of_memory)) {
      return STATUS_FORMAT(
          ServiceUnavailable, "TEST: not enough memory to insert vector $0", vector_id);
    }
    if (payloads_) {
      RSTATUS_DCHECK(
          !payload.empty(), InvalidArgument,
          "Vector $0 has no payload, while the chunk stores payloads", vector_id);
      payload = payloads_->Store(payload);
    } else {
      DCHECK(payload.empty());
    }
    auto slot = VERIFY_RESULT(this->impl().DoInsertVector(vector_id, v, payload));
    if (payloads_) {
      payloads_->Assign(slot, payload);
    }
    return Status::OK();
  }

  Result<VectorIndexIfPtr<Vector, DistanceResult>> DoSaveToFile(
      const std::string& path, std::span<const VectorLSMDeletion> deletions) {
    auto new_index = VERIFY_RESULT(this->impl().DoSaveIndex(path, deletions));
    // When the index was converted to a different implementation, it also stores the payloads and
    // the deletions.
    if (!new_index) {
      SCHECK(deletions.empty(), NotSupported, "The index format does not store deletions");
      if (payloads_) {
        RETURN_NOT_OK(payloads_->SaveToFile(path, this->impl().Size()));
      }
    }
    return new_index;
  }

  Status DoLoadFromFile(const std::string& path, size_t max_concurrent_reads) {
    RETURN_NOT_OK(this->impl().DoLoadIndex(path, max_concurrent_reads));
    if (Env::Default()->FileExists(VectorIndexPayloadFilePath(path))) {
      payloads_.emplace();
      return payloads_->LoadFromFile(path);
    }
    payloads_.reset();
    return Status::OK();
  }

  std::vector<std::string> StoredFiles(const std::string& path) const override {
    // The index file itself is always stored, payloads only add a companion file to it.
    if (!payloads_) {
      return {path};
    }
    return {path, VectorIndexPayloadFilePath(path)};
  }

 protected:
  // Returns the payload map or nullptr when the chunk does not store payloads.
  const VectorPayloadMap* payloads() const {
    return payloads_ ? &*payloads_ : nullptr;
  }

 private:
  std::optional<VectorPayloadMap> payloads_;
};

template <typename Vector, typename IteratorImpl>
class VectorIteratorBase {
 public:
  using value_type = Vector;
  using reference = value_type&;
  using pointer = value_type*;
  using difference_type = std::ptrdiff_t;
  using iterator_category = std::forward_iterator_tag;

  using Scalar = typename Vector::value_type;

  VectorIteratorBase(IteratorImpl begin, IteratorImpl end, size_t dim)
      : begin_(begin), end_(end), dimensions_(dim) {}

  Vector operator*() const {
    Vector vec(dimensions_);
    std::memcpy(vec.data(), &(*begin_), dimensions_ * sizeof(Scalar));
    return vec;
  }

  VectorIteratorBase& operator++() {
    ++begin_;
    return *this;
  }

  VectorIteratorBase operator++(int) {
    VectorIteratorBase tmp = *this;
    ++(*this);
    return tmp;
  }

  bool operator==(const VectorIteratorBase& other) const {
    return begin_ == other.begin_;
  }

  bool operator!=(const VectorIteratorBase& other) const {
    return !(*this == other);
  }

 private:
  IteratorImpl begin_;
  IteratorImpl end_;
  size_t dimensions_;
};

}  // namespace yb::vector_index
