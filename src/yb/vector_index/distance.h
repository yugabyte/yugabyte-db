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

#include <algorithm>
#include <cmath>
#include <limits>
#include <type_traits>

#include "yb/common/vector_types.h"

#include "yb/util/compare_util.h"
#include "yb/util/enums.h"
#include "yb/util/kv_util.h"
#include "yb/util/logging.h"
#include "yb/util/tostring.h"

#include "yb/vector_index/coordinate_types.h"
#include "yb/vector_index/vector_index_fwd.h"

namespace yb::vector_index {

YB_DEFINE_ENUM(DistanceKind,

    // Squared Euclidean (L2) distance -- sum of squares between coordinate differences.
    (kL2Squared)

    // Inner product: 1 - (x dot product y).
    (kInnerProduct)

    // Cosine (Angular) distance. Similar to Inner Product, but it has to normalize the vectors
    // first, so it is more expensive to compute.
    (kCosine));

template<typename T>
concept ValidDistanceResultType =
    std::is_same_v<T, float> ||
    std::is_same_v<T, double> ||
    std::is_same_v<T, uint32_t> ||
    std::is_same_v<T, int32_t>;

template<IndexableVectorType Vector, DistanceKind distance_kind>
struct DistanceTraits {
  using Scalar = typename Vector::value_type;

  // The "default" distance result is float for 32-bit or smaller scalars, and double for 64-bit
  // scalars.
  using Result = typename std::conditional<(sizeof(Scalar) <= 4), float, double>::type;

  static_assert(ValidDistanceResultType<Result>);
};

#define YB_OVERRIDE_DISTANCE_RESULT_TYPE(scalar, distance_kind, distance_result_type) \
    template<> \
    struct DistanceTraits<std::vector<scalar>, distance_kind> { \
      using Result = distance_result_type; \
      static_assert(ValidDistanceResultType<Result>); \
    };

// L2 square distance for signed or unsigned byte vectors could be computed as uint32_t for vectors
// with 33025 or fewer dimensions: (2**31-1)/(255*255) > 33025. If we were to use float here, we
// might run into precision issues.
//
// TODO: temporarily using int32_t for consistency with hnswlib.
YB_OVERRIDE_DISTANCE_RESULT_TYPE(int8_t, DistanceKind::kL2Squared, int32_t)
YB_OVERRIDE_DISTANCE_RESULT_TYPE(uint8_t, DistanceKind::kL2Squared, int32_t)

// int32_t result type can support up to (2**32-1)/(255*255) > 66051 dimensions when calculating
// inner product of uint8_t vectors. We need a signed result here because we have to negate the
// result of the inner product of two vectors.
YB_OVERRIDE_DISTANCE_RESULT_TYPE(uint8_t, DistanceKind::kInnerProduct, int32_t);

// int32_t result type can support up to (2**31)/(128*128) = 131072 dimensions when calculating
// inner product of int8_t vectors.
YB_OVERRIDE_DISTANCE_RESULT_TYPE(int8_t, DistanceKind::kInnerProduct, int32_t);

namespace distance {

// 1 - cosine similarity from the sums of a*b, a*a and b*b: 0 for two zero vectors, 1 for one. The
// norms are taken separately, since a2 * b2 overflows or underflows for huge or tiny vectors.
template <class T>
inline T CosineFromSums(T ab, T a2, T b2) {
  if (a2 == 0 || b2 == 0) {
    return a2 == b2 ? 0 : 1;
  }
  return 1 - ab / (std::sqrt(a2) * std::sqrt(b2));
}

// Reference implementations of distance functions. These are NOT optimized for performance.

template<IndexableVectorType Vector>
inline auto DistanceL2Squared(const Vector& a, const Vector& b) {
  using DistanceResult = typename DistanceTraits<Vector, DistanceKind::kL2Squared>::Result;
  CHECK_EQ(a.size(), b.size());
  DistanceResult sum = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    // Be paranoid about subtraction underflow because DistanceResult might be unsigned.
    DistanceResult ai = a[i];
    DistanceResult bi = b[i];
    DistanceResult diff = ai > bi ? ai - bi : bi - ai;
    sum += diff * diff;
  }
  return sum;
}

template<IndexableVectorType Vector>
inline auto DistanceInnerProduct(
    const Vector& a, const Vector& b) {
  using DistanceResult = typename DistanceTraits<Vector, DistanceKind::kInnerProduct>::Result;
  CHECK_EQ(a.size(), b.size());
  DistanceResult ab = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    ab += static_cast<DistanceResult>(a[i]) * static_cast<DistanceResult>(b[i]);
  }
  return 1 - ab;
}

template<IndexableVectorType Vector>
inline auto DistanceCosine(
    const Vector& a, const Vector& b) {
  // Adapted from metric_cos_gt in index_plugins.hpp (usearch).
  using DistanceResult = typename DistanceTraits<Vector, DistanceKind::kCosine>::Result;
  CHECK_EQ(a.size(), b.size());
  DistanceResult ab = 0;
  DistanceResult a2 = 0;
  DistanceResult b2 = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    DistanceResult ai = a[i];
    DistanceResult bi = b[i];
    ab += ai * bi;
    a2 += ai * ai;
    b2 += bi * bi;
  }
  return CosineFromSums(ab, a2, b2);
}

}  // namespace distance

template<IndexableVectorType Vector>
bool IsZeroVector(const Vector& vector) {
  return std::ranges::all_of(vector, [](auto coordinate) { return coordinate == 0; });
}

// Sums the squares in double, which holds the square of any float.
template<IndexableVectorType Vector>
requires std::is_floating_point_v<typename Vector::value_type>
double SquaredLength(const Vector& vector) {
  double result = 0;
  for (auto x : vector) {
    result += static_cast<double>(x) * x;
  }
  return result;
}

