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

#include "yb/vector_index/float_distance.h"

#include <algorithm>
#include <array>
#include <cmath>

#if defined(__x86_64__)
#include <immintrin.h>
#endif

#include <boost/algorithm/string/predicate.hpp>

#include "yb/gutil/port.h"

#include "yb/util/flag_validators.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/tostring.h"

namespace yb::vector_index {
namespace {

constexpr std::string_view kBaseline = "baseline";
constexpr std::string_view kAvx = "AVX";
constexpr std::string_view kAvx2 = "AVX2";
constexpr std::string_view kAvx512 = "AVX-512";
constexpr std::string_view kAvx512IceLake = "AVX-512 Ice Lake";
constexpr std::string_view kSve = "SVE";

constexpr std::array kImplementationNames = {
    kBaseline, kAvx, kAvx2, kAvx512, kAvx512IceLake, kSve};

bool IsImplementationName(std::string_view name) {
  return std::ranges::any_of(kImplementationNames, [name](std::string_view known) {
    return boost::iequals(known, name);
  });
}

} // namespace
} // namespace yb::vector_index

DEFINE_NON_RUNTIME_string(vector_index_float_distance_implementation, "",
    "Float distance functions to use instead of the ones picked for this CPU, case-insensitive: "
    "baseline, AVX, AVX2, AVX-512, AVX-512 Ice Lake or SVE. Empty picks them by CPU.");
TAG_FLAG(vector_index_float_distance_implementation, advanced);
DEFINE_validator(vector_index_float_distance_implementation,
    FLAG_COND_VALIDATOR(
        _value.empty() || yb::vector_index::IsImplementationName(_value),
        "Must be empty or one of: " << yb::AsString(yb::vector_index::kImplementationNames)));

// Baseline, AVX and SVE: one loop per metric, compiled for each instruction set. vectorize(enable)
// lets clang reorder the float sums, so it splits them across several vector accumulators.
// AVX2 and AVX-512: hand-written loops, which beat clang's by 3-15% there, see #40874.
// Sanitizer builds compile only the baseline loops, not vectorized, so the sanitizer checks every
// load, as usearch does by leaving SimSIMD off.
#if defined(ADDRESS_SANITIZER) || defined(THREAD_SANITIZER)
#define YB_FLOAT_DISTANCE_SANITIZER 1
#else
#define YB_FLOAT_DISTANCE_SANITIZER 0
#endif

#if defined(__clang__) && !YB_FLOAT_DISTANCE_SANITIZER
#define YB_VECTORIZE_FLOAT_SUM _Pragma("clang loop vectorize(enable)")
#else
#define YB_VECTORIZE_FLOAT_SUM
#endif

// Fuses multiply-adds where the build turns that off (-ffp-contract=off on aarch64). Distances need
// not match x86 bitwise: master's SimSIMD NEON kernels fuse too.
#if defined(__clang__)
#define YB_FUSE_MULTIPLY_ADD _Pragma("clang fp contract(fast)")
#else
#define YB_FUSE_MULTIPLY_ADD
#endif

#if defined(__x86_64__) && !YB_FLOAT_DISTANCE_SANITIZER
#define YB_FLOAT_DISTANCE_X86 1
#else
#define YB_FLOAT_DISTANCE_X86 0
#endif

#if defined(__aarch64__) && defined(__linux__) && !YB_FLOAT_DISTANCE_SANITIZER
#define YB_FLOAT_DISTANCE_SVE 1
#include <sys/auxv.h>
#include <sys/prctl.h>
#else
#define YB_FLOAT_DISTANCE_SVE 0
#endif

namespace yb::vector_index {

namespace {

struct VectorPair {
  const float* lhs;
  const float* rhs;
  size_t size;

