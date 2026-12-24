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

#include <atomic>
#include <cstring>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "yb/util/logging.h"
#include <gtest/gtest.h>

#include "ybgate/ybgate_api.h"
#include "ybgate/ybgate_status.h"
#include "ybgate/ybgate_api-test.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/yb_pg_errcodes.h"

class YbGateTest : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    google::InitGoogleLogging("");
    // yb-tserver and yb-master run YbgInit at startup, before any thread compiles an expression.
    YbgStatus status = YbgInit("");
    CHECK(!YbgStatusIsError(status)) << YbgStatusGetMessage(status);
    YbgStatusDestroy(status);
  }

  void TearDown() override {
    ASSERT_EQ(YBCPgGetThreadLocalJumpBuffer(), nullptr);
  }
};

TEST_F(YbGateTest, ElogLog) {
  auto ybg_status = YbgTest(YBGATE_TEST_ELOG_LOG);
  // elog(LOG) makes status OK
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, ElogNotice) {
  auto ybg_status = YbgTest(YBGATE_TEST_ELOG_NOTICE);
  // elog(NOTICE) makes status OK
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, ElogWarning) {
  auto ybg_status = YbgTest(YBGATE_TEST_ELOG_WARN);
  // elog(WARNING) makes status OK
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, ElogError) {
  auto ybg_status = YbgTest(YBGATE_TEST_ELOG_ERROR);
  // elog(ERROR) makes error status
  EXPECT_EQ(YbgStatusIsError(ybg_status), true);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportLog) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_LOG);
  // ereport(LOG) makes status OK
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportWarning) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_WARN);
  // ereport(WARNING) makes status OK
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportError) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_ERROR);
  // ereport(ERROR) makes error status
  EXPECT_EQ(YbgStatusIsError(ybg_status), true);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportFatal) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_FATAL);
  // ereport(FATAL) makes error status
  EXPECT_EQ(YbgStatusIsError(ybg_status), true);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportPanic) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_PANIC);
  // ereport(PANIC) makes error status
  EXPECT_EQ(YbgStatusIsError(ybg_status), true);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportErrorLocation) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_ERROR_LOCATION);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // check status location fields
  EXPECT_STREQ(YbgStatusGetFilename(ybg_status), "ybgate_api-test.c");
  // *** Line number may change if ybgate_api-test.c is modified ***
  EXPECT_EQ(YbgStatusGetLineNumber(ybg_status), 137);
  EXPECT_STREQ(YbgStatusGetFuncname(ybg_status), "yb_test");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportErrorCode) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_ERROR_CODE);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the error code
  EXPECT_EQ(YbgStatusGetSqlError(ybg_status),
            std::to_underlying(yb::YBPgErrorCode::YB_PG_DIVISION_BY_ZERO));
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportFormat) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_FORMAT);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  int32_t numargs = 0;
  const char **args = YbgStatusGetMessageArgs(ybg_status, &numargs);
  // Assert number of arguments is accurate
  ASSERT_EQ(numargs, 9);
  // then check each individual argument
  EXPECT_STREQ(args[0], "42"); // 2.
  EXPECT_STREQ(args[1], "12.300000"); // 3.
  EXPECT_STREQ(args[2], "foo"); // 4.
  EXPECT_STREQ(args[3], "100"); // 5.
  EXPECT_STREQ(args[4], "  34"); // 6.
  EXPECT_STREQ(args[5], "123456789012"); // 7.
  EXPECT_STREQ(args[6], " 87.65"); // 8.
  EXPECT_STREQ(args[7], "  1024.900"); // 9.
  EXPECT_STREQ(args[8], "+3.579864E+03"); // 10.
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportFormatTooLongArg) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_FORMAT_TOO_LONG_ARG);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  int32_t numargs = 0;
  const char **args = YbgStatusGetMessageArgs(ybg_status, &numargs);
  // Assert number of arguments is accurate
  ASSERT_EQ(numargs, 10);
  // then check each individual argument
  EXPECT_STREQ(args[0], "[argument is too long]"); // 1.
  EXPECT_STREQ(args[1], "42");                     // 2.
  EXPECT_STREQ(args[2], "9223372036854775807");    // 3.
  EXPECT_STREQ(args[3], "-9223372036854775807");   // 4.
  EXPECT_STREQ(args[4], "18446744073709551615");   // 5.
  EXPECT_STREQ(args[5], "9223372036854775807");    // 6.
  EXPECT_STREQ(args[6], "-9223372036854775807");   // 7.
  EXPECT_STREQ(args[7], "18446744073709551615");   // 8.
  EXPECT_STREQ(args[8], "2.3e-308");               // 9.
  EXPECT_STREQ(args[9], "1.7e+308");               // 10.
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, ElogFormatErrno) {
  auto ybg_status = YbgTest(YBGATE_TEST_ELOG_FORMAT_ERRNO);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  int32_t numargs = 0;
  const char **args = YbgStatusGetMessageArgs(ybg_status, &numargs);
  ASSERT_EQ(numargs, 2);
  // Check %m was rendered properly
  EXPECT_STREQ(args[1], "No such file or directory");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportAndLog) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_AND_LOG);
  // Log while forming ereport does not prevent making error status
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the message and the argument are from ereport
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "error message: %s");
  EXPECT_STREQ(YbgStatusGetMessageArgs(ybg_status, nullptr)[0], "OK");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportAndError) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_AND_ERROR);
  // New ereport while forming ereport makes the status
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the message is from second ereport
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status),
               "another ereport while composing an error");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreportAndTryCatch) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_AND_TRY_CATCH);
  // Error while forming ereport is caught, so error status is successfully made
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the error message and the argument are from ereport
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "error message: %s");
  EXPECT_STREQ(YbgStatusGetMessageArgs(ybg_status, nullptr)[0], "OK");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, TryCatch) {
  auto ybg_status = YbgTest(YBGATE_TEST_TRY_CATCH);
  // Caught error makes status OK
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, TryCatchRethrow) {
  auto ybg_status = YbgTest(YBGATE_TEST_TRY_CATCH_RETHROW);
  // Rethrown error makes error status
  EXPECT_EQ(YbgStatusIsError(ybg_status), true);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, TryCatchLog) {
  auto ybg_status = YbgTest(YBGATE_TEST_TRY_CATCH_LOG);
  // Caught error makes status OK, log does not change it
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, TryCatchError) {
  auto ybg_status = YbgTest(YBGATE_TEST_TRY_CATCH_ERROR);
  // Error caught but other one makes error status
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the status carries message from the second error
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status),
               "another ereport while handling an error");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, TryCatchDoubleError) {
  auto ybg_status = YbgTest(YBGATE_TEST_TRY_CATCH_DOUBLE_ERROR);
  // Error caught but other one makes error status
  ASSERT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, NestedTryTryCatch) {
  auto ybg_status = YbgTest(YBGATE_TEST_NESTED_TRY_TRY_CATCH);
  // Nested error is caught, next ereport makes error status
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the message is from the next error
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "direct error");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, NestedTryTryCatchRethrow) {
  auto ybg_status = YbgTest(YBGATE_TEST_NESTED_TRY_TRY_CATCH_RETHROW);
  // Nested error is caught, but rethrown, so it makes error status
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the message is from the nested error
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "nested PG_TRY with ereport");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, NestedCatchTryCatch) {
  auto ybg_status = YbgTest(YBGATE_TEST_NESTED_CATCH_TRY_CATCH);
  // Nested error is caught
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, NestedCatchTryCatchRethrow) {
  auto ybg_status = YbgTest(YBGATE_TEST_NESTED_CATCH_TRY_CATCH_RETHROW);
  // Nested error is caught and rethrown
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  // Check the message is from the nested error
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "nested PG_TRY with ereport");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EdataLog) {
  auto ybg_status = YbgTest(YBGATE_TEST_EDATA_LOG);
  // Nested error is caught
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EdataThrow) {
  auto ybg_status = YbgTest(YBGATE_TEST_EDATA_THROW);
  // Nested error is caught
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "Modified error");
  YbgStatusDestroy(ybg_status);
}

