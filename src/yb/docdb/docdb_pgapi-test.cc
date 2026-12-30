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
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "yb/util/logging.h"
#include <gtest/gtest.h>

#include "ybgate/ybgate_api.h"
#include "ybgate/ybgate_status.h"
#include "ybgate/ybgate_api-test.h"
#include "yb/util/countdown_latch.h"
#include "yb/util/test_thread_holder.h"
#include "yb/util/test_util.h"
#include "yb/util/yb_pg_errcodes.h"

class YbGateTest : public testing::Test {
 protected:
  static void SetUpTestSuite() {
    google::InitGoogleLogging("");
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

// A by-value constant's datum, as the serialized form lists its bytes, little-endian.
std::string DatumBytes(int64_t datum) {
  std::string bytes;
  const auto bits = static_cast<uint64_t>(datum);
  for (int i = 0; i < 8; ++i) {
    bytes += std::to_string((bits >> (8 * i)) & 0xff) + " ";
  }
  return bytes;
}

// An int4 constant. Int32GetDatum sign-extends the value.
std::string Int4Const(int32_t value) {
  return "{CONST :consttype 23 :consttypmod -1 :constcollid 0 :constlen 4 :constbyval true "
         ":constisnull false :location -1 :constvalue 4 [ " + DatumBytes(value) + "]}";
}

// A reference to column attno of type int4, as Postgres serializes it. varno -2 is the outer row
// of a join.
std::string Int4Var(int attno, int varno = 1) {
  return "{VAR :varno " + std::to_string(varno) + " :varattno " + std::to_string(attno) +
         " :vartype 23 :vartypmod -1 :varcollid 0 :varnullingrels (b) :varlevelsup 0 "
         ":varreturningtype 0 :varnosyn 1 :varattnosyn " + std::to_string(attno) +
         " :location -1}";
}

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

// A memory context of its own, current while the object exists.
class TestMemoryContext {
 public:
  TestMemoryContext() {
    CHECK(!YbgStatusIsError(YbgCreateMemoryContext(nullptr, "test", &memctx_)));
    old_ctx_ = YbgSetCurrentMemoryContext(memctx_);
  }

  ~TestMemoryContext() {
    YbgSetCurrentMemoryContext(memctx_);
    CHECK(!YbgStatusIsError(YbgDeleteMemoryContext()));
    YbgSetCurrentMemoryContext(old_ctx_);
  }

 private:
  YbgMemoryContext memctx_ = nullptr;
  YbgMemoryContext old_ctx_ = nullptr;
};

// WHERE clauses compiled for rows whose attribute i + 1 has type typids[i], in a memory context of
// their own.
class CompiledQual {
 public:
  CompiledQual(std::vector<std::string> clauses, std::vector<uint32_t> typids)
      : clauses_(std::move(clauses)), typids_(std::move(typids)) {}

  // Prepares and compiles the clauses. Returns the status of the first step that fails.
  YbgStatus Compile() {
    std::vector<YbgPreparedExpr> exprs;
    for (auto& clause : clauses_) {
      YbgPreparedExpr expr = nullptr;
      YbgStatus status = YbgPrepareExpr(clause.data(), &expr, YbgGetPgVersion());
      if (YbgStatusIsError(status)) {
        return status;
      }
      YbgStatusDestroy(status);
      exprs.push_back(expr);
    }
    return YbgCompileQual(
        exprs.data(), static_cast<int>(exprs.size()), static_cast<int32_t>(typids_.size()),
        typids_.data(), &qual_, &values_, &nulls_, &row_memory_);
  }

  // Compiles the clauses. Fails with the Postgres message if a step fails, and also if the
  // compiled path does not take a clause.
  testing::AssertionResult Prepare() {
    YbgStatus status = Compile();
    if (YbgStatusIsError(status)) {
      auto failure = testing::AssertionFailure() << YbgStatusGetMessage(status);
      YbgStatusDestroy(status);
      return failure;
    }
    YbgStatusDestroy(status);
    if (!compiled()) {
      return testing::AssertionFailure() << "The compiled path does not take a clause";
    }
    return testing::AssertionSuccess();
  }

  // Evaluates the clauses with the row memory current, as DocDB does.
  YbgStatus Eval(bool* match) {
    YbgMemoryContext old_ctx = YbgSetCurrentMemoryContext(row_memory_);
    YbgStatus status = YbgEvalCompiledQual(qual_, match);
    YbgSetCurrentMemoryContext(old_ctx);
    return status;
  }

  bool compiled() const { return qual_ != nullptr; }
  uint64_t* values() const { return values_; }
  bool* nulls() const { return nulls_; }

 private:
  TestMemoryContext memctx_;
  std::vector<std::string> clauses_;
  std::vector<uint32_t> typids_;
  YbgCompiledQual qual_ = nullptr;
  uint64_t* values_ = nullptr;
  bool* nulls_ = nullptr;
  YbgMemoryContext row_memory_ = nullptr;
};

// Checks that the status is the error with the message, and destroys it.
void ExpectError(YbgStatus status, const char* message) {
  ASSERT_TRUE(YbgStatusIsError(status));
  EXPECT_STREQ(YbgStatusGetMessage(status), message);
  YbgStatusDestroy(status);
}

// A varlena with a 4-byte header, which holds the total length shifted left by 2, then the data.
std::string Varlena(const std::string& data) {
  const auto header = static_cast<uint32_t>((4 + data.size()) << 2);
  std::string bytes(4, '\0');
  memcpy(bytes.data(), &header, sizeof(header));
  return bytes + data;
}

// The same varlena in memory that is aligned as Postgres expects.
std::vector<uint64_t> AlignedVarlena(const std::string& data) {
  const std::string bytes = Varlena(data);
  std::vector<uint64_t> words((bytes.size() + 7) / 8);
  memcpy(words.data(), bytes.data(), bytes.size());
  return words;
}

// A text constant with the C collation (950).
std::string TextConst(const std::string& value) {
  const std::string bytes = Varlena(value);
  std::string list;
  for (unsigned char c : bytes) {
    list += std::to_string(c) + " ";
  }
  return "{CONST :consttype 25 :consttypmod -1 :constcollid 950 :constlen -1 :constbyval false "
         ":constisnull false :location -1 :constvalue " + std::to_string(bytes.size()) + " [ " +
         list + "]}";
}

// A reference to column attno of a type and collation.
std::string TypedVar(int attno, int typid, int collid) {
  return "{VAR :varno 1 :varattno " + std::to_string(attno) + " :vartype " +
         std::to_string(typid) + " :vartypmod -1 :varcollid " + std::to_string(collid) +
         " :varnullingrels (b) :varlevelsup 0 :varreturningtype 0 :varnosyn 1 :varattnosyn " +
         std::to_string(attno) + " :location -1}";
}

// An operator with two arguments.
std::string Op(int opno, int funcid, int resulttype, int inputcollid, const std::string& left,
               const std::string& right) {
  return "{OPEXPR :opno " + std::to_string(opno) + " :opfuncid " + std::to_string(funcid) +
         " :opresulttype " + std::to_string(resulttype) + " :opretset false :opcollid 0 "
         ":inputcollid " + std::to_string(inputcollid) + " :args (" + left + " " + right +
         ") :location -1}";
}

std::string Int4Gt(const std::string& l, const std::string& r) { return Op(521, 147, 16, 0, l, r); }
std::string Int4Lt(const std::string& l, const std::string& r) { return Op(97, 66, 16, 0, l, r); }
std::string Int4Plus(const std::string& l, const std::string& r) {
  return Op(551, 177, 23, 0, l, r);
}
std::string Int4Minus(const std::string& l, const std::string& r) {
  return Op(555, 181, 23, 0, l, r);
}
// text = text with texteq (67) and the C collation.
std::string TextEq(const std::string& l, const std::string& r) {
  return Op(98, 67, 16, 950, l, r);
}

// A function call with one argument that returns int4.
std::string Int4Func(int funcid, int inputcollid, const std::string& arg) {
  return "{FUNCEXPR :funcid " + std::to_string(funcid) + " :funcresulttype 23 :funcretset false "
         ":funcvariadic false :funcformat 0 :funccollid 0 :inputcollid " +
         std::to_string(inputcollid) + " :args (" + arg + ") :location -1}";
}

// AND, OR or NOT.
std::string Bool(const std::string& op, const std::vector<std::string>& args) {
  std::string list;
  for (const auto& arg : args) {
    list += arg + " ";
  }
  return "{BOOLEXPR :boolop " + op + " :args (" + list + ") :location -1}";
}

// CASE WHEN cond THEN then ELSE otherwise END, of type int4.
std::string Int4Case(const std::string& cond, const std::string& then,
                     const std::string& otherwise) {
  return "{CASEEXPR :casetype 23 :casecollid 0 :arg <> :args ({CASEWHEN :expr " + cond +
         " :result " + then + " :location -1}) :defresult " + otherwise + " :location -1}";
}

// arg IS NULL, or arg IS NOT NULL.
std::string NullTest(const std::string& arg, bool is_null) {
  return "{NULLTEST :arg " + arg + " :nulltesttype " + (is_null ? "0" : "1") +
         " :argisrow false :location -1}";
}

// A cast that needs no conversion, such as varchar to text.
std::string Relabel(const std::string& arg, int resulttype, int resultcollid) {
  return "{RELABELTYPE :arg " + arg + " :resulttype " + std::to_string(resulttype) +
         " :resulttypmod -1 :resultcollid " + std::to_string(resultcollid) +
         " :relabelformat 2 :location -1}";
}

// arg IN (values), or arg NOT IN (values). A hashed list names hashint4 (450), and NOT IN also
// names int4eq (65) as the negated function.
std::string Int4InList(const std::string& arg, const std::vector<int32_t>& values, bool hashed,
                       bool negated) {
  return std::string("{SCALARARRAYOPEXPR :opno ") +
         (negated ? "518 :opfuncid 144" : "96 :opfuncid 65") +
         " :hashfuncid " + (hashed ? "450" : "0") + " :negfuncid " +
         (hashed && negated ? "65" : "0") + " :useOr " + (negated ? "false" : "true") +
         " :inputcollid 0 :args (" + arg + " " + Int4ArrayConst(values) + ") :location -1}";
}

} // namespace

// A clause reads column 2, and no clause reads column 1. The test checks the values written into
// the slot, a NULL, and an error from the operator.
TEST_F(YbGateTest, CompiledQualReadsColumn) {
  CompiledQual qual({PlusGreaterThanZero(Int4Var(2), Int4Const(1))}, {0, 23});
  ASSERT_TRUE(qual.Prepare());

  struct Case {
    int64_t value;
    bool is_null;
    bool match;
  };
  for (const auto& c : {Case{5, false, true}, Case{-1, false, false}, Case{-7, false, false},
                        Case{0, true, false}}) {
    qual.values()[1] = static_cast<uint64_t>(c.value);
    qual.nulls()[1] = c.is_null;
    bool match = !c.match;
    YbgStatus status = qual.Eval(&match);
    ASSERT_FALSE(YbgStatusIsError(status)) << YbgStatusGetMessage(status);
    ASSERT_EQ(match, c.match) << "value " << c.value << ", null " << c.is_null;
  }

  // int4pl raises an error on overflow, as Postgres does.
  qual.values()[1] = std::numeric_limits<int32_t>::max();
  qual.nulls()[1] = false;
  bool match = true;
  ExpectError(qual.Eval(&match), "integer out of range");
}

// Postgres evaluates the clauses in order and stops at the first one that is not true. So the
// second clause, which divides by b, raises an error only when the first one is true.
TEST_F(YbGateTest, CompiledQualEvaluatesClausesInOrder) {
  CompiledQual qual(
      {PlusGreaterThanZero(Int4Var(1), Int4Const(0)),
       PlusGreaterThanZero(Divide(Int4Const(10), Int4Var(2)), Int4Const(0))},
      {23, 23});
  ASSERT_TRUE(qual.Prepare());
  auto set_row = [&qual](std::optional<int32_t> a, int32_t b) {
    qual.values()[0] = static_cast<uint64_t>(a.value_or(0));
    qual.nulls()[0] = !a;
    qual.values()[1] = static_cast<uint64_t>(b);
    qual.nulls()[1] = false;
  };

  struct Case {
    std::optional<int32_t> a;
    int32_t b;
    bool match;
  };
  for (const auto& c : {Case{1, 5, true}, Case{-1, 0, false}, Case{std::nullopt, 0, false}}) {
    set_row(c.a, c.b);
    bool match = !c.match;
    YbgStatus status = qual.Eval(&match);
    ASSERT_FALSE(YbgStatusIsError(status)) << YbgStatusGetMessage(status);
    ASSERT_EQ(match, c.match) << "a " << c.a.value_or(-999) << ", b " << c.b;
  }

  set_row(1, 0);
  bool match = true;
  ExpectError(qual.Eval(&match), "division by zero");
}

// DocDB threads compile and evaluate at the same time. The threads start together, so when this
// test runs alone they also race on the first compile in the process. Each thread runs several
// requests. A request compiles one qual for each clause below, evaluates them all on the same
// rows, and then fails with a division by zero. The clauses cover every node type that
// YbNotCompilableWalker accepts. Add a clause here when it accepts a new node type, and run this
// test with TSAN.
TEST_F(YbGateTest, CompiledQualManyThreads) {
  YbgStatus init_status = YbgInit(nullptr);
  ASSERT_FALSE(YbgStatusIsError(init_status)) << YbgStatusGetMessage(init_status);
  YbgStatusDestroy(init_status);

  // Column 1 is text, column 2 is int4, and column 3 is varchar. Columns 1 and 3 hold the same
  // value, with the C collation.
  const std::vector<uint32_t> typids = {25, 23, 1043};
  const std::string t = TypedVar(1, 25, 950);
  const std::string v = Int4Var(2);
  const std::string vc = TypedVar(3, 1043, 950);
  struct Row {
    std::optional<int32_t> v;
    std::optional<std::string> t;
  };
  struct Clause {
    std::string expr;
    std::function<bool(const Row&)> match;
  };
  const std::vector<int32_t> one_to_ten = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
  const std::vector<Clause> clauses = {
      {Int4Gt(Int4Plus(v, Int4Const(1)), Int4Const(0)),
       [](const Row& r) { return r.v && *r.v + 1 > 0; }},
      // abs(v) > 5, with abs(int4) (1397).
      {Int4Gt(Int4Func(1397, 0, v), Int4Const(5)),
       [](const Row& r) { return r.v && std::abs(*r.v) > 5; }},
      {TextEq(t, TextConst("abc")), [](const Row& r) { return r.t && *r.t == "abc"; }},
      // length(t) > 3, with length(text) (1317).
      {Int4Gt(Int4Func(1317, 950, t), Int4Const(3)),
       [](const Row& r) { return r.t && r.t->size() > 3; }},
      {TextEq(Relabel(vc, 25, 950), TextConst("abc")),
       [](const Row& r) { return r.t && *r.t == "abc"; }},
      {Int4Gt(Int4Case(Int4Gt(v, Int4Const(0)), v, Int4Minus(Int4Const(0), v)), Int4Const(5)),
       [](const Row& r) { return r.v && std::abs(*r.v) > 5; }},
      {NullTest(v, true), [](const Row& r) { return !r.v; }},
      // t IS NOT NULL AND (v < 0 OR NOT v > 10).
      {Bool("and", {NullTest(t, false),
                    Bool("or", {Int4Lt(v, Int4Const(0)),
                                Bool("not", {Int4Gt(v, Int4Const(10))})})}),
       [](const Row& r) { return r.t && r.v && *r.v <= 10; }},
      {Int4InList(v, one_to_ten, true, false),
       [](const Row& r) { return r.v && *r.v >= 1 && *r.v <= 10; }},
      {Int4InList(v, one_to_ten, true, true),
       [](const Row& r) { return r.v && (*r.v < 1 || *r.v > 10); }},
      {Int4InList(v, {1, 2, 3}, false, false),
       [](const Row& r) { return r.v && *r.v >= 1 && *r.v <= 3; }},
  };
  const std::vector<std::string> texts = {"abc", "abd", "", "abcd", "xyzzy"};

  constexpr int kThreads = 8;
  constexpr int kRequests = 10;
  constexpr int kRows = 100;
  std::atomic<int> failures{0};
  // Rows on which each clause is true, to check that every clause is both true and false on some
  // rows.
  std::vector<std::atomic<int>> matches(clauses.size());
  std::atomic<int> divisions{0};
  std::mutex mutex;
  std::string first_failure;
  auto fail = [&](const std::string& message) {
    if (failures++ == 0) {
      std::lock_guard lock(mutex);
      first_failure = message;
    }
  };
  yb::CountDownLatch start(kThreads);
  yb::TestThreadHolder threads;
  for (int thread = 0; thread < kThreads; ++thread) {
    threads.AddThreadFunctor([&, thread] {
      start.CountDown();
      start.Wait();
      for (int request = 0; request < kRequests; ++request) {
        std::vector<std::unique_ptr<CompiledQual>> quals;
        for (const auto& clause : clauses) {
          quals.push_back(std::make_unique<CompiledQual>(std::vector{clause.expr}, typids));
          auto prepared = quals.back()->Prepare();
          if (!prepared) {
            fail(clause.expr + ": " + prepared.message());
            return;
          }
        }
        auto set_row = [](CompiledQual& qual, const Row& row, const std::vector<uint64_t>& text) {
          qual.values()[0] = reinterpret_cast<uint64_t>(text.data());
          qual.nulls()[0] = !row.t;
          qual.values()[1] = static_cast<uint64_t>(row.v.value_or(0));
          qual.nulls()[1] = !row.v;
          qual.values()[2] = reinterpret_cast<uint64_t>(text.data());
          qual.nulls()[2] = !row.t;
        };
        for (int i = 0; i < kRows; ++i) {
          const int n = thread * 1000 + request * kRows + i;
          Row row;
          if (n % 11 != 0) {
            row.v = n % 31 - 15;
          }
          if (n % 13 != 0) {
            row.t = texts[n % texts.size()];
          }
          const auto text = AlignedVarlena(row.t.value_or(""));
          for (size_t c = 0; c < clauses.size(); ++c) {
            set_row(*quals[c], row, text);
            bool match = false;
            YbgStatus status = quals[c]->Eval(&match);
            if (YbgStatusIsError(status)) {
              fail(clauses[c].expr + ": " + YbgStatusGetMessage(status));
            } else if (match != clauses[c].match(row)) {
              fail(clauses[c].expr + ": wrong result for row " + std::to_string(n));
            } else if (match) {
              ++matches[c];
            }
            YbgStatusDestroy(status);
          }
        }

        CompiledQual divide({Int4Gt(Divide(Int4Const(100), v), Int4Const(0))}, typids);
        auto prepared = divide.Prepare();
        if (!prepared) {
          fail(std::string("division: ") + prepared.message());
          return;
        }
        const auto text = AlignedVarlena("");
        set_row(divide, Row{0, std::nullopt}, text);
        bool match = true;
        YbgStatus status = divide.Eval(&match);
        if (!YbgStatusIsError(status) ||
            strcmp(YbgStatusGetMessage(status), "division by zero") != 0) {
          fail("division: no division by zero error");
        } else {
          ++divisions;
        }
        YbgStatusDestroy(status);
      }
    });
  }
  threads.JoinAll();
  ASSERT_EQ(failures, 0) << first_failure;
  ASSERT_EQ(divisions, kThreads * kRequests);
  for (size_t c = 0; c < clauses.size(); ++c) {
    EXPECT_GT(matches[c], 0) << clauses[c].expr;
    EXPECT_LT(matches[c], kThreads * kRequests * kRows) << clauses[c].expr;
  }
}

// The interpreter evaluates every argument of a strict function before it checks for NULL, as
// Postgres does without pushdown. The tree walk stops at the first NULL argument. So for
// a + 10 / b, with a NULL and b zero, the tree walk drops the row. The compiled clause raises the
// division error.
TEST_F(YbGateTest, CompiledQualEvaluatesEveryArgument) {
  CompiledQual qual(
      {PlusGreaterThanZero(Int4Var(1), Divide(Int4Const(10), Int4Var(2)))}, {23, 23});
  ASSERT_TRUE(qual.Prepare());
  qual.values()[0] = 0;
  qual.nulls()[0] = true;
  qual.values()[1] = 0;
  qual.nulls()[1] = false;
  bool match = true;
  ExpectError(qual.Eval(&match), "division by zero");
}

// Only clauses whose column references are to the scan row compile. A reference to the outer row
// of a join (varno -2) would read state that a DocDB thread does not have.
TEST_F(YbGateTest, CompiledQualRejectsOuterRowReference) {
  for (const auto& [varno, expected] : {std::pair{1, true}, std::pair{-2, false}}) {
    CompiledQual qual({PlusGreaterThanZero(Int4Var(2, varno), Int4Const(1))}, {0, 23});
    YbgStatus status = qual.Compile();
    ASSERT_FALSE(YbgStatusIsError(status)) << YbgStatusGetMessage(status);
    YbgStatusDestroy(status);
    ASSERT_EQ(qual.compiled(), expected) << "varno " << varno;
  }
}

// A clause on an index expression can read an index column that the request does not list
// (#22241). The compiled path reports it, because the tree walk cannot read the column either.
TEST_F(YbGateTest, CompiledQualRejectsUnlistedColumn) {
  // The column is past the row, has no type, or has another type.
  for (const auto& typids : {std::vector<uint32_t>{23}, std::vector<uint32_t>{23, 0},
                             std::vector<uint32_t>{23, 25}}) {
    CompiledQual qual({PlusGreaterThanZero(Int4Var(2), Int4Const(1))}, typids);
    YbgStatus status = qual.Compile();
    ASSERT_TRUE(YbgStatusIsError(status));
    // The status keeps the message template and its arguments apart.
    EXPECT_STREQ(YbgStatusGetMessage(status),
                 "pushed-down expression reads column %d, which the request does not provide");
    int32_t nargs = 0;
    const char** args = YbgStatusGetMessageArgs(status, &nargs);
    ASSERT_EQ(nargs, 1);
    EXPECT_STREQ(args[0], "2");
    YbgStatusDestroy(status);
  }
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
      {"{SCALARARRAYOPEXPR :opno 96 :opfuncid 65 :hashfuncid 0 :negfuncid 0 :useOr true "
       ":inputcollid 0 :args (" + Divide(Int4Const(10), Int4Var(2)) + " " + null_array +
       ") :location -1}"},
      {0, 23});
  ASSERT_TRUE(qual.Prepare());
  qual.values()[1] = 0;
  qual.nulls()[1] = false;
  bool match = true;
  ExpectError(qual.Eval(&match), "division by zero");
}

