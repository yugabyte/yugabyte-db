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

#include "ybgate/ybgate_api-test.h"
#include "yb/gutil/strings/join.h"
#include "yb/util/test_macros.h"

#include "yb/yql/pgwrapper/pg_mini_test_base.h"

DECLARE_bool(ysql_yb_enable_decimal_infinity_nan);

namespace yb {
namespace pgwrapper {

class PgTypeTest : public PgMiniTestBase {
};

TEST_F(PgTypeTest, YbTypeDetailsMatch) {
  auto conn = ASSERT_RESULT(Connect());
  auto rows = ASSERT_RESULT((conn.FetchRows<PGOid, std::string, int16_t, bool, char>(
    "SELECT oid, typname, typlen, typbyval, typalign FROM pg_type")));
  int nfound = 0;
  for (const auto& [pgtypoid, pgtypname, pgtyplen, pgtypbyval, pgtypalign] : rows) {
    int16_t ybtyplen;
    bool ybtypbyval;
    char ybtypalign;
    if (YbTypeDetailsTest(pgtypoid, &ybtyplen, &ybtypbyval, &ybtypalign)) {
      ++nfound;
      ASSERT_EQ(ybtyplen, pgtyplen)
        << "Mismatched typlen for type " << pgtypname << "(" << pgtypoid << "), "
        << "expected: " << pgtyplen << ", found: " << ybtyplen;
      ASSERT_EQ(ybtypbyval, pgtypbyval)
        << "Mismatched typbyval for type " << pgtypname << "(" << pgtypoid << "), "
        << "expected: " << pgtypbyval << ", found: " << ybtypbyval;
      ASSERT_EQ(ybtypalign, pgtypalign)
        << "Mismatched typalign for type " << pgtypname << "(" << pgtypoid << "), "
        << "expected: " << pgtypalign << ", found: " << ybtypalign;
    }
  }
  LOG(INFO) << "Mismatched 0 out of " << nfound << " tested";
  ASSERT_GT(nfound, 0);
}

class PgDecimalSpecialsDisabledTest : public PgMiniTestBase {
 protected:
  void SetUp() override {
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_ysql_yb_enable_decimal_infinity_nan) = false;
    PgMiniTestBase::SetUp();
  }
};

// A pushed-down UPDATE is evaluated by DocDB, which converts its result outside a Postgres
// backend. With the AutoFlag off, a NaN or Infinity result must fail the statement with the
// backend's error, rather than crash the tserver.
TEST_F(PgDecimalSpecialsDisabledTest, PushedDownUpdateRefusesSpecials) {
  auto conn = ASSERT_RESULT(Connect());
  ASSERT_OK(conn.Execute("CREATE TABLE t (k INT PRIMARY KEY, d NUMERIC)"));
  ASSERT_OK(conn.Execute("INSERT INTO t VALUES (1, 1)"));

  for (const auto& [expr, special] : {std::pair{"d * 'NaN'::numeric", "NaN"},
                                      std::pair{"d + 'Infinity'::numeric", "Infinity"}}) {
    const auto update = Format("UPDATE t SET d = $0 WHERE k = 1", expr);
    // A single-row UPDATE with no scan under it is pushed down.
    const auto plan = JoinStrings(
        ASSERT_RESULT(conn.FetchRows<std::string>("EXPLAIN (COSTS OFF) " + update)), "\n");
    ASSERT_STR_CONTAINS(plan, "Result t");
    ASSERT_STR_NOT_CONTAINS(plan, "Scan");

    auto status = conn.Execute(update);
    ASSERT_NOK(status);
    ASSERT_STR_CONTAINS(status.ToString(), Format("DECIMAL does not support $0 yet", special));
  }
  ASSERT_EQ(ASSERT_RESULT(conn.FetchRow<std::string>("SELECT d::text FROM t WHERE k = 1")), "1");
}

} // namespace pgwrapper
} // namespace yb