// errsave() with no ErrorSaveContext must raise a normal YbGate error.
// Before the fix it fell through to the single-threaded errstart(), which
// found ErrorContext == NULL and killed the tserver with exit(2).
TEST_F(YbGateTest, ErrsaveNoContext) {
  auto ybg_status = YbgTest(YBGATE_TEST_ERRSAVE_NO_CONTEXT);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "errsave without a soft error context");
  EXPECT_EQ(YbgStatusGetSqlError(ybg_status),
            std::to_underlying(yb::YBPgErrorCode::YB_PG_DIVISION_BY_ZERO));
  YbgStatusDestroy(ybg_status);
}

// A context of another node type is no soft error context, as in
// errsave_start().
TEST_F(YbGateTest, ErrsaveOtherContext) {
  auto ybg_status = YbgTest(YBGATE_TEST_ERRSAVE_OTHER_CONTEXT);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "errsave with another node as the context");
  EXPECT_EQ(YbgStatusGetSqlError(ybg_status),
            std::to_underlying(yb::YBPgErrorCode::YB_PG_DIVISION_BY_ZERO));
  YbgStatusDestroy(ybg_status);
}

// An ErrorSaveContext that wants no details collects the soft error, and
// control returns to the caller, as in a backend.
TEST_F(YbGateTest, ErrsaveWithContext) {
  auto ybg_status = YbgTest(YBGATE_TEST_ERRSAVE_WITH_CONTEXT);
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

// The YbGate error frame has no detail, hint or context fields, so a context
// that wants the details gets a normal error instead (#35437).
TEST_F(YbGateTest, ErrsaveDetailsWanted) {
  auto ybg_status = YbgTest(YBGATE_TEST_ERRSAVE_DETAILS_WANTED);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "soft error with details wanted");
  YbgStatusDestroy(ybg_status);
}

