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

#include "yb/docdb/doc_pg_expr.h"

#include <algorithm>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include <boost/container/small_vector.hpp>

#include "yb/common/schema.h"
#include "yb/common/pgsql_protocol.messages.h"

#include "yb/docdb/doc_pgsql_scanspec.h"
#include "yb/docdb/docdb_pgapi.h"
#include "yb/docdb/docdb_pgapi_private.h"

#include "yb/dockv/pg_row.h"
#include "yb/dockv/reader_projection.h"

#include "yb/gutil/casts.h"

#include "yb/util/debug.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/status_log.h"

#include "yb/yql/pggate/pg_value.h"

#include "ybgate/ybgate_api.h"
#include "ybgate/ybgate_cpp_util.h"

#include "catalog/pg_type_d.h"

DEFINE_RUNTIME_bool(ysql_docdb_pg_compiled_exprs, true,
    "Compile each pushed-down WHERE clause once per request with the Postgres expression "
    "interpreter, instead of walking its expression tree for every row. A request reads the flag "
    "when it evaluates its first row.");

namespace yb::docdb {
namespace {

template<class Func, class... Args>
Status YbgFuncWrapper(Func func, Args&&... args) {
  PG_RETURN_NOT_OK(func(std::forward<Args>(args)...));
  return Status::OK();
}

inline Status DeleteMemoryContext() {
  return YbgFuncWrapper(&YbgDeleteMemoryContext);
}

inline Status CreateMemoryContext(
    YbgMemoryContext parent, const char* name, YbgMemoryContext* memctx) {

  return YbgFuncWrapper(&YbgCreateMemoryContext, parent, name, memctx);
}

inline Status ResetMemoryContext() {
  return YbgFuncWrapper(&YbgResetMemoryContext);
}

class MemoryContextGuard {
 public:
  explicit MemoryContextGuard(YbgMemoryContext ctx_to_restore)
      : ctx_to_restore_(ctx_to_restore) {
  }

  ~MemoryContextGuard() {
    YbgSetCurrentMemoryContext(ctx_to_restore_);
  }

 private:
  YbgMemoryContext ctx_to_restore_;

  DISALLOW_COPY_AND_ASSIGN(MemoryContextGuard);
};

class ColumnIdxResolver {
 public:
  ColumnIdxResolver(
      std::reference_wrapper<const Schema> schema,
      std::reference_wrapper<const dockv::ReaderProjection> projection)
      : schema_(schema), projection_(projection) {}

  Result<size_t> GetColumnIdx(ColumnId id) const {
    auto result = projection_.ColumnIdxById(id);
    RSTATUS_DCHECK_NE(
      result, dockv::ReaderProjection::kNotFoundIndex, InternalError, "Invalid projection");
    return result;
  }

  Result<size_t> GetColumnIdx(int32_t attno) const {
    const auto& columns = schema_.columns();
    auto it = std::find_if(
        columns.begin(), columns.end(),
        [attno](const auto& column) { return attno == column.order(); });
    RSTATUS_DCHECK(it != columns.end(), InternalError, Format("Column not found: $0", attno));
    return GetColumnIdx(schema_.column_id(std::distance(columns.begin(), it)));
  }

 private:
  const Schema& schema_;
  const dockv::ReaderProjection& projection_;