  // From the arguments of FloatDistanceFunction.
  static VectorPair FromArgs(const void* lhs, const void* rhs, const void* dimensions) {
    return VectorPair {
      .lhs = static_cast<const float*>(lhs),
      .rhs = static_cast<const float*>(rhs),
      .size = *static_cast<const size_t*>(dimensions),
    };
  }
};

ATTRIBUTE_ALWAYS_INLINE inline float L2SquaredLoop(VectorPair v) {
  YB_FUSE_MULTIPLY_ADD
  float sum = 0;
  YB_VECTORIZE_FLOAT_SUM
  for (size_t i = 0; i != v.size; ++i) {
    float diff = v.lhs[i] - v.rhs[i];
    sum += diff * diff;
  }
  return sum;
}

ATTRIBUTE_ALWAYS_INLINE inline float InnerProductLoop(VectorPair v) {
  YB_FUSE_MULTIPLY_ADD
  float sum = 0;
  YB_VECTORIZE_FLOAT_SUM
  for (size_t i = 0; i != v.size; ++i) {
    sum += v.lhs[i] * v.rhs[i];
  }
  return 1 - sum;
}

ATTRIBUTE_ALWAYS_INLINE inline float CosineLoop(VectorPair v) {
  YB_FUSE_MULTIPLY_ADD
  float ab = 0;
  float a2 = 0;
  float b2 = 0;
  YB_VECTORIZE_FLOAT_SUM
  for (size_t i = 0; i != v.size; ++i) {
    ab += v.lhs[i] * v.rhs[i];
    a2 += v.lhs[i] * v.lhs[i];
    b2 += v.rhs[i] * v.rhs[i];
  }
  return distance::CosineFromSums(ab, a2, b2);
}

struct Functions {
  FloatDistanceFunction l2_squared;
  FloatDistanceFunction inner_product;
  FloatDistanceFunction cosine;
};

// Defines namespace name with L2Squared, InnerProduct and Cosine from the loops above, compiled
// with attributes.
#define YB_DEFINE_FLOAT_DISTANCE_LOOP_FUNCTIONS(name, attributes) \
  namespace name { \
  attributes float L2Squared(const void* lhs, const void* rhs, const void* n) { \
    return L2SquaredLoop(VectorPair::FromArgs(lhs, rhs, n)); \
  } \
  attributes float InnerProduct(const void* lhs, const void* rhs, const void* n) { \
    return InnerProductLoop(VectorPair::FromArgs(lhs, rhs, n)); \
  } \
  attributes float Cosine(const void* lhs, const void* rhs, const void* n) { \
    return CosineLoop(VectorPair::FromArgs(lhs, rhs, n)); \
  } \
  constexpr Functions kFunctions { \
    .l2_squared = &L2Squared, \
    .inner_product = &InnerProduct, \
    .cosine = &Cosine, \
  }; \
  } // namespace name

YB_DEFINE_FLOAT_DISTANCE_LOOP_FUNCTIONS(baseline, )

#if YB_FLOAT_DISTANCE_SVE
YB_DEFINE_FLOAT_DISTANCE_LOOP_FUNCTIONS(sve, __attribute__((target("sve"))))
#endif

#if YB_FLOAT_DISTANCE_X86
YB_DEFINE_FLOAT_DISTANCE_LOOP_FUNCTIONS(avx, __attribute__((target("avx"))))

// Vectors per iteration and the accumulators they are spread over, so independent FMA chains
// overlap.
struct LoopShape {
  size_t vectors_per_iteration;
  size_t accumulators;
};

// Defines L2Squared, InnerProduct and Cosine over SIMD vectors, using Ops: the vector type and
// operations of one instruction set, and the loop shape for each metric. A macro, since every
// function must carry the instruction set's target attributes.
#define YB_DEFINE_SIMD_FLOAT_DISTANCES(attributes) \
  template <LoopShape kShape, class Step> \
  attributes ATTRIBUTE_ALWAYS_INLINE inline void ForEach(VectorPair v, const Step& step) { \
    constexpr size_t kFloatsPerIteration = Ops::kFloatsPerVector * kShape.vectors_per_iteration; \
    size_t i = 0; \
    for (; i + kFloatsPerIteration <= v.size; i += kFloatsPerIteration) { \
      for (size_t j = 0; j != kShape.vectors_per_iteration; ++j) { \
        step(Ops::Load(v.lhs + i + Ops::kFloatsPerVector * j), \
             Ops::Load(v.rhs + i + Ops::kFloatsPerVector * j), j % kShape.accumulators); \
      } \
    } \
    for (; i + Ops::kFloatsPerVector <= v.size; i += Ops::kFloatsPerVector) { \
      step(Ops::Load(v.lhs + i), Ops::Load(v.rhs + i), 0); \
    } \
    if (i != v.size) { \
      step(Ops::LoadTail(v.lhs + i, v.size - i), Ops::LoadTail(v.rhs + i, v.size - i), 0); \
    } \
  } \
  \
  template <size_t kAccumulators> \
  attributes ATTRIBUTE_ALWAYS_INLINE inline float Sum(const Ops::Vector* accumulators) { \
    auto sum = accumulators[0]; \
    for (size_t k = 1; k != kAccumulators; ++k) { \
      sum = Ops::Add(sum, accumulators[k]); \
    } \
    return Ops::ReduceAdd(sum); \
  } \
  \
  attributes float L2Squared(const void* lhs, const void* rhs, const void* n) { \
    constexpr auto kShape = Ops::kL2Squared; \
    Ops::Vector sum[kShape.accumulators]; \
    for (auto& v : sum) { \
      v = Ops::Zero(); \
    } \
    ForEach<kShape>( \
        VectorPair::FromArgs(lhs, rhs, n), \
        [&sum](Ops::Vector a, Ops::Vector b, size_t k) attributes { \
      auto diff = Ops::Sub(a, b); \
      sum[k] = Ops::MulAdd(diff, diff, sum[k]); \
    }); \
    return Sum<kShape.accumulators>(sum); \
  } \
  \
  attributes float InnerProduct(const void* lhs, const void* rhs, const void* n) { \
    constexpr auto kShape = Ops::kInnerProduct; \
    Ops::Vector sum[kShape.accumulators]; \
    for (auto& v : sum) { \
      v = Ops::Zero(); \
    } \
    ForEach<kShape>( \
        VectorPair::FromArgs(lhs, rhs, n), \
        [&sum](Ops::Vector a, Ops::Vector b, size_t k) attributes { \
      sum[k] = Ops::MulAdd(a, b, sum[k]); \
    }); \
    return 1 - Sum<kShape.accumulators>(sum); \
  } \
  \
  template <LoopShape kShape, float (*kFromSums)(float, float, float)> \
  attributes float CosineWithShape(const void* lhs, const void* rhs, const void* n) { \
    Ops::Vector ab[kShape.accumulators]; \
    Ops::Vector a2[kShape.accumulators]; \
    Ops::Vector b2[kShape.accumulators]; \
    for (size_t k = 0; k != kShape.accumulators; ++k) { \
      ab[k] = a2[k] = b2[k] = Ops::Zero(); \
    } \
    ForEach<kShape>( \
        VectorPair::FromArgs(lhs, rhs, n), \
        [&](Ops::Vector a, Ops::Vector b, size_t k) attributes { \
      ab[k] = Ops::MulAdd(a, b, ab[k]); \
      a2[k] = Ops::MulAdd(a, a, a2[k]); \
      b2[k] = Ops::MulAdd(b, b, b2[k]); \
    }); \
    return kFromSums( \
        Sum<kShape.accumulators>(ab), Sum<kShape.accumulators>(a2), \
        Sum<kShape.accumulators>(b2)); \
  } \
  \
  constexpr Functions kFunctions { \
    .l2_squared = &L2Squared, \
    .inner_product = &InnerProduct, \
    .cosine = &CosineWithShape<Ops::kCosine, &distance::CosineFromSums<float>>, \
  };

namespace avx2 {

#define YB_AVX2_TARGET __attribute__((target("avx2,fma")))

// The loop shapes were the fastest, or within 2% of it, on Ice Lake, Zen 3, Zen 4 and Zen 5 for
// 1536 dimensions.
struct Ops {
  using Vector = __m256;
  static constexpr size_t kFloatsPerVector = 8;
  static constexpr LoopShape kL2Squared{.vectors_per_iteration = 8, .accumulators = 2};
  static constexpr LoopShape kInnerProduct{.vectors_per_iteration = 8, .accumulators = 2};
  static constexpr LoopShape kCosine{.vectors_per_iteration = 8, .accumulators = 2};

  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Zero() { return _mm256_setzero_ps(); }

  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Load(const float* p) {
    return _mm256_loadu_ps(p);
  }

