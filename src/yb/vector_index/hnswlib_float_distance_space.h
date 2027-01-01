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

#include "yb/vector_index/float_distance.h"
#include "yb/vector_index/hnswlib_include.h"

namespace yb::vector_index {

// hnswlib space over the float distance functions.
class HnswlibFloatDistanceSpace : public hnswlib::SpaceInterface<float> {
 public:
  HnswlibFloatDistanceSpace(DistanceKind kind, size_t dimensions)
      : function_(GetFloatDistanceFunction(kind)), dimensions_(dimensions) {}

  size_t get_data_size() override {
    return dimensions_ * sizeof(float);
  }

  hnswlib::DISTFUNC<float> get_dist_func() override {
    return function_;
  }

  void* get_dist_func_param() override {
    return &dimensions_;
  }

 private:
  const FloatDistanceFunction function_;
  size_t dimensions_;
};

} // namespace yb::vector_index
