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

#include <gtest/gtest.h>

#include "yb/dockv/decimal_special.h"

#include "yb/util/test_macros.h"

namespace yb::dockv {

TEST(DecimalSpecialTest, CheckedKeyEntryType) {
  for (auto sentinel : {util::kDecimalNegInfinitySentinel, util::kDecimalPosInfinitySentinel,
                        util::kDecimalNaNSentinel}) {
    for (auto sort_order : {SortOrder::kAscending, SortOrder::kDescending}) {
      auto type = ASSERT_RESULT(CheckedDecimalSpecialKeyEntryType(sentinel, sort_order));
      ASSERT_EQ(DecimalSpecialKeyEntryType(sentinel, sort_order), type);
    }
  }

  // Not a sentinel: the first byte of a finite comparable decimal (zero is 0x80).
  for (char not_sentinel : {'x', static_cast<char>(0x80), '\0'}) {
    auto type = CheckedDecimalSpecialKeyEntryType(not_sentinel, SortOrder::kAscending);
    ASSERT_NOK(type);
    ASSERT_TRUE(type.status().IsCorruption()) << type.status();
  }
}

}  // namespace yb::dockv
