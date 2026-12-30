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

// Times each float distance implementation, and the hnswlib and SimSIMD functions a CPU with the
// same instruction set runs, by concurrent hnswlib searches of one index: the index is built once
// per metric, then searched with each function plugged in, so every function computes the same
// distances. The default size only checks that it runs. #40874 measured 10000 vectors of 1536
// dimensions, 10000 queries, 4 threads, 3 rounds.

#include <chrono>
#include <random>
#include <string>
#include <vector>

#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/test_util.h"
#include "yb/util/thread_holder.h"

#include "yb/vector_index/distance.h"
#include "yb/vector_index/float_distance.h"
#include "yb/vector_index/hnswlib_float_distance_space.h"
#include "yb/vector_index/hnswlib_include.h"
#include "yb/vector_index/usearch_include_wrapper_internal.h"

DEFINE_NON_RUNTIME_uint64(float_distance_bench_vectors, 300, "Vectors in each index.");
DEFINE_NON_RUNTIME_uint64(float_distance_bench_dimensions, 128, "Dimensions of each vector.");
DEFINE_NON_RUNTIME_uint64(float_distance_bench_queries, 100, "Queries per round.");
DEFINE_NON_RUNTIME_uint32(float_distance_bench_threads, 1, "Threads running the queries.");
DEFINE_NON_RUNTIME_uint32(float_distance_bench_rounds, 1,
    "Rounds per metric. Each round rotates the order of the functions.");