// ereturn() reports through errsave_domain(): a normal error with no
// context, the dummy return value with one.
TEST_F(YbGateTest, EreturnNoContext) {
  auto ybg_status = YbgTest(YBGATE_TEST_ERETURN_NO_CONTEXT);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "ereturn soft error");
  EXPECT_EQ(YbgStatusGetSqlError(ybg_status),
            std::to_underlying(yb::YBPgErrorCode::YB_PG_DIVISION_BY_ZERO));
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, EreturnWithContext) {
  auto ybg_status = YbgTest(YBGATE_TEST_ERETURN_WITH_CONTEXT);
  EXPECT_EQ(YbgStatusIsError(ybg_status), false);
  YbgStatusDestroy(ybg_status);
}

// errhint_internal() drops the hint in a tserver thread, like errhint(),
// instead of reaching the backend error stack.
TEST_F(YbGateTest, EreportHintInternal) {
  auto ybg_status = YbgTest(YBGATE_TEST_EREPORT_HINT_INTERNAL);
  ASSERT_EQ(YbgStatusIsError(ybg_status), true);
  EXPECT_STREQ(YbgStatusGetMessage(ybg_status), "error with an internal hint");
  YbgStatusDestroy(ybg_status);
}

TEST_F(YbGateTest, NoRepElogLog) {
  // If error is not raised, YbGate works without setting up error handling
  YbgTestNoReporting(YBGATE_TEST_ELOG_LOG);
}

TEST_F(YbGateTest, NoRepElogError) {
  // If error is raised, YbGate crashes without setting up error handling
  EXPECT_DEATH(YbgTestNoReporting(YBGATE_TEST_ELOG_ERROR),
               "PG error reporting has not been set up");
}

TEST_F(YbGateTest, NoRepTryCatch) {
  // If error is raised and caught, YbGate works without setting up error handling
  YbgTestNoReporting(YBGATE_TEST_TRY_CATCH);
}

TEST_F(YbGateTest, NoRepTryCatchRethrow) {
  // If error is caught and rethrown, YbGate crashes without setting up error handling
  EXPECT_DEATH(YbgTestNoReporting(YBGATE_TEST_TRY_CATCH_RETHROW),
               "PG error reporting has not been set up");
}