  // Loads the first size < kFloatsPerVector floats, the rest are zeros.
  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector LoadTail(const float* p, size_t size) {
    auto mask = _mm256_cmpgt_epi32(
        _mm256_set1_epi32(static_cast<int>(size)), _mm256_setr_epi32(0, 1, 2, 3, 4, 5, 6, 7));
    return _mm256_maskload_ps(p, mask);
  }

  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Add(Vector a, Vector b) {
    return _mm256_add_ps(a, b);
  }

  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Sub(Vector a, Vector b) {
    return _mm256_sub_ps(a, b);
  }

  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector MulAdd(Vector a, Vector b, Vector c) {
    return _mm256_fmadd_ps(a, b, c);
  }

  YB_AVX2_TARGET ATTRIBUTE_ALWAYS_INLINE static float ReduceAdd(Vector v) {
    auto sum = _mm_add_ps(_mm256_castps256_ps128(v), _mm256_extractf128_ps(v, 1));
    sum = _mm_add_ps(sum, _mm_movehl_ps(sum, sum));
    sum = _mm_add_ss(sum, _mm_movehdup_ps(sum));
    return _mm_cvtss_f32(sum);
  }
};

YB_DEFINE_SIMD_FLOAT_DISTANCES(YB_AVX2_TARGET)

} // namespace avx2

namespace avx512 {

// AVX-512F implies AVX2 and FMA.
#define YB_AVX512_TARGET __attribute__((target("avx512f")))

// The loop shapes were the fastest, or within 2% of it, on Ice Lake, Zen 4 and Zen 5 for 1536
// dimensions.
struct Ops {
  using Vector = __m512;
  static constexpr size_t kFloatsPerVector = 16;
  static constexpr LoopShape kL2Squared{.vectors_per_iteration = 4, .accumulators = 4};
  static constexpr LoopShape kInnerProduct{.vectors_per_iteration = 8, .accumulators = 2};
  static constexpr LoopShape kCosine{.vectors_per_iteration = 4, .accumulators = 4};

  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Zero() { return _mm512_setzero_ps(); }

  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Load(const float* p) {
    return _mm512_loadu_ps(p);
  }