  DISALLOW_COPY_AND_ASSIGN(ColumnIdxResolver);
};

// Deserialized Postgres expression paired with type information to convert results to DocDB format
using DocPgEvalExprData = std::pair<YbgPreparedExpr, DocPgVarRef>;

// How a stored value becomes its Postgres datum without a conversion call. PgTableRow stores 2- and
// 4-byte values zero-extended, but Int16GetDatum, Int32GetDatum, DateADTGetDatum and Float4GetDatum
// sign-extend them. Shifting the stored value left by sign_shift, then arithmetically right by the
// same amount, gives the same datum. storage is the type of the value in PgTableRow.
struct DirectDatum {
  YbcPgDataType storage;
  int sign_shift;
};

// The types are listed here, not taken from the type entity's direct_datum flag. That flag is false
// for int4, and true for xid8, whose conversion truncates. A type added here must give the same
// datum as its conversion in yb_type.c. Debug builds check this for every value.
std::optional<DirectDatum> GetDirectDatum(uint32_t type_oid) {
  switch (type_oid) {
    case BOOLOID:
      return DirectDatum{YB_YQL_DATA_TYPE_BOOL, 0};
    case INT2OID:
      return DirectDatum{YB_YQL_DATA_TYPE_INT16, 48};
    case INT4OID: [[fallthrough]];
    case DATEOID:
      return DirectDatum{YB_YQL_DATA_TYPE_INT32, 32};
    case FLOAT4OID:
      return DirectDatum{YB_YQL_DATA_TYPE_FLOAT, 32};
    case OIDOID:
      return DirectDatum{YB_YQL_DATA_TYPE_UINT32, 0};
    case INT8OID: [[fallthrough]];
    case TIMEOID: [[fallthrough]];
    case TIMESTAMPOID: [[fallthrough]];
    case TIMESTAMPTZOID:
      return DirectDatum{YB_YQL_DATA_TYPE_INT64, 0};
    case FLOAT8OID:
      return DirectDatum{YB_YQL_DATA_TYPE_DOUBLE, 0};
    default:
      return std::nullopt;
  }
}

// How FillCompiledRow writes one column of the DocDB row into the slot. A column is copied directly
// when GetDirectDatum allows it. Otherwise it is converted with PgValueToDatumHelper.
struct CompiledVar {
  size_t slot_idx;
  const DocPgVarRef* var_ref;
  bool direct;
  int sign_shift;
};

CompiledVar MakeCompiledVar(int32_t attno, const DocPgVarRef& var_ref) {
  const auto direct = GetDirectDatum(var_ref.var_type->type_oid);
  // The type entity is found by its type OID, so it has the storage type listed above.
  DCHECK(!direct || direct->storage == var_ref.var_type->yb_type);
  return CompiledVar{
      .slot_idx = static_cast<size_t>(attno - 1),
      .var_ref = &var_ref,
      .direct = direct.has_value(),
      .sign_shift = direct ? direct->sign_shift : 0,
  };
}

class TSCallExecutor {
 public:
  explicit TSCallExecutor(std::reference_wrapper<const ColumnIdxResolver> resolver)
      : resolver_(resolver) {
    // Memory context to store things that are needed for executor lifetime, like column references
    // or deserialized expressions.
    CHECK_OK(CreateMemoryContext(nullptr, "DocPg Expression Context", &mem_ctx_));
  }

  ~TSCallExecutor() {
    // If row_ctx_ was created it is deleted with mem_ctx_, as mem_ctx_ is the parent
    YbgMemoryContext old_ctx = YbgSetCurrentMemoryContext(mem_ctx_);
    CHECK_OK(DeleteMemoryContext());
    YbgSetCurrentMemoryContext(old_ctx);
  }

  template <class ColRefPB>
  Status AddColumnRef(const ColRefPB& column_ref) {
    ColumnId col_id(column_ref.column_id());
    // Column references without Postgres type info are not used for expression evaluation
    // they may still be used for something else
    if (!column_ref.has_typid()) {
      VLOG(1) << "Column reference " << col_id << " has no type information, skipping";
      return Status::OK();
    }
    VLOG(1) << "Column lookup " << col_id;
    // Prepare DocPgVarRef object and store it in the var_map_ using the attribute number as a key.
    // The DocPgVarRef object encapsulates info needed to extract DocDB from a row and convert it
    // to Postgres format.
    return DocPgAddVarRef(VERIFY_RESULT(resolver_.GetColumnIdx(col_id)),
                          column_ref.attno(),
                          column_ref.typid(),
                          column_ref.has_typmod() ? column_ref.typmod() : -1,
                          column_ref.has_collid() ? column_ref.collid() : 0,
                          &var_map_);
  }

  template <class CallPB>
  Status AddWhere(const CallPB& tscall, const std::optional<int> version) {
    where_clause_.push_back(VERIFY_RESULT(PrepareExprCall(tscall, version)));
    VLOG(1) << "A condition has been added";
    return Status::OK();
  }