// An IN list of 9 or more values comes with a hash function. The compiled path hashes the list
// once, and the tree walk scans it for every row. NOT IN hashes with the negated operator.
TEST_F(YbGateTest, CompiledQualHashedInList) {
  const std::string list = Int4ArrayConst({1, 2, 3, 4, 5, 6, 7, 8, 9, 10});
  // i IN (1, ..., 10), using = with int4eq (65), hashed with hashint4 (450).
  const std::string in_list =
      "{SCALARARRAYOPEXPR :opno 96 :opfuncid 65 :hashfuncid 450 :negfuncid 0 :useOr true "
      ":inputcollid 0 :args (" + Int4Var(2) + " " + list + ") :location -1}";
  // i NOT IN (1, ..., 10), using <> with int4ne (144), hashed with hashint4 and int4eq.
  const std::string not_in_list =
      "{SCALARARRAYOPEXPR :opno 518 :opfuncid 144 :hashfuncid 450 :negfuncid 65 :useOr false "
      ":inputcollid 0 :args (" + Int4Var(2) + " " + list + ") :location -1}";
  struct Case {
    int64_t value;
    bool is_null;
    bool in;
  };
  const std::vector<Case> cases = {{5, false, true}, {50, false, false}, {-3, false, false},
                                   {10, false, true}, {0, true, false}};
  for (const auto& [expr, negated] : {std::pair{in_list, false}, std::pair{not_in_list, true}}) {
    CompiledQual qual({expr}, {0, 23});
    ASSERT_TRUE(qual.Prepare());
    for (const auto& c : cases) {
      qual.values()[1] = static_cast<uint64_t>(c.value);
      qual.nulls()[1] = c.is_null;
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
  CompiledQual qual(
      {"{SCALARARRAYOPEXPR :opno 96 :opfuncid 65 :hashfuncid 16384 :negfuncid 0 :useOr true "
       ":inputcollid 0 :args (" + Int4Var(2) + " " +
       Int4ArrayConst({1, 2, 3, 4, 5, 6, 7, 8, 9, 10}) + ") :location -1}"},
      {0, 23});
  YbgStatus status = qual.Compile();
  ASSERT_FALSE(YbgStatusIsError(status)) << YbgStatusGetMessage(status);
  YbgStatusDestroy(status);
  ASSERT_FALSE(qual.compiled());
}

// The type cache needs the catalog, and its first use creates shared hash tables without a lock.
// YSQL does not push down a function that uses it today. If one ever is, DocDB threads must fail
// cleanly instead of racing on those tables. array_eq (744) looks up the element type there.
TEST_F(YbGateTest, CompiledQualTypeCacheFails) {
  // '{1,2}'::int4[] = '{1,2}'::int4[], with = (1070).
  CompiledQual qual(
      {"{OPEXPR :opno 1070 :opfuncid 744 :opresulttype 16 :opretset false :opcollid 0 "
       ":inputcollid 0 :args (" + Int4ArrayConst({1, 2}) + " " + Int4ArrayConst({1, 2}) +
       ") :location -1}"},
      {23});
  ASSERT_TRUE(qual.Prepare());
  bool match = false;
  ExpectError(qual.Eval(&match), "type cache lookup is not allowed in multithread mode");
}

// A collation other than the default, C and POSIX needs the catalog, and the collation cache has
// no lock. YSQL does not push down such a comparison today. If one ever is, DocDB threads must
// fail cleanly.
TEST_F(YbGateTest, CompiledQualCollationCacheFails) {
  CompiledQual qual({Op(98, 67, 16, 12345, TextConst("abc"), TextConst("abc"))}, {23});
  ASSERT_TRUE(qual.Prepare());
  bool match = false;
  ExpectError(qual.Eval(&match), "collation lookup is not allowed in multithread mode");
}