namespace {

std::string Int4Const(int value) {
  // The constant's datum bytes, little-endian, as the serialized form lists them.
  std::string bytes;
  const auto bits = static_cast<uint32_t>(value);
  for (int i = 0; i < 4; ++i) {
    bytes += std::to_string((bits >> (8 * i)) & 0xff) + " ";
  }
  return "{CONST :consttype 23 :consttypmod -1 :constcollid 0 :constlen 4 :constbyval true "
         ":constisnull false :location -1 :constvalue 4 [ " + bytes + "0 0 0 0 ]}";
}

// Column 2 of type int4, as Postgres serializes a reference to it.
const char* const kInt4Var2 =
    "{VAR :varno 1 :varattno 2 :vartype 23 :vartypmod -1 :varcollid 0 :varnullingrels (b) "
    ":varlevelsup 0 :varreturningtype 0 :varnosyn 1 :varattnosyn 2 :location -1}";

// Column 1 of type int4.
const char* const kInt4Var1 =
    "{VAR :varno 1 :varattno 1 :vartype 23 :vartypmod -1 :varcollid 0 :varnullingrels (b) "
    ":varlevelsup 0 :varreturningtype 0 :varnosyn 1 :varattnosyn 1 :location -1}";

// An int4[] (1007) constant, as the bytes that the serialized form lists. The 24-byte header holds
// the varlena length, the number of dimensions, the data offset (0 means no NULLs), the element
// type, the dimension and its lower bound. The elements follow.
std::string Int4ArrayConst(const std::vector<int32_t>& values) {
  std::vector<uint32_t> words = {
      static_cast<uint32_t>((24 + 4 * values.size()) << 2), 1, 0, 23,
      static_cast<uint32_t>(values.size()), 1};
  for (auto v : values) {
    words.push_back(static_cast<uint32_t>(v));
  }
  std::string bytes;
  for (auto w : words) {
    for (int i = 0; i < 4; ++i) {
      bytes += std::to_string((w >> (8 * i)) & 0xff) + " ";
    }
  }
  return "{CONST :consttype 1007 :consttypmod -1 :constcollid 0 :constlen -1 :constbyval false "
         ":constisnull false :location -1 :constvalue " + std::to_string(4 * words.size()) +
         " [ " + bytes + "]}";
}

// left / right, with int4div (154).
std::string Divide(const std::string& left, const std::string& right) {
  return "{OPEXPR :opno 528 :opfuncid 154 :opresulttype 23 :opretset false :opcollid 0 "
         ":inputcollid 0 :args (" + left + " " + right + ") :location -1}";
}

// left + right > 0, with int4pl (177) and int4gt (147).
std::string PlusGreaterThanZero(const std::string& left, const std::string& right) {
  return "{OPEXPR :opno 521 :opfuncid 147 :opresulttype 16 :opretset false :opcollid 0 "
         ":inputcollid 0 :args ({OPEXPR :opno 551 :opfuncid 177 :opresulttype 23 :opretset false "
         ":opcollid 0 :inputcollid 0 :args (" + left + " " + right + ") :location -1} " +
         Int4Const(0) + ") :location -1}";
}

// A compiled expression over a row context, in a memory context of its own.
class CompiledQual {
 public:
  CompiledQual(std::string expr_str, int32_t natts, std::vector<uint32_t> typids)
      : expr_str_(std::move(expr_str)), natts_(natts), typids_(std::move(typids)) {}

  ~CompiledQual() {
    if (memctx_) {
      YbgSetCurrentMemoryContext(memctx_);
      CHECK(!YbgStatusIsError(YbgDeleteMemoryContext()));
      YbgSetCurrentMemoryContext(old_ctx_);
    }
  }

  // Returns whether every step succeeded.
  bool Prepare() {
    if (!Ok(YbgCreateMemoryContext(nullptr, "test", &memctx_))) {
      return false;
    }
    old_ctx_ = YbgSetCurrentMemoryContext(memctx_);
    YbgPreparedExpr expr = nullptr;
    bool compilable = false;
    return Ok(YbgPrepareExpr(expr_str_.data(), &expr, YbgGetPgVersion())) &&
           Ok(YbgExprIsCompilable(expr, &compilable)) && compilable &&
           Ok(YbgRowContextCreate(natts_, typids_.data(), &row_)) &&
           Ok(YbgCompileExpr(expr, &compiled_));
  }

  // Returns true if the status is not an error. It also destroys the status.
  static bool Ok(YbgStatus status) {
    const bool ok = !YbgStatusIsError(status);
    YbgStatusDestroy(status);
    return ok;
  }