  template <class CallPB>
  Status AddTarget(const CallPB& tscall, const std::optional<int> version) {
    DocPgVarRef expr_type;
    auto* prepared_expr = VERIFY_RESULT(PrepareExprCall(tscall, version, &expr_type));
    targets_.emplace_back(prepared_expr, expr_type);
    VLOG(1) << "A target expression has been added";
    return Status::OK();
  }

  Result<bool> Exec(
      const dockv::PgTableRow& row, ThreadSafeArena* arena, DocPgExprExecutor::Results* results) {
    // early exit if there are no operations to process
    if(where_clause_.empty() && targets_.empty()) {
      return true;
    }

    if (!path_decided_) {
      RETURN_NOT_OK(PrepareCompiled());
      path_decided_ = true;
    }
    if (compiled_) {
      return ExecCompiled(row);
    }

    auto mem_context_reset_required = true;
    if (!row_ctx_) {
      // The first row, prepare memory context for per row allocations
      RETURN_NOT_OK(CreateMemoryContext(mem_ctx_, "DocPg Row Context", &row_ctx_));
      mem_context_reset_required = false;
    }
    MemoryContextGuard mem_guard(YbgSetCurrentMemoryContext(row_ctx_));
    if (mem_context_reset_required) {
      // Clean up memory allocations that may be still around after previous row was processed
      RETURN_NOT_OK(ResetMemoryContext());
    }

    RETURN_NOT_OK(PreparePgRowData(row));
    if (!VERIFY_RESULT(EvalWhereExprCalls())) {
      return false;
    }
    if (results && !targets_.empty()) {
      RETURN_NOT_OK(EvalTargetExprCalls(arena, results));
    }
    return true;
  }

 private:
  template <class CallPB>
  Result<YbgPreparedExpr> PrepareExprCall(
      const CallPB& tscall,
      const std::optional<int> version,
      DocPgVarRef* expr_type = nullptr) {
    // Expressions can't be added after execution starts. The first row decides the path.
    RSTATUS_DCHECK(!path_decided_, InternalError, "Can not add expression, execution has started");
    DCHECK(!tscall.operands().empty());
    // Retrieve string representing the expression
    const auto& expr_str = AsString(tscall.operands().begin()->value().string_value());
    // Make sure expression is in the right memory context
    MemoryContextGuard mem_guard(YbgSetCurrentMemoryContext(mem_ctx_));
    // Perform deserialization and get result data type info
    YbgPreparedExpr prepared_expr = nullptr;
    RETURN_NOT_OK(DocPgPrepareExpr(expr_str, &prepared_expr, expr_type, version));
    if (tscall.operands().size() > 1) {
      // Pre-pushdown nodes e.g. v2.12 may create and send serialized PG expression when executing
      // statements like UPDATE table SET col = col + 1 WHERE pk = 1; during upgrade.
      // Those expressions have their column references bundled as operands (attno, typid, typmod)
      // triplets, one per reference.
      // That is sufficient information to execute such request. We need to discover the column id,
      // it is not super efficient, but good enough for a rare compatibility case.
      const size_t num_params = (tscall.operands().size() - 1) / 3;
      LOG(INFO) << "Found old style expression with " << num_params << " bundled parameter(s)";
      auto it = tscall.operands().begin();
      for (size_t i = 0; i < num_params; ++i) {
        const auto attno = (it++)->value().int32_value();
        const auto typid = (it++)->value().int32_value();
        const auto typmod = (it++)->value().int32_value();
        RETURN_NOT_OK(DocPgAddVarRef(VERIFY_RESULT(resolver_.GetColumnIdx(attno)),
                      attno, typid, typmod, 0 /*collid*/, &var_map_));
      }
    }
    return prepared_expr;
  }

  Status PreparePgRowData(const dockv::PgTableRow& row) {
    if (var_map_.empty()) {
      return Status::OK();
    }
    RETURN_NOT_OK(EnsureExprContext());
    // Transfer referenced row values to the expr_ctx_ container
    return DocPgPrepareExprCtx(row, var_map_, expr_ctx_);
  }

