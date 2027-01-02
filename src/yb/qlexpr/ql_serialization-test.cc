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

#include "yb/common/ql_type.h"
#include "yb/common/ql_value.h"

#include "yb/qlexpr/ql_serialization.h"

#include "yb/util/decimal.h"
#include "yb/util/test_macros.h"
#include "yb/util/write_buffer.h"

namespace yb::qlexpr {

// YSQL can store DECIMAL NaN and Infinity, but Cassandra BigDecimal cannot represent them, so a
// YCQL read of one must fail instead of sending bytes the driver would misread.
TEST(QLSerializationTest, DecimalSpecialFailsRead) {
  const auto decimal_type = QLType::Create(DataType::DECIMAL);

  QLValuePB finite;
  finite.set_decimal_value(util::Decimal("12.5").EncodeToComparable());
  WriteBuffer finite_buffer(1024);
  ASSERT_OK(SerializeValue(decimal_type, YQL_CLIENT_CQL, finite, &finite_buffer));
  ASSERT_GT(finite_buffer.size(), 0);

  for (const auto& special :
       {util::Decimal::NaN(), util::Decimal::PosInfinity(), util::Decimal::NegInfinity()}) {
    QLValuePB value;
    value.set_decimal_value(special.EncodeToComparable());
    WriteBuffer buffer(1024);
    auto status = SerializeValue(decimal_type, YQL_CLIENT_CQL, value, &buffer);
    ASSERT_TRUE(status.IsNotSupported()) << special << ": " << status;
    ASSERT_STR_CONTAINS(status.ToString(), "Unsupported decimal value " + special.ToString());
  }

  // A special nested in a collection fails the whole value.
  QLValuePB list;
  list.mutable_list_value()->add_elems()->set_decimal_value(
      util::Decimal("1").EncodeToComparable());
  list.mutable_list_value()->add_elems()->set_decimal_value(
      util::Decimal::NaN().EncodeToComparable());
  WriteBuffer list_buffer(1024);
  ASSERT_TRUE(SerializeValue(
      QLType::CreateTypeList(DataType::DECIMAL), YQL_CLIENT_CQL, list, &list_buffer)
      .IsNotSupported());
}

} // namespace yb::qlexpr
