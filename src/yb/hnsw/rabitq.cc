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

#include "yb/hnsw/rabitq.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <random>
#include <span>

#include "yb/gutil/port.h"

#include "yb/util/logging.h"
#include "yb/util/math_util.h"

namespace yb::hnsw {

namespace {

// Rounds of random sign flips followed by a Walsh-Hadamard transform. Odd rounds transform the
// last transform_size coordinates, even rounds the first ones, so every coordinate is mixed when
// the padded dimensions are not a power of 2.
constexpr size_t kRotationRounds = 4;

constexpr size_t kBitsPerWord = 64;

constexpr uint32_t kMaxQueryValue = (1U << RaBitQ::kQueryBits) - 1;

// Indexes of the factors that follow the bits of a code.
enum class Factor : size_t {
  // |o - c|.
  kNorm,
  // |o - c|^2 / sum(|P(o - c)|): <o - c, q - c> is estimated as this factor times
  // 2 * sum(rotated query coordinates where the code has 1) - sum(rotated query coordinates).
  kRescale,
  // The estimation error of <o - c, q - c> divided by epsilon * |q - c|.
  kError,
  // <o - c, c>.
  kDotCentroid,
};

size_t LargestPowerOf2NotGreater(size_t value) {
  return std::bit_floor(value);
}

size_t FactorOffset(size_t padded_dimensions, Factor factor) {
  return padded_dimensions / 8 + std::to_underlying(factor) * sizeof(float);
}

float LoadFactor(const std::byte* code, size_t padded_dimensions, Factor factor) {
  return UnalignedLoad<float>(code + FactorOffset(padded_dimensions, factor));
}

void StoreFactor(std::byte* code, size_t padded_dimensions, Factor factor, float value) {
  UnalignedStore(code + FactorOffset(padded_dimensions, factor), value);
}

// Unnormalized fast Walsh-Hadamard transform of size coordinates, size is a power of 2.
void WalshHadamardTransform(float* data, size_t size) {
  for (size_t half = 1; half < size; half <<= 1) {
    for (size_t start = 0; start < size; start += half << 1) {
      for (size_t i = start; i != start + half; ++i) {
        auto lhs = data[i];
        auto rhs = data[i + half];
        data[i] = lhs + rhs;
        data[i + half] = lhs - rhs;
      }
    }
  }
}

bool NormalizesVectors(vector_index::DistanceKind kind) {
  return kind == vector_index::DistanceKind::kCosine;
}

// Writes the vector to out, normalized when the distance requires it.
void PrepareInput(
    vector_index::DistanceKind kind, const float* in, size_t dimensions, float* out) {
  std::copy_n(in, dimensions, out);
  if (NormalizesVectors(kind)) {
    vector_index::NormalizeVector(std::span(out, dimensions));
  }
}

} // namespace

RaBitQ::RaBitQ(
    vector_index::DistanceKind kind, size_t dimensions, uint64_t seed,
    std::vector<float> centroid)
    : kind_(kind), dimensions_(dimensions), padded_dimensions_(PaddedDimensions(dimensions)),
      transform_size_(LargestPowerOf2NotGreater(padded_dimensions_)),
      centroid_(std::move(centroid)) {
  CHECK_EQ(centroid_.size(), dimensions_);
  std::mt19937_64 rng(seed);
  signs_.reserve(kRotationRounds * padded_dimensions_);
  while (signs_.size() < kRotationRounds * padded_dimensions_) {
    // mt19937_64 output is fixed by the standard, unlike the distributions, so the rotation is the
    // same on every platform.
    auto bits = rng();
    for (size_t i = 0; i != kBitsPerWord && signs_.size() < signs_.capacity(); ++i) {
      signs_.push_back((bits >> i) & 1 ? 1.0f : -1.0f);
    }
  }
}

size_t RaBitQ::PaddedDimensions(size_t dimensions) {
  return round_up_multiple_of(dimensions, kBitsPerWord);
}

size_t RaBitQ::CodeSize(size_t dimensions) {
  return PaddedDimensions(dimensions) / 8 + kNumFactors * sizeof(float);
}

void RaBitQ::Rotate(float* data) const {
  const auto scale = 1.0f / std::sqrt(static_cast<float>(transform_size_));
  for (size_t round = 0; round != kRotationRounds; ++round) {
    const auto* signs = signs_.data() + round * padded_dimensions_;
    for (size_t i = 0; i != padded_dimensions_; ++i) {
      data[i] *= signs[i];
    }
    auto* block = data + (round & 1 ? padded_dimensions_ - transform_size_ : 0);
    WalshHadamardTransform(block, transform_size_);
    for (size_t i = 0; i != transform_size_; ++i) {
      block[i] *= scale;
    }
  }
}

void RaBitQ::Residual(const float* in, float* out) const {
  PrepareInput(kind_, in, dimensions_, out);
  for (size_t i = 0; i != dimensions_; ++i) {
    out[i] -= centroid_[i];
  }
  std::fill(out + dimensions_, out + padded_dimensions_, 0.0f);
}

void RaBitQ::Encode(const float* vector, std::byte* out, std::vector<float>& buffer) const {
  auto& residual = buffer;
  residual.resize(padded_dimensions_);
  Residual(vector, residual.data());
  double norm_sq = 0;
  double dot_centroid = 0;
  for (size_t i = 0; i != dimensions_; ++i) {
    norm_sq += static_cast<double>(residual[i]) * residual[i];
    dot_centroid += static_cast<double>(residual[i]) * centroid_[i];
  }
  Rotate(residual.data());

  double abs_sum = 0;
  for (size_t word = 0; word != padded_dimensions_ / kBitsPerWord; ++word) {
    uint64_t bits = 0;
    for (size_t i = 0; i != kBitsPerWord; ++i) {
      auto value = residual[word * kBitsPerWord + i];
      abs_sum += std::abs(value);
      bits |= static_cast<uint64_t>(value > 0) << i;
    }
    UnalignedStore(out + word * sizeof(uint64_t), bits);
  }

  const auto norm = std::sqrt(norm_sq);
  float rescale = 0;
  float error = 0;
  if (abs_sum > 0) {
    rescale = static_cast<float>(norm_sq / abs_sum);
    // <x, o'> of the paper: the cosine between the code and the rotated residual.
    auto code_cosine = std::min(abs_sum / (norm * std::sqrt(padded_dimensions_)), 1.0);
    error = static_cast<float>(
        norm * std::sqrt(1 - code_cosine * code_cosine) / code_cosine /
        std::sqrt(padded_dimensions_ - 1));
  }
  StoreFactor(out, padded_dimensions_, Factor::kNorm, static_cast<float>(norm));
  StoreFactor(out, padded_dimensions_, Factor::kRescale, rescale);
  StoreFactor(out, padded_dimensions_, Factor::kError, error);
  StoreFactor(out, padded_dimensions_, Factor::kDotCentroid, static_cast<float>(dot_centroid));
}

const RaBitQQuery& RaBitQ::PrepareQuery(const float* query, RaBitQQuery& out) const {
  auto& rotated = out.rotated;
  rotated.resize(padded_dimensions_);
  Residual(query, rotated.data());
  float norm_sq = 0;
  float dot_centroid = 0;
  for (size_t i = 0; i != dimensions_; ++i) {
    norm_sq += rotated[i] * rotated[i];
    // <q, c> = <q - c, c> + <c, c>.
    dot_centroid += (rotated[i] + centroid_[i]) * centroid_[i];
  }
  out.norm = std::sqrt(norm_sq);
  out.dot_centroid = dot_centroid;
  Rotate(rotated.data());

  auto [low, high] = std::ranges::minmax(rotated);
  out.low = low;
  out.delta = (high - low) / kMaxQueryValue;
  out.sum = 0;
  const auto num_words = padded_dimensions_ / kBitsPerWord;
  out.planes.assign(kQueryBits * num_words, 0);
  for (size_t i = 0; i != padded_dimensions_; ++i) {
    out.sum += rotated[i];
    uint32_t value = 0;
    if (out.delta > 0) {
      value = std::min<uint32_t>(
          static_cast<uint32_t>(std::lround((rotated[i] - low) / out.delta)), kMaxQueryValue);
    }
    for (size_t bit = 0; bit != kQueryBits; ++bit) {
      out.planes[bit * num_words + i / kBitsPerWord] |=
          static_cast<uint64_t>((value >> bit) & 1) << (i % kBitsPerWord);
    }
  }
  return out;
}

float RaBitQ::Estimate(const RaBitQQuery& query, const std::byte* code) const {
  const auto num_words = padded_dimensions_ / kBitsPerWord;
  uint32_t ones = 0;
  uint32_t weighted = 0;
  for (size_t word = 0; word != num_words; ++word) {
    auto bits = UnalignedLoad<uint64_t>(code + word * sizeof(uint64_t));
    ones += std::popcount(bits);
    for (size_t bit = 0; bit != kQueryBits; ++bit) {
      weighted += std::popcount(bits & query.planes[bit * num_words + word]) << bit;
    }
  }
  // Sum of the rotated query coordinates where the code has 1.
  auto selected_sum = query.delta * weighted + query.low * ones;
  auto dot = LoadFactor(code, padded_dimensions_, Factor::kRescale) *
             (2 * selected_sum - query.sum);
  if (kind_ == vector_index::DistanceKind::kL2Squared) {
    auto norm = LoadFactor(code, padded_dimensions_, Factor::kNorm);
    return norm * norm + query.norm * query.norm - 2 * dot;
  }
  // <o, q> = <o - c, q - c> + <o - c, c> + <q, c>.
  return 1 - (dot + LoadFactor(code, padded_dimensions_, Factor::kDotCentroid) +
              query.dot_centroid);
}

float RaBitQ::ErrorBound(const RaBitQQuery& query, const std::byte* code, float epsilon) const {
  auto result = epsilon * LoadFactor(code, padded_dimensions_, Factor::kError) * query.norm;
  return kind_ == vector_index::DistanceKind::kL2Squared ? 2 * result : result;
}

RaBitQCentroid::RaBitQCentroid(vector_index::DistanceKind kind, size_t dimensions)
    : kind_(kind), sum_(dimensions) {}

void RaBitQCentroid::Add(const float* vector) {
  buffer_.resize(sum_.size());
  PrepareInput(kind_, vector, sum_.size(), buffer_.data());
  for (size_t i = 0; i != sum_.size(); ++i) {
    sum_[i] += buffer_[i];
  }
  ++count_;
}

std::vector<float> RaBitQCentroid::Finish() const {
  std::vector<float> result(sum_.size());
  if (count_) {
    for (size_t i = 0; i != sum_.size(); ++i) {
      result[i] = static_cast<float>(sum_[i] / count_);
    }
  }
  return result;
}

} // namespace yb::hnsw