// Scales the vector to unit length, leaving a zero vector as is.
template<IndexableVectorType Vector>
requires std::is_same_v<typename Vector::value_type, float>
void NormalizeVector(Vector& vector) {
  const auto squared_length = SquaredLength(vector);
  // Rounding to float moves each coordinate by up to half an ulp, so the squared length of a
  // normalized vector differs from 1 by up to an ulp of 1. Leaving such vectors as they are makes
  // normalizing twice give the same bits.
  if (squared_length == 0 ||
      std::abs(squared_length - 1) <= 2 * std::numeric_limits<float>::epsilon()) {
    return;
  }
  const auto inverse_length = 1 / std::sqrt(squared_length);
  for (auto& x : vector) {
    x = static_cast<float>(x * inverse_length);
  }
}

template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
using DistanceFunction = std::function<DistanceResult(const Vector&, const Vector&)>;

// A variant of a distance function that knows how to resolve a vertex id to a vector, and then
// compute the distance.
template<IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
using VertexIdToVectorDistanceFunction =
    std::function<DistanceResult(VectorId vector_id, const Vector&)>;

template <IndexableVectorType Vector>
struct VectorIndexEntry;

template <IndexableVectorType Vector>
struct VectorIndexIteratorEntry;

template<ValidDistanceResultType DistanceResult>
struct VectorWithDistance {
  VectorId vector_id = VectorId::Nil();
  DistanceResult distance{};

  // Payload attached to the vector at insertion time. Could be empty.
  ValueBuffer payload;

  // Constructor with the wrong order. Only delete it if DistanceResult is not uint64_t.
  template <typename T = DistanceResult,
            typename std::enable_if<!std::is_same<T, VectorId>::value, int>::type = 0>
  VectorWithDistance(DistanceResult, VectorId) = delete;

  VectorWithDistance() = default;

  // Constructor with the correct order
  VectorWithDistance(VectorId vector_id_, DistanceResult distance_)
      : vector_id(vector_id_), distance(distance_) {}

  VectorWithDistance(VectorId vector_id_, DistanceResult distance_, ValueBuffer&& payload_)
      : vector_id(vector_id_), distance(distance_), payload(std::move(payload_)) {}

  // Copies vector id and payload from the vector index entry.
  template <IndexableVectorType Vector>
  VectorWithDistance(const VectorIndexEntry<Vector>& entry, DistanceResult distance_)
      : vector_id(entry.vector_id), distance(distance_), payload(entry.payload) {}

  // Copies vector id and payload from the vector index iterator entry.
  template <IndexableVectorType Vector>
  VectorWithDistance(const VectorIndexIteratorEntry<Vector>& entry, DistanceResult distance_)
      : vector_id(entry.vector_id), distance(distance_), payload(entry.payload) {}

  std::string ToString() const {
    return YB_STRUCT_TO_STRING(vector_id, distance);
  }

  // Whether this entry is greater than the specified (distance, vector id) pair in the
  // lexicographical order of (distance, vector_id).
  bool GreaterThan(DistanceResult other_distance, const VectorId& other_vector_id) const {
    return distance > other_distance ||
           (distance == other_distance && other_vector_id < vector_id);
  }

  // Sort in lexicographical order of (distance, vector_id).
  bool operator <(const VectorWithDistance& other) const {
    return other.GreaterThan(distance, vector_id);
  }

  bool operator>(const VectorWithDistance& other) const {
    return other < *this;
  }

  bool operator<=(const VectorWithDistance& other) const {
    return !(other < *this);
  }

  bool operator>=(const VectorWithDistance& other) const {
    return !(*this < other);
  }
};

template<ValidDistanceResultType DistanceResult>
bool operator==(const VectorWithDistance<DistanceResult>& lhs,
                const VectorWithDistance<DistanceResult>& rhs) {
  return YB_STRUCT_EQUALS(vector_id, distance);
}

template<ValidDistanceResultType DistanceResult>
std::ostream& operator<<(std::ostream& out, const VectorWithDistance<DistanceResult>& value) {
  return out << value.ToString();
}

template <IndexableVectorType Vector, ValidDistanceResultType DistanceResult>
DistanceFunction<Vector, DistanceResult> GetDistanceFunction(DistanceKind distance_kind) {
  switch (distance_kind) {
    case DistanceKind::kInnerProduct:
      return distance::DistanceInnerProduct<Vector>;
    case DistanceKind::kL2Squared:
      return distance::DistanceL2Squared<Vector>;
    case DistanceKind::kCosine:
      return distance::DistanceCosine<Vector>;
  }
  FATAL_INVALID_ENUM_VALUE(DistanceKind, distance_kind);
}

// Sort a heap's underlying data, truncate to max_results, and return as a vector of
// VectorWithDistance. The transform converts each heap entry to VectorWithDistance.
template<ValidDistanceResultType DistanceResult, class Collection, class Transform>
std::vector<VectorWithDistance<DistanceResult>> MakeResult(
    size_t max_results, Collection& data, Transform&& transform) {
  std::sort(data.begin(), data.end());
  data.resize(std::min(data.size(), max_results));
  std::vector<VectorWithDistance<DistanceResult>> result;
  result.reserve(data.size());
  for (auto& entry : data) {
    result.push_back(transform(entry));
  }
  return result;
}

template<
    ValidDistanceResultType DistanceResult,
    ContainerOf<VectorWithDistance<DistanceResult>> Collection>
std::vector<VectorWithDistance<DistanceResult>> MakeResult(
    size_t max_results, Collection& data) {
  return MakeResult<DistanceResult>(max_results, data, [](const auto& e) { return e; });
}

}  // namespace yb::vector_index
