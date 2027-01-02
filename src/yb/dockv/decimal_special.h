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

#include "yb/dockv/value_type.h"

#include "yb/gutil/macros.h"

#include "yb/util/algorithm_util.h"
#include "yb/util/decimal.h"
#include "yb/util/result.h"
#include "yb/util/status_format.h"

namespace yb::dockv {

// A DECIMAL NaN or Infinity is a payload-less key entry type in a DocDB key, and a one-byte
// sentinel (util::kDecimal*Sentinel) in a QLValue or a hash payload. These map between the two.

// The key entry type, in sort_order, of the special that sentinel stands for. kInvalid if sentinel
// is not a decimal special sentinel.
constexpr KeyEntryType DecimalSpecialKeyEntryType(char sentinel, SortOrder sort_order) {
  const bool desc = sort_order == SortOrder::kDescending;
  switch (sentinel) {
    case util::kDecimalNegInfinitySentinel:
      return desc ? KeyEntryType::kDecimalNegInfinityDescending
                  : KeyEntryType::kDecimalNegInfinity;
    case util::kDecimalPosInfinitySentinel:
      return desc ? KeyEntryType::kDecimalPosInfinityDescending
                  : KeyEntryType::kDecimalPosInfinity;
    case util::kDecimalNaNSentinel:
      return desc ? KeyEntryType::kDecimalNaNDescending : KeyEntryType::kDecimalNaN;
    default:
      return KeyEntryType::kInvalid;
  }
}

// As DecimalSpecialKeyEntryType, but a sentinel that is not a decimal special is Corruption, so a
// caller that has not checked the sentinel cannot encode kInvalid into a key.
inline Result<KeyEntryType> CheckedDecimalSpecialKeyEntryType(char sentinel, SortOrder sort_order) {
  const auto type = DecimalSpecialKeyEntryType(sentinel, sort_order);
  if (type == KeyEntryType::kInvalid) {
    return STATUS_FORMAT(
        Corruption, "Not a decimal special sentinel: $0", static_cast<int>(sentinel));
  }
  return type;
}

// The sentinel of a decimal special key entry type, of either sort order. 0 for any other type.
constexpr char DecimalSpecialSentinel(KeyEntryType type) {
  switch (type) {
    case KeyEntryType::kDecimalNegInfinity: FALLTHROUGH_INTENDED;
    case KeyEntryType::kDecimalNegInfinityDescending:
      return util::kDecimalNegInfinitySentinel;
    case KeyEntryType::kDecimalPosInfinity: FALLTHROUGH_INTENDED;
    case KeyEntryType::kDecimalPosInfinityDescending:
      return util::kDecimalPosInfinitySentinel;
    case KeyEntryType::kDecimalNaN: FALLTHROUGH_INTENDED;
    case KeyEntryType::kDecimalNaNDescending:
      return util::kDecimalNaNSentinel;
    default:
      return 0;
  }
}

}  // namespace yb::dockv