  Status EnsureExprContext() {
    if (expr_ctx_) {
      return Status::OK();
    }
    // While contents of the expression container is updated per row, the container itself
    // should persist. So make sure that mem_ctx_ is curent during the creation.
    MemoryContextGuard mem_guard(YbgSetCurrentMemoryContext(mem_ctx_));
    return DocPgCreateExprCtx(var_map_, &expr_ctx_);
  }

  // Compiles the WHERE clauses with ExecInitQual, once per request, if DocDB can. compiled_ is set
  // only then. Its state is allocated in mem_ctx_, so it is freed with the executor.
  Status PrepareCompiled() {
    // The compiled path evaluates WHERE clauses only, so a request with target expressions keeps
    // the tree walk. The slot holds only user columns, whose attribute numbers start at 1.
    if (!FLAGS_ysql_docdb_pg_compiled_exprs || !targets_.empty() ||
        (!var_map_.empty() && var_map_.begin()->first <= 0)) {
      return Status::OK();
    }

    // The slot has one attribute per attno, up to the largest attno that a clause reads.
    const int32_t natts = var_map_.empty() ? 0 : var_map_.rbegin()->first;
    std::vector<uint32_t> typids(natts, 0);
    std::vector<CompiledVar> vars;
    vars.reserve(var_map_.size());
    for (const auto& [attno, var_ref] : var_map_) {
      // YSQL pushes down only columns of types that DocDB knows. The tree walk could not convert
      // a value of another type either, so this is an error, not a reason to fall back.
      SCHECK(var_ref.var_type != nullptr, InternalError,
             Format("Column $0 has a type that DocDB does not know", attno));
      typids[attno - 1] = var_ref.var_type->type_oid;
      vars.push_back(MakeCompiledVar(attno, var_ref));
    }

    MemoryContextGuard mem_guard(YbgSetCurrentMemoryContext(mem_ctx_));
    CompiledState state;
    PG_RETURN_NOT_OK(YbgCompileQual(
        where_clause_.data(), narrow_cast<int>(where_clause_.size()), natts, typids.data(),
        &state.qual, &state.values, &state.nulls, &state.row_memory));
    // A clause with a node that the compiled path does not take keeps the tree walk.
    if (state.qual) {
      state.vars = std::move(vars);
      compiled_ = std::move(state);
    }
    return Status::OK();
  }

  Result<bool> ExecCompiled(const dockv::PgTableRow& row) {
    const auto& state = *compiled_;
    // Converted values and the evaluation use the row memory. The guard switches back also after a
    // Postgres error, which leaves the row memory current.
    MemoryContextGuard mem_guard(YbgSetCurrentMemoryContext(state.row_memory));
    RETURN_NOT_OK(FillCompiledRow(row));

    bool match = false;
    auto* status = YbgEvalCompiledQual(state.qual, &match);
    if (status && YbgStatusIsError(status)) {
      // A failed call does not reset the row memory. Free this row's values here.
      WARN_NOT_OK(ResetMemoryContext(), "Failed to reset the row memory");
    }
    PG_RETURN_NOT_OK(status);
    return match;
  }

  // Writes the columns that the clauses read into the slot. Values that are not datums themselves,
  // such as text, are converted into the row memory, which is current.
  Status FillCompiledRow(const dockv::PgTableRow& row) {
    const auto& state = *compiled_;
    auto* values = state.values;
    auto* nulls = state.nulls;
    for (const auto& var : state.vars) {
      const auto col_idx = var.var_ref->var_col_idx;
      auto& value = values[var.slot_idx];
      nulls[var.slot_idx] = row.IsNull(col_idx);
      if (nulls[var.slot_idx]) {
        value = 0;
      } else if (var.direct) {
        const uint64_t stored = row.GetPrimitiveDatum(col_idx);
        value = static_cast<uint64_t>(
            static_cast<int64_t>(stored << var.sign_shift) >> var.sign_shift);
        if constexpr (kIsDebug) {
          // The direct copy must give the same datum as the conversion.
          uint64_t converted = 0;
          PG_RETURN_NOT_OK(PgValueToDatumHelper(
              var.var_ref->var_type, var.var_ref->var_type_attrs, *row.GetValueByIndex(col_idx),
              &converted));
          DCHECK_EQ(value, converted);
        }
      } else {
        PG_RETURN_NOT_OK(PgValueToDatumHelper(
            var.var_ref->var_type, var.var_ref->var_type_attrs, *row.GetValueByIndex(col_idx),
            &value));
      }
    }
    return Status::OK();
  }