  YbgStatus Eval(bool* match) { return YbgEvalCompiledQual(row_, &compiled_, 1, match); }

  YbgMemoryContext memctx() const { return memctx_; }
  YbgRowContext row() const { return row_; }

 private:
  std::string expr_str_;
  int32_t natts_;
  std::vector<uint32_t> typids_;
  YbgMemoryContext memctx_ = nullptr;
  YbgMemoryContext old_ctx_ = nullptr;
  YbgRowContext row_ = nullptr;
  YbgCompiledExpr compiled_ = nullptr;
};

} // namespace

// An error in a compiled WHERE clause jumps out of YbgEvalCompiledQual with another memory context
// current. YbgRowContextRestoreMemory must switch back to the caller's context. Otherwise the
// thread keeps a context that is freed with the executor, and later ybgate callers would use it.
TEST_F(YbGateTest, CompiledQualErrorRestoresMemoryContext) {
  // 1 / 0 > 0, with int4div (154).
  const auto div = "{OPEXPR :opno 528 :opfuncid 154 :opresulttype 23 :opretset false :opcollid 0 "
                   ":inputcollid 0 :args (" + Int4Const(1) + " " + Int4Const(0) +
                   ") :location -1}";
  CompiledQual qual(
      "{OPEXPR :opno 521 :opfuncid 147 :opresulttype 16 :opretset false :opcollid 0 "
      ":inputcollid 0 :args (" + div + " " + Int4Const(0) + ") :location -1}",
      0 /* natts */, {});
  ASSERT_TRUE(qual.Prepare());

  bool match = true;
  YbgStatus status = qual.Eval(&match);
  ASSERT_TRUE(YbgStatusIsError(status));
  ASSERT_STREQ(YbgStatusGetMessage(status), "division by zero");
  YbgStatusDestroy(status);
  YbgRowContextRestoreMemory(qual.row());
  ASSERT_EQ(YbgGetCurrentMemoryContext(), qual.memctx());
}

// A clause reads column 2, and no clause reads column 1. The test checks the values written into
// the slot, a NULL, and an error from the operator.
TEST_F(YbGateTest, CompiledQualReadsColumn) {
  CompiledQual qual(PlusGreaterThanZero(kInt4Var2, Int4Const(1)), 2 /* natts */, {0, 23});
  ASSERT_TRUE(qual.Prepare());
  auto* values = YbgRowContextValues(qual.row());
  auto* nulls = YbgRowContextNulls(qual.row());

  struct Case {
    int64_t value;
    bool is_null;
    bool match;
  };
  for (const auto& c : {Case{5, false, true}, Case{-1, false, false}, Case{-7, false, false},
                        Case{0, true, false}}) {
    values[1] = static_cast<uint64_t>(c.value);
    nulls[1] = c.is_null;
    bool match = !c.match;
    YbgStatus status = qual.Eval(&match);
    ASSERT_FALSE(YbgStatusIsError(status)) << YbgStatusGetMessage(status);
    ASSERT_EQ(match, c.match) << "value " << c.value << ", null " << c.is_null;
  }

  // int4pl raises an error on overflow, as Postgres does.
  values[1] = std::numeric_limits<int32_t>::max();
  nulls[1] = false;
  bool match = true;
  YbgStatus status = qual.Eval(&match);
  ASSERT_TRUE(YbgStatusIsError(status));
  ASSERT_STREQ(YbgStatusGetMessage(status), "integer out of range");
  YbgStatusDestroy(status);
  YbgRowContextRestoreMemory(qual.row());
  ASSERT_EQ(YbgGetCurrentMemoryContext(), qual.memctx());
}

