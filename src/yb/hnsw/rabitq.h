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
#include <cstdint>
#include <vector>

#include "yb/vector_index/distance.h"

namespace yb::hnsw {

// A query prepared for RaBitQ::Estimate. Reused between searches to keep its buffers.
struct RaBitQQuery {
  // The rotated query relative to the centroid, quantized to 4 bits per coordinate as
  // low + delta * value. Bit plane j holds bit j of every value, see RaBitQ::kQueryBits.
  std::vector<uint64_t> planes;
  float low = 0;
  float delta = 0;
  // Sum of the rotated coordinates.
  float sum = 0;
  // |q - c|.
  float norm = 0;
  // <q, c>, used by inner product and cosine distances.
  float dot_centroid = 0;
  std::vector<float> rotated;
};

// RaBitQ quantization (Gao and Long, SIGMOD 2024): a vector o is stored as the signs of the
// coordinates of P(o - c), where c is the centroid and P a random rotation, plus a few factors.
// Estimates distances to such codes with an error bound, so a search can tell which candidates
// may need their exact distance.
// For cosine distance, vectors and queries are normalized first, and the distance is estimated as
// the inner product distance of the normalized vectors.
class RaBitQ {
 public:
  static constexpr size_t kQueryBits = 4;

  // The code is the bits of padded_dimensions() coordinates followed by kNumFactors floats.
  static constexpr size_t kNumFactors = 4;

  // centroid holds dimensions coordinates, see RaBitQCentroid.
  RaBitQ(
      vector_index::DistanceKind kind, size_t dimensions, uint64_t seed,
      std::vector<float> centroid);

  // The rotation pads vectors with zeros to a multiple of 64 coordinates.
  static size_t PaddedDimensions(size_t dimensions);
  static size_t CodeSize(size_t dimensions);

  size_t code_size() const {
    return CodeSize(dimensions_);
  }

  // Writes code_size() bytes of the code of vector to out. buffer is scratch space.
  void Encode(const float* vector, std::byte* out, std::vector<float>& buffer) const;

  // Prepares out for the query and returns it.
  const RaBitQQuery& PrepareQuery(const float* query, RaBitQQuery& out) const;

  // Returns the estimated distance from the query to the vector with the code.
  float Estimate(const RaBitQQuery& query, const std::byte* code) const;

  // Returns the bound of the estimation error for the code, which holds with high probability for
  // the given epsilon. The RaBitQ paper uses 1.9.
  float ErrorBound(const RaBitQQuery& query, const std::byte* code, float epsilon) const;

 private:
  // Writes in - centroid_ to out, padded with zeros to padded_dimensions_ coordinates.
  void Residual(const float* in, float* out) const;
  // Applies the random rotation to padded_dimensions_ coordinates of data in place.
  void Rotate(float* data) const;

  const vector_index::DistanceKind kind_;
  const size_t dimensions_;
  const size_t padded_dimensions_;
  // Length of the blocks the Walsh-Hadamard transforms run on: the largest power of 2 that is
  // not greater than padded_dimensions_.
  const size_t transform_size_;
  const std::vector<float> centroid_;
  // Random signs, padded_dimensions_ per round of the rotation.
  std::vector<float> signs_;
};

// Computes the centroid RaBitQ quantizes vectors against: their mean, of normalized vectors for
// cosine distance.
class RaBitQCentroid {
 public:
  RaBitQCentroid(vector_index::DistanceKind kind, size_t dimensions);

  void Add(const float* vector);
  std::vector<float> Finish() const;

 private:
  const vector_index::DistanceKind kind_;
  std::vector<double> sum_;
  size_t count_ = 0;
  std::vector<float> buffer_;
};

} // namespace yb::hnsw