  Result<bool> EvalWhereExprCalls() {
    for (const auto& expr : where_clause_) {
      auto [datum, is_null] = VERIFY_RESULT(DocPgEvalExpr(expr, expr_ctx_));
      // Stop iteration if expression does not yield true
      if (is_null || !datum) {
        return false;
      }
    }
    return true;
  }

  Status EvalTargetExprCalls(ThreadSafeArena* arena, DocPgExprExecutor::Results* results) {
    results->reserve(targets_.size());
    for (const auto& target : targets_) {
      auto [datum, is_null] = VERIFY_RESULT(DocPgEvalExpr(target.first, expr_ctx_));
      // Convert Postgres result to DocDB
      RETURN_NOT_OK(pggate::PgValueToPB(
          target.second.var_type, datum, is_null,
          &results->emplace_back(arena).Writer().NewValue()));
    }
    return Status::OK();
  }

  const ColumnIdxResolver& resolver_;

  // Memory context for permanent allocations. Exists for executor's lifetime.
  YbgMemoryContext mem_ctx_ = nullptr;
  // Memory context for per row allocations. Reset with every new row.
  YbgMemoryContext row_ctx_ = nullptr;
  // Container for Postgres-format data retrieved from the DocDB row.
  // Provides fast access to is_nulls and datums by index(attribute number).
  YbgExprContext expr_ctx_ = nullptr;
  // Where clause expressions
  boost::container::small_vector<YbgPreparedExpr, 8> where_clause_;
  // Target expressions with their type info
  boost::container::small_vector<DocPgEvalExprData, 8> targets_;
  // Storage for column references.
  // Key is the attribute number, value is basically DocDB column id and type info.
  std::map<int, const DocPgVarRef> var_map_;

  // State of the compiled path. PrepareCompiled sets it on the first row.
  struct CompiledState {
    YbgCompiledQual qual = nullptr;
    // The slot's arrays and the row memory never move. So they are looked up once, not per row.
    uint64_t* values = nullptr;
    bool* nulls = nullptr;
    YbgMemoryContext row_memory = nullptr;
    std::vector<CompiledVar> vars;
  };
  // Whether the first row has chosen between the compiled path and the tree walk.
  bool path_decided_ = false;
  std::optional<CompiledState> compiled_;

  DISALLOW_COPY_AND_ASSIGN(TSCallExecutor);
};

class ConditionFilter {
 public:
  void Add(const PgsqlConditionPB& condition) {
    conditions_.emplace_back(&condition);
  }

  void Add(const LWPgsqlConditionPB& condition) {
    conditions_.emplace_back(&condition);
  }

  Result<bool> IsMatch(const dockv::PgTableRow& row) {
    for (const auto& condition : conditions_) {
      if (!VERIFY_RESULT(executor_.EvalCondition(condition, row))) {
        return false;
      }
    }
    return true;
  }

 private:
  qlexpr::QLExprExecutor executor_;
  boost::container::small_vector<PgsqlConditionPBPtr, 8> conditions_;
};

} // namespace

class DocPgExprExecutor::State {
 public:
  State(
      std::reference_wrapper<const Schema> schema,
      std::reference_wrapper<const dockv::ReaderProjection> projection)
      : resolver_(schema, projection) {}

  template <class ColRefPB>
  Status AddColumnRef(const ColRefPB& column_ref) {
    return tscall_executor().AddColumnRef(column_ref);
  }

  template <class ExprPB>
  Status AddWhere(const ExprPB& expr, const std::optional<int> version) {
    if (expr.has_condition()) {
      condition_filter().Add(expr.condition());
      return Status::OK();
    }
    return tscall_executor().AddWhere(VERIFY_RESULT_REF(GetTSCall(expr)), version);
  }

  Status AddTarget(const PgsqlExpressionPB& expr, const std::optional<int> version) {
    return tscall_executor().AddTarget(VERIFY_RESULT_REF(GetTSCall(expr)), version);
  }