// DocDB threads compile at the same time. YbgInit has run the interpreter's one-time setup
// before any of them compiles.
TEST_F(YbGateTest, CompiledQualManyThreads) {
  constexpr int kThreads = 8;
  constexpr int kRows = 1000;
  std::atomic<int> failures{0};
  yb::TestThreadHolder threads;
  for (int t = 0; t < kThreads; ++t) {
    threads.AddThreadFunctor([&failures] {
      CompiledQual qual(PlusGreaterThanZero(kInt4Var2, Int4Const(1)), 2 /* natts */, {0, 23});
      if (!qual.Prepare()) {
        ++failures;
        return;
      }
      auto* values = YbgRowContextValues(qual.row());
      auto* nulls = YbgRowContextNulls(qual.row());
      for (int i = 0; i < kRows; ++i) {
        values[1] = static_cast<uint64_t>(i - kRows / 2);
        nulls[1] = false;
        bool match = false;
        YbgStatus status = qual.Eval(&match);
        if (YbgStatusIsError(status) || match != (i - kRows / 2 + 1 > 0)) {
          ++failures;
        }
      }
    });
  }
  threads.JoinAll();
  ASSERT_EQ(failures, 0);
}

// The interpreter evaluates every argument of a strict function before it checks for NULL, as
// Postgres does without pushdown. The tree walk stops at the first NULL argument. So for
// a + 10 / b, with a NULL and b zero, the tree walk drops the row. The compiled clause raises the
// division error.
TEST_F(YbGateTest, CompiledQualEvaluatesEveryArgument) {
  CompiledQual qual(
      PlusGreaterThanZero(kInt4Var1, Divide(Int4Const(10), kInt4Var2)), 2 /* natts */, {23, 23});
  ASSERT_TRUE(qual.Prepare());
  auto* values = YbgRowContextValues(qual.row());
  auto* nulls = YbgRowContextNulls(qual.row());
  values[0] = 0;
  nulls[0] = true;
  values[1] = 0;
  nulls[1] = false;
  bool match = true;
  YbgStatus status = qual.Eval(&match);
  ASSERT_TRUE(YbgStatusIsError(status));
  ASSERT_STREQ(YbgStatusGetMessage(status), "division by zero");
  YbgStatusDestroy(status);
  YbgRowContextRestoreMemory(qual.row());
}

// Only clauses whose column references are to the scan row compile. A reference to the outer row
// of a join (varno -2) would read state that a DocDB thread does not have.
TEST_F(YbGateTest, CompiledQualRejectsOuterRowReference) {
  YbgMemoryContext memctx = nullptr;
  ASSERT_FALSE(YbgStatusIsError(YbgCreateMemoryContext(nullptr, "test", &memctx)));
  YbgMemoryContext old_ctx = YbgSetCurrentMemoryContext(memctx);
  std::string outer_var(kInt4Var2);
  outer_var.replace(outer_var.find(":varno 1 "), std::strlen(":varno 1 "), ":varno -2 ");
  const std::vector<std::pair<std::string, bool>> cases = {{kInt4Var2, true}, {outer_var, false}};
  for (const auto& [var, expected] : cases) {
    std::string expr_str = PlusGreaterThanZero(var, Int4Const(1));
    YbgPreparedExpr expr = nullptr;
    ASSERT_FALSE(YbgStatusIsError(YbgPrepareExpr(expr_str.data(), &expr, YbgGetPgVersion())));
    bool compilable = !expected;
    ASSERT_FALSE(YbgStatusIsError(YbgExprIsCompilable(expr, &compilable)));
    ASSERT_EQ(compilable, expected) << var;
  }
  ASSERT_FALSE(YbgStatusIsError(YbgDeleteMemoryContext()));
  YbgSetCurrentMemoryContext(old_ctx);
}

// An array operator evaluates its scalar side before the array, as Postgres does without pushdown.
// The tree walk checks the array first, and returns NULL for a NULL array without evaluating the
// scalar. So for 10 / b = ANY (NULL), with b zero, it drops the row.
TEST_F(YbGateTest, CompiledQualEvaluatesArrayOperatorScalar) {
  // = ANY with int4eq (65), against a NULL int4[] (1007).
  const std::string null_array =
      "{CONST :consttype 1007 :consttypmod -1 :constcollid 0 :constlen -1 :constbyval false "
      ":constisnull true :location -1 :constvalue <>}";
  CompiledQual qual(
      "{SCALARARRAYOPEXPR :opno 96 :opfuncid 65 :hashfuncid 0 :negfuncid 0 :useOr true "
      ":inputcollid 0 :args (" + Divide(Int4Const(10), kInt4Var2) + " " + null_array +
      ") :location -1}",
      2 /* natts */, {0, 23});
  ASSERT_TRUE(qual.Prepare());
  auto* values = YbgRowContextValues(qual.row());
  auto* nulls = YbgRowContextNulls(qual.row());
  values[1] = 0;
  nulls[1] = false;
  bool match = true;
  YbgStatus status = qual.Eval(&match);
  ASSERT_TRUE(YbgStatusIsError(status));
  ASSERT_STREQ(YbgStatusGetMessage(status), "division by zero");
  YbgStatusDestroy(status);
  YbgRowContextRestoreMemory(qual.row());
}