  // Loads the first size < kFloatsPerVector floats, the rest are zeros.
  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector LoadTail(const float* p, size_t size) {
    return _mm512_maskz_loadu_ps(static_cast<__mmask16>((1u << size) - 1), p);
  }

  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Add(Vector a, Vector b) {
    return _mm512_add_ps(a, b);
  }

  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector Sub(Vector a, Vector b) {
    return _mm512_sub_ps(a, b);
  }

  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static Vector MulAdd(Vector a, Vector b, Vector c) {
    return _mm512_fmadd_ps(a, b, c);
  }

  YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE static float ReduceAdd(Vector v) {
    return _mm512_reduce_add_ps(v);
  }
};

YB_DEFINE_SIMD_FLOAT_DISTANCES(YB_AVX512_TARGET)

// 1 / sqrt(x): rsqrt14 (relative error below 2^-14) and one Newton step, in double.
YB_AVX512_TARGET ATTRIBUTE_ALWAYS_INLINE inline double Rsqrt(double x) {
  double r = _mm_cvtsd_f64(_mm_rsqrt14_sd(_mm_setzero_pd(), _mm_set_sd(x)));
  return r * (1.5 - 0.5 * x * r * r);
}

YB_AVX512_TARGET inline float CosineFromSumsRsqrt(float ab, float a2, float b2) {
  // Rsqrt(inf) is NaN: rsqrt14 of inf is 0, and the Newton step multiplies that 0 by inf.
  if (a2 == 0 || b2 == 0 || std::isinf(a2) || std::isinf(b2)) {
    return distance::CosineFromSums(ab, a2, b2);
  }
  return static_cast<float>(1 - ab * Rsqrt(a2) * Rsqrt(b2));
}

// SimSIMD's cosine: one accumulator per sum and Rsqrt. Faster on Ice Lake, slower on newer CPUs.
constexpr LoopShape kIceLakeCosine{.vectors_per_iteration = 1, .accumulators = 1};

constexpr Functions kIceLakeFunctions {
  .l2_squared = &L2Squared,
  .inner_product = &InnerProduct,
  .cosine = &CosineWithShape<kIceLakeCosine, &CosineFromSumsRsqrt>,
};

} // namespace avx512
#endif

#undef YB_AVX512_TARGET
#undef YB_AVX2_TARGET
#undef YB_DEFINE_SIMD_FLOAT_DISTANCES
#undef YB_DEFINE_FLOAT_DISTANCE_LOOP_FUNCTIONS
#undef YB_VECTORIZE_FLOAT_SUM
#undef YB_FUSE_MULTIPLY_ADD

struct Implementation {
  std::string_view name;
  const Functions* functions;
};

// The implementations this CPU runs, the preferred first. Baseline is the build's target: SSE4.2
// on x86 (the build passes -mno-avx after -march=ivybridge), NEON on ARM.
std::vector<Implementation> DetectImplementations() {
  std::vector<Implementation> result;
  auto add = [&result](std::string_view name, const Functions& functions, bool runs) {
    if (runs) {
      result.push_back(Implementation{.name = name, .functions = &functions});
    }
  };
#if YB_FLOAT_DISTANCE_X86
  const bool has_avx512 = __builtin_cpu_supports("avx512f");
  const bool ice_lake =
      __builtin_cpu_is("icelake-server") || __builtin_cpu_is("icelake-client");
  add(kAvx512IceLake, avx512::kIceLakeFunctions, has_avx512 && ice_lake);
  add(kAvx512, avx512::kFunctions, has_avx512);
  add(kAvx512IceLake, avx512::kIceLakeFunctions, has_avx512 && !ice_lake);
  add(kAvx2, avx2::kFunctions, __builtin_cpu_supports("avx2") && __builtin_cpu_supports("fma"));
  add(kAvx, avx::kFunctions, __builtin_cpu_supports("avx"));
  add(kBaseline, baseline::kFunctions, true);
#elif YB_FLOAT_DISTANCE_SVE
  // With 128-bit vectors (Graviton4) SVE gains nothing over NEON and was 1% slower.
  const bool has_sve = getauxval(AT_HWCAP) & HWCAP_SVE;
  const bool wide_sve = has_sve && (prctl(PR_SVE_GET_VL) & PR_SVE_VL_LEN_MASK) > 16;
  add(kSve, sve::kFunctions, wide_sve);
  add(kBaseline, baseline::kFunctions, true);
  add(kSve, sve::kFunctions, has_sve && !wide_sve);
#else
  add(kBaseline, baseline::kFunctions, true);
#endif
  return result;
}

const std::vector<Implementation>& Implementations() {
  static const std::vector<Implementation> result = DetectImplementations();
  return result;
}

// The implementation named forced, or the preferred one if it is empty or not for this CPU.
const Implementation& PickImplementation(std::string_view forced) {
  const auto& implementations = Implementations();
  const auto& preferred = implementations.front();
  if (forced.empty()) {
    return preferred;
  }
  auto it = std::ranges::find_if(implementations, [forced](const auto& implementation) {
    return boost::iequals(implementation.name, forced);
  });
  if (it != implementations.end()) {
    return *it;
  }
  LOG(WARNING) << "Float distance implementation " << forced
               << " is not supported by this CPU, using " << preferred.name;
  return preferred;
}

const Functions& Best() {
  static const Functions& result = []() -> const Functions& {
    const auto& best = PickImplementation(FLAGS_vector_index_float_distance_implementation);
    LOG(INFO) << "Float distance functions: " << best.name;
    return *best.functions;
  }();
  return result;
}

FloatDistanceFunction Select(const Functions& functions, DistanceKind kind) {
  switch (kind) {
    case DistanceKind::kL2Squared:
      return functions.l2_squared;
    case DistanceKind::kInnerProduct:
      return functions.inner_product;
    case DistanceKind::kCosine:
      return functions.cosine;
  }
  FATAL_INVALID_ENUM_VALUE(DistanceKind, kind);
}

} // namespace

FloatDistanceFunction GetFloatDistanceFunction(DistanceKind kind) {
  return Select(Best(), kind);
}

FloatDistanceFunction TEST_PickFloatDistanceFunction(std::string_view forced, DistanceKind kind) {
  return Select(*PickImplementation(forced).functions, kind);
}

std::vector<std::pair<std::string_view, FloatDistanceFunction>> TEST_FloatDistanceImplementations(
    DistanceKind kind) {
  std::vector<std::pair<std::string_view, FloatDistanceFunction>> result;
  for (const auto& implementation : Implementations()) {
    result.emplace_back(implementation.name, Select(*implementation.functions, kind));
  }
  return result;
}

} // namespace yb::vector_index