  Status AddTarget(const LWPgsqlExpressionPB& expr, const std::optional<int> version) {
    return tscall_executor().AddTarget(VERIFY_RESULT_REF(GetTSCall(expr)), version);
  }

  Result<bool> Exec(
      const dockv::PgTableRow& row, ThreadSafeArena* arena,
      std::vector<qlexpr::LWExprResult>* results) {
    return (!condition_filter_ || VERIFY_RESULT(condition_filter_->IsMatch(row))) &&
           (!tscall_executor_ || VERIFY_RESULT(tscall_executor_->Exec(row, arena, results)));
  }

  bool IsColumnRefsRequired() const {
    return tscall_executor_.has_value();
  }

 private:
  template <class ExpressionPB>
  auto GetTSCall(const ExpressionPB& expr) -> Result<decltype(expr.tscall())> {
    RSTATUS_DCHECK(expr.has_tscall(),
                   InternalError,
                   Format("Unsupported expression type $0", expr.expr_case()));
    auto& tscall = expr.tscall();
    RSTATUS_DCHECK_EQ(
        tscall.opcode(), std::to_underlying(bfpg::TSOpcode::kPgEvalExprCall),
        InternalError, "Serialized Postgres expression is expected");
    return tscall;
  }

  TSCallExecutor& tscall_executor() {
    if (!tscall_executor_) {
      tscall_executor_.emplace(resolver_);
    }
    return *tscall_executor_;
  }

  ConditionFilter& condition_filter() {
    if (!condition_filter_) {
      condition_filter_.emplace();
    }
    return *condition_filter_;
  }

  const ColumnIdxResolver resolver_;
  std::optional<TSCallExecutor> tscall_executor_;
  std::optional<ConditionFilter> condition_filter_;
};

DocPgExprExecutor::DocPgExprExecutor(std::unique_ptr<State> state)
    : state_(std::move(state)) {
}

DocPgExprExecutor::~DocPgExprExecutor() = default;

Result<bool> DocPgExprExecutor::Exec(
    const dockv::PgTableRow& row, ThreadSafeArena* arena, Results* results) {
  return state_->Exec(row, arena, results);
}

DocPgExprExecutorBuilder::DocPgExprExecutorBuilder(
    std::reference_wrapper<const Schema> schema,
    std::reference_wrapper<const dockv::ReaderProjection> projection)
    : state_(new DocPgExprExecutor::State(schema, projection)) {
}

DocPgExprExecutor::DocPgExprExecutor(DocPgExprExecutor&&) = default;
DocPgExprExecutor& DocPgExprExecutor::operator=(DocPgExprExecutor&&) = default;
DocPgExprExecutorBuilder::~DocPgExprExecutorBuilder() = default;

Status DocPgExprExecutorBuilder::AddWhere(std::reference_wrapper<const PgsqlExpressionPB> expr,
                                          const std::optional<int> version) {
  return state_->AddWhere(expr.get(), version);
}

Status DocPgExprExecutorBuilder::AddWhere(std::reference_wrapper<const LWPgsqlExpressionPB> expr,
                                          const std::optional<int> version) {
  return state_->AddWhere(expr.get(), version);
}

Status DocPgExprExecutorBuilder::AddTarget(const PgsqlExpressionPB& expr,
                                           const std::optional<int> version) {
  return state_->AddTarget(expr, version);
}

Status DocPgExprExecutorBuilder::AddTarget(const LWPgsqlExpressionPB& expr,
                                           const std::optional<int> version) {
  return state_->AddTarget(expr, version);
}

bool DocPgExprExecutorBuilder::IsColumnRefsRequired() const {
  return state_->IsColumnRefsRequired();
}

Status DocPgExprExecutorBuilder::AddColumnRef(const PgsqlColRefPB& column_ref) {
  return state_->AddColumnRef(column_ref);
}

Status DocPgExprExecutorBuilder::AddColumnRef(const LWPgsqlColRefPB& column_ref) {
  return state_->AddColumnRef(column_ref);
}

DocPgExprExecutor DocPgExprExecutorBuilder::DoBuild() {
  decltype(state_) state;
  state.swap(state_);
  return DocPgExprExecutor(std::move(state));
}

}  // namespace yb::docdb