// An IN list of 9 or more values comes with a hash function. The compiled path hashes the list
// once, and the tree walk scans it for every row. NOT IN hashes with the negated operator.
TEST_F(YbGateTest, CompiledQualHashedInList) {
  const std::string list = Int4ArrayConst({1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
  // i IN (1, ..., 10), using = with int4eq (65), hashed with hashint4 (450).
  const std::string in_list =
      "{SCALARARRAYOPEXPR :opno 96 :opfuncid 65 :hashfuncid 450 :negfuncid 0 :useOr true "
      ":inputcollid 0 :args (" + std::string(kInt4Var2) + " " + list + ") :location -1}";
  // i NOT IN (1, ..., 10), using <> with int4ne (144), hashed with hashint4 and int4eq.
  const std::string not_in_list =
      "{SCALARARRAYOPEXPR :opno 518 :opfuncid 144 :hashfuncid 450 :negfuncid 65 :useOr false "
      ":inputcollid 0 :args (" + std::string(kInt4Var2) + " " + list + ") :location -1}";
  struct Case {
    int64_t value;
    bool is_null;
    bool in;
  };
  const std::vector<Case> cases = {{5, false, true}, {50, false, false}, {-3, false, false},
                                   {10, false, true}, {0, true, false}};
  for (const auto& [expr, negated] : {std::pair{in_list, false}, std::pair{not_in_list, true}}) {
    CompiledQual qual(expr, 2 /* natts */, {0, 23});
    ASSERT_TRUE(qual.Prepare());
    auto* values = YbgRowContextValues(qual.row());
    auto* nulls = YbgRowContextNulls(qual.row());
    for (const auto& c : cases) {
      values[1] = static_cast<uint64_t>(c.value);
      nulls[1] = c.is_null;
      bool match = false;
      YbgStatus status = qual.Eval(&match);
      ASSERT_FALSE(YbgStatusIsError(status)) << YbgStatusGetMessage(status);
      // With a NULL value, both IN and NOT IN give NULL, which does not match.
      const bool expected = !c.is_null && (negated ? !c.in : c.in);
      ASSERT_EQ(match, expected) << "value " << c.value << ", null " << c.is_null
                                 << (negated ? ", NOT IN" : ", IN");
    }
  }
}

// Calling a hash function that is not built in needs the catalog. So the tree walk evaluates such
// a list.
TEST_F(YbGateTest, CompiledQualRejectsUserHashFunction) {
  YbgMemoryContext memctx = nullptr;
  ASSERT_FALSE(YbgStatusIsError(YbgCreateMemoryContext(nullptr, "test", &memctx)));
  YbgMemoryContext old_ctx = YbgSetCurrentMemoryContext(memctx);
  std::string expr_str =
      "{SCALARARRAYOPEXPR :opno 96 :opfuncid 65 :hashfuncid 16384 :negfuncid 0 :useOr true "
      ":inputcollid 0 :args (" + std::string(kInt4Var2) + " " +
      Int4ArrayConst({1, 2, 3, 4, 5, 6, 7, 8, 9, 10}) + ") :location -1}";
  YbgPreparedExpr expr = nullptr;
  ASSERT_FALSE(YbgStatusIsError(YbgPrepareExpr(expr_str.data(), &expr, YbgGetPgVersion())));
  bool compilable = true;
  ASSERT_FALSE(YbgStatusIsError(YbgExprIsCompilable(expr, &compilable)));
  ASSERT_FALSE(compilable);
  ASSERT_FALSE(YbgStatusIsError(YbgDeleteMemoryContext()));
  YbgSetCurrentMemoryContext(old_ctx);
}