namespace yb::vector_index {

namespace {

struct Candidate {
  std::string library;
  // The instruction set its code is written for.
  std::string isa;
  hnswlib::DISTFUNC<float> function;
};

#if USEARCH_USE_SIMSIMD
using SimsimdKernel = void (*)(
    const simsimd_f32_t*, const simsimd_f32_t*, simsimd_size_t, simsimd_distance_t*);

// SimSIMD's dot product is turned into the inner product distance, as usearch does.
template <SimsimdKernel kKernel, bool kDotProduct>
float Simsimd(const void* lhs, const void* rhs, const void* dimensions) {
  simsimd_distance_t result;
  kKernel(
      static_cast<const simsimd_f32_t*>(lhs), static_cast<const simsimd_f32_t*>(rhs),
      *static_cast<const size_t*>(dimensions), &result);
  return static_cast<float>(kDotProduct ? 1 - result : result);
}

template <SimsimdKernel kDot, SimsimdKernel kL2Squared, SimsimdKernel kCosine>
Candidate SimsimdCandidate(DistanceKind kind, const char* isa) {
  switch (kind) {
    case DistanceKind::kInnerProduct:
      return Candidate{"SimSIMD", isa, &Simsimd<kDot, true>};
    case DistanceKind::kL2Squared:
      return Candidate{"SimSIMD", isa, &Simsimd<kL2Squared, false>};
    case DistanceKind::kCosine:
      return Candidate{"SimSIMD", isa, &Simsimd<kCosine, false>};
  }
  FATAL_INVALID_ENUM_VALUE(DistanceKind, kind);
}
#endif

// What hnswlib and SimSIMD run on a CPU whose best instruction set is isa, one of the names of
// TEST_FloatDistanceImplementations.
std::vector<Candidate> OtherCandidates(DistanceKind kind, std::string_view isa) {
  std::vector<Candidate> result;
  const bool ip = kind == DistanceKind::kInnerProduct;
#if defined(__x86_64__)
  if (kind != DistanceKind::kCosine) {
    if (isa.starts_with("AVX-512")) {
      result.push_back(Candidate{"hnswlib", "AVX-512",
          ip ? &hnswlib::InnerProductDistanceSIMD16ExtAVX512 : &hnswlib::L2SqrSIMD16ExtAVX512});
    } else if (isa == "AVX2" || isa == "AVX") {
      result.push_back(Candidate{"hnswlib", "AVX",
          ip ? &hnswlib::InnerProductDistanceSIMD16ExtAVX : &hnswlib::L2SqrSIMD16ExtAVX});
    } else {
      result.push_back(Candidate{"hnswlib", "SSE",
          ip ? &hnswlib::InnerProductDistanceSIMD16ExtSSE : &hnswlib::L2SqrSIMD16ExtSSE});
    }
  }
#if USEARCH_USE_SIMSIMD
  if (isa.starts_with("AVX-512")) {
    result.push_back(SimsimdCandidate<
        &simsimd_dot_f32_skylake, &simsimd_l2sq_f32_skylake, &simsimd_cos_f32_skylake>(
            kind, "AVX-512"));
  } else if (isa == "AVX2") {
    result.push_back(SimsimdCandidate<
        &simsimd_dot_f32_haswell, &simsimd_l2sq_f32_haswell, &simsimd_cos_f32_haswell>(
            kind, "AVX2"));
  } else {
    result.push_back(SimsimdCandidate<
        &simsimd_dot_f32_serial, &simsimd_l2sq_f32_serial, &simsimd_cos_f32_serial>(
            kind, "serial"));
  }
#endif
#else
  // hnswlib has only scalar code here, and the build compiles only SimSIMD's NEON kernels.
  if (kind != DistanceKind::kCosine) {
    result.push_back(Candidate{"hnswlib", "scalar",
        ip ? &hnswlib::InnerProductDistance : &hnswlib::L2Sqr});
  }
#if USEARCH_USE_SIMSIMD
  result.push_back(SimsimdCandidate<
      &simsimd_dot_f32_neon, &simsimd_l2sq_f32_neon, &simsimd_cos_f32_neon>(kind, "NEON"));
#endif
#endif
  (void)isa;
  (void)ip;
  return result;
}

std::vector<float> RandomUnitVectors(size_t num_vectors, size_t dimensions, uint64_t seed) {
  std::mt19937_64 rng(seed);
  std::normal_distribution<float> distribution;
  std::vector<float> result(num_vectors * dimensions);
  for (size_t i = 0; i != num_vectors; ++i) {
    auto* vector = result.data() + i * dimensions;
    double norm = 0;
    for (size_t j = 0; j != dimensions; ++j) {
      vector[j] = distribution(rng);
      norm += static_cast<double>(vector[j]) * vector[j];
    }
    norm = std::sqrt(norm);
    for (size_t j = 0; j != dimensions; ++j) {
      vector[j] = static_cast<float>(vector[j] / norm);
    }
  }
  return result;
}

struct CountingParam {
  hnswlib::DISTFUNC<float> function;
  size_t dimensions;
  size_t calls = 0;
};

float CountingDistance(const void* lhs, const void* rhs, const void* param) {
  auto& p = *const_cast<CountingParam*>(static_cast<const CountingParam*>(param));
  ++p.calls;
  return p.function(lhs, rhs, &p.dimensions);
}

constexpr size_t kK = 10;
constexpr size_t kEf = 128;

} // namespace

TEST(FloatDistancePerfTest, Search) {
  size_t dimensions = FLAGS_float_distance_bench_dimensions;
  // hnswlib's SIMD16Ext functions skip the last dimensions % 16 coordinates.
  ASSERT_EQ(dimensions % 16, 0) << "float_distance_bench_dimensions must be a multiple of 16";
  const size_t num_vectors = FLAGS_float_distance_bench_vectors;
  const size_t num_queries = FLAGS_float_distance_bench_queries;
  const size_t num_threads = FLAGS_float_distance_bench_threads;
  const auto data = RandomUnitVectors(num_vectors, dimensions, /* seed= */ 42);
  const auto queries = RandomUnitVectors(num_queries, dimensions, /* seed= */ 43);
  auto query = [&queries, dimensions](size_t i) { return queries.data() + i * dimensions; };
  for (auto kind : {DistanceKind::kInnerProduct, DistanceKind::kL2Squared, DistanceKind::kCosine}) {
    const auto implementations = TEST_FloatDistanceImplementations(kind);
    FloatDistanceFunction reference = nullptr;
    for (const auto& [isa, function] : implementations) {
      if (isa == "baseline") {
        reference = function;
      }
    }
    ASSERT_NE(reference, nullptr);
    // Each function once, named by every instruction set it serves.
    std::vector<Candidate> candidates;
    auto add = [&candidates](Candidate candidate) {
      for (auto& existing : candidates) {
        if (existing.function == candidate.function) {
          existing.isa += "|" + candidate.isa;
          return;
        }
      }
      candidates.push_back(std::move(candidate));
    };
    for (const auto& [isa, function] : implementations) {
      add(Candidate{"library", std::string(isa), function});
      for (auto& candidate : OtherCandidates(kind, isa)) {
        add(std::move(candidate));
      }
    }
    const auto expected = reference(data.data(), data.data() + dimensions, &dimensions);
    for (const auto& candidate : candidates) {
      ASSERT_NEAR(
          candidate.function(data.data(), data.data() + dimensions, &dimensions), expected, 1e-4)
          << candidate.library << " " << candidate.isa << " " << kind;
    }

    HnswlibFloatDistanceSpace space(kind, dimensions);
    hnswlib::HierarchicalNSW<float, size_t> index(
        &space, num_vectors, /* M= */ 16, /* ef_construction= */ 128);
    for (size_t v = 0; v != num_vectors; ++v) {
      index.addPoint(data.data() + v * dimensions, v);
    }

    // Distance calls of all queries, counted single-threaded. Rounding differences between the
    // functions may change the search path, and with it the count.
    std::vector<size_t> calls;
    auto* const space_param = index.dist_func_param_;
    for (const auto& candidate : candidates) {
      CountingParam param{.function = candidate.function, .dimensions = dimensions};
      index.fstdistfunc_ = &CountingDistance;
      index.dist_func_param_ = &param;
      for (size_t i = 0; i != num_queries; ++i) {
        index.searchKnn(query(i), kK, /* isIdAllowed= */ nullptr, kEf);
      }
      calls.push_back(param.calls);
      LOG_IF(WARNING, param.calls != calls.front())
          << candidate.library << " " << candidate.isa << " made " << param.calls
          << " distance calls, " << candidates.front().library << " "
          << candidates.front().isa << " made " << calls.front();
    }
    index.dist_func_param_ = space_param;

    for (uint32_t round = 0; round != FLAGS_float_distance_bench_rounds; ++round) {
      for (size_t i = 0; i != candidates.size(); ++i) {
        const auto index_in_order = (i + round) % candidates.size();
        const auto& candidate = candidates[index_in_order];
        index.fstdistfunc_ = candidate.function;
        const auto start = std::chrono::steady_clock::now();
        {
          ThreadHolder threads;
          for (size_t t = 0; t != num_threads; ++t) {
            threads.AddThreadFunctor([&index, &query, t, num_threads, num_queries] {
              for (size_t q = t; q < num_queries; q += num_threads) {
                index.searchKnn(query(q), kK, /* isIdAllowed= */ nullptr, kEf);
              }
            });
          }
          threads.JoinAll();
        }
        const std::chrono::duration<double> seconds = std::chrono::steady_clock::now() - start;
        const auto num_calls = calls[index_in_order];
        LOG(INFO) << Format(
            "FLOAT_DISTANCE_BENCH metric=$0 library=$1 code=$2 round=$3 threads=$4 queries=$5 "
            "calls=$6 seconds=$7 queries_per_second=$8 ns_per_call=$9 mcalls_per_second=$10",
            kind, candidate.library, candidate.isa, round, num_threads, num_queries, num_calls,
            seconds.count(), num_queries / seconds.count(),
            seconds.count() * num_threads * 1e9 / num_calls, num_calls / seconds.count() / 1e6);
      }
    }
  }
}

} // namespace yb::vector_index
