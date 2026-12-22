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

#include <cstddef>
#include <string_view>
#include <utility>
#include <vector>

#include "yb/vector_index/distance.h"

namespace yb::vector_index {

// Distance between two float vectors. dimensions points to a size_t holding the number of
// coordinates, so the function fits hnswlib::DISTFUNC. Returns the values of the distance::
// reference functions, up to rounding: squared L2, 1 - inner product, 1 - cosine similarity.
using FloatDistanceFunction = float (*)(const void* lhs, const void* rhs, const void* dimensions);

// The implementation picked for this CPU, or the one forced by
// vector_index_float_distance_implementation.
FloatDistanceFunction GetFloatDistanceFunction(DistanceKind kind);

// What GetFloatDistanceFunction returns when vector_index_float_distance_implementation is forced.
FloatDistanceFunction TEST_PickFloatDistanceFunction(std::string_view forced, DistanceKind kind);

// Every implementation of kind this CPU can run, named by instruction set.
std::vector<std::pair<std::string_view, FloatDistanceFunction>> TEST_FloatDistanceImplementations(
    DistanceKind kind);

// Binds a float distance function to the number of coordinates.
class FloatDistance {
 public:
  FloatDistance(DistanceKind kind, size_t dimensions)
      : kind_(kind), function_(GetFloatDistanceFunction(kind)), dimensions_(dimensions) {}

  float operator()(const void* lhs, const void* rhs) const {
    return function_(lhs, rhs, &dimensions_);
  }

  DistanceKind kind() const {
    return kind_;
  }

 private:
  DistanceKind kind_;
  FloatDistanceFunction function_;
  size_t dimensions_;
};

} // namespace yb::vector_index
