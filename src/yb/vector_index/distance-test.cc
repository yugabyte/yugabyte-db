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

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <string_view>
#include <vector>

#include "yb/vector_index/distance.h"
#include "yb/vector_index/float_distance.h"

#include "yb/util/flags.h"
#include "yb/util/random_util.h"
#include "yb/util/test_util.h"

namespace yb::vector_index {

class DistanceTest : public YBTest {
};

// Vectors normalized by this binary and then compacted by an older one into a chunk without
// vectors_normalized are normalized again after the next upgrade, while the vector index check
// compares the stored vector with the row vector normalized once.
TEST_F(DistanceTest, NormalizeVectorTwice) {
  constexpr size_t kNumVectors = 2000;
  size_t num_changed = 0;
  for (size_t dimensions : {1, 2, 3, 8, 100, 768, 1536}) {
    for (double scale : {1e-23, 1e-3, 1.0, 1e3, 1e20}) {
      for (size_t i = 0; i != kNumVectors; ++i) {
        std::vector<float> vector(dimensions);
        for (auto& x : vector) {
          x = static_cast<float>(RandomUniformReal(-1.0, 1.0) * scale);
        }
        NormalizeVector(vector);
        const auto squared_length = SquaredLength(vector);
        if (squared_length != 0) {
          ASSERT_NEAR(squared_length, 1, 1e-6);
        }
        auto twice = vector;
        NormalizeVector(twice);
        num_changed += twice != vector;
      }
    }
  }
  ASSERT_EQ(num_changed, 0);
}

TEST_F(DistanceTest, NormalizeZeroVector) {
  std::vector<float> vector(8);
  NormalizeVector(vector);
  ASSERT_EQ(vector, std::vector<float>(8));
}

// IsZeroVector must agree with SquaredLength(vector) == 0, which NormalizeVector uses to leave a
// vector as is.
TEST_F(DistanceTest, IsZeroVector) {
  const auto kDenormMin = std::numeric_limits<float>::denorm_min();
  for (const std::vector<float>& vector : std::vector<std::vector<float>>{
           {0, 0}, {-0.0f, 0}, {0, 0, kDenormMin}, {0, -kDenormMin}, {0, 1}, {1, 0}}) {
    ASSERT_EQ(IsZeroVector(vector), SquaredLength(vector) == 0) << AsString(vector);
  }
  ASSERT_TRUE(IsZeroVector(std::vector<float>{0, 0}));
  ASSERT_FALSE(IsZeroVector(std::vector<float>{0, 0, kDenormMin}));
  ASSERT_TRUE(IsZeroVector(std::vector<uint8_t>(4)));
  ASSERT_FALSE(IsZeroVector(std::vector<uint8_t>{0, 0, 1}));
}

// Every float distance function this CPU runs must match the reference functions up to rounding,
// including dimensions that leave a tail after the vectorized part.
TEST_F(DistanceTest, FloatDistanceFunctions) {
  std::normal_distribution<float> distribution;
  auto& rng = ThreadLocalRandom();
  std::vector<size_t> dimensions_list;
  for (size_t dimensions = 1; dimensions <= 130; ++dimensions) {
    dimensions_list.push_back(dimensions);
  }
  dimensions_list.insert(dimensions_list.end(), {1535, 1536, 2049});
  for (auto kind : DistanceKindList()) {
    auto reference = GetDistanceFunction<FloatVector, float>(kind);
    auto implementations = TEST_FloatDistanceImplementations(kind);
    ASSERT_TRUE(std::ranges::any_of(implementations, [kind](const auto& implementation) {
      return implementation.second == GetFloatDistanceFunction(kind);
    })) << AsString(kind);
    for (const auto& [isa, function] : implementations) {
      LOG(INFO) << "Checking " << isa << ", " << AsString(kind);
      for (auto dimensions : dimensions_list) {
        FloatVector lhs(dimensions);
        FloatVector rhs(dimensions);
        for (size_t i = 0; i != dimensions; ++i) {
          lhs[i] = distribution(rng);
          rhs[i] = distribution(rng);
        }
        auto expected = reference(lhs, rhs);
        auto actual = function(lhs.data(), rhs.data(), &dimensions);
        // The sums reach about dimensions in magnitude, and reordering them changes the last bits.
        ASSERT_NEAR(actual, expected, 1e-5 * (dimensions + 1))
            << isa << ", " << AsString(kind) << ", dimensions: " << dimensions;
      }
      FloatVector zero(8);
      FloatVector one(8);
      one[3] = 1;
      size_t dimensions = 8;
      ASSERT_EQ(function(zero.data(), zero.data(), &dimensions), reference(zero, zero))
          << isa << ", " << AsString(kind);
      ASSERT_EQ(function(zero.data(), one.data(), &dimensions), reference(zero, one))
          << isa << ", " << AsString(kind);
      // Its squared norm overflows float.
      FloatVector huge(8);
      huge[0] = 1e20;
      ASSERT_EQ(function(huge.data(), one.data(), &dimensions), reference(huge, one))
          << isa << ", " << AsString(kind);
    }
  }
}

TEST_F(DistanceTest, ForcedFloatDistanceImplementation) {
  // The kind with a separate function in every implementation.
  constexpr auto kKind = DistanceKind::kCosine;
  const auto implementations = TEST_FloatDistanceImplementations(kKind);
  const auto preferred = implementations.front().second;
  auto find = [&implementations](std::string_view name) {
    return std::ranges::find(
        implementations, name, [](const auto& implementation) { return implementation.first; });
  };
  ASSERT_EQ(TEST_PickFloatDistanceFunction("", kKind), preferred);
  ASSERT_NE(find("baseline"), implementations.end());
  ASSERT_EQ(TEST_PickFloatDistanceFunction("BASELINE", kKind), find("baseline")->second);
  // No CPU runs both, so at least one falls back to the preferred implementation.
  for (const std::string name : {"AVX2", "SVE"}) {
    auto it = find(name);
    ASSERT_EQ(
        TEST_PickFloatDistanceFunction(name, kKind),
        it != implementations.end() ? it->second : preferred) << name;
  }

  const std::string kFlag = "vector_index_float_distance_implementation";
  for (const std::string value : {"", "baseline", "avx-512 ICE lake", "sve"}) {
    ASSERT_OK(flags_internal::ValidateFlagValue(kFlag, value));
  }
  ASSERT_NOK(flags_internal::ValidateFlagValue(kFlag, "AVX512"));
}

}  // namespace yb::vector_index
