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

#include <memory>
#include <span>

#include "yb/util/result.h"

#include "yb/yql/pggate/pg_dml_write.h"

namespace yb::pggate {

// Records a TRUNCATE statement for logical replication, see PgsqlTruncateInfoPB. It is addressed to
// a row of a system catalog table, which only routes and locks the write: the row is not changed.
class PgLogTruncate final : public PgStatementLeafBase<PgDmlWrite, StmtOp::kLogTruncate> {
 public:
  static Result<std::unique_ptr<PgLogTruncate>> Make(
      const PgSessionPtr& pg_session, const PgObjectId& catalog_table_id,
      const YbcPgTableLocalityInfo& locality_info, std::span<const YbcPgOid> table_oids,
      bool cascade, bool restart_identity) {
    std::unique_ptr<PgLogTruncate> result{new PgLogTruncate{pg_session}};
    RETURN_NOT_OK(result->Prepare(catalog_table_id, locality_info, {} /* skip_intents_info */));
    auto& info = *result->write_req_->mutable_truncate_info();
    info.set_database_oid(catalog_table_id.database_oid);
    for (auto oid : table_oids) {
      info.mutable_table_oids()->push_back(oid);
    }
    info.set_cascade(cascade);
    info.set_restart_identity(restart_identity);
    return result;
  }

 private:
  explicit PgLogTruncate(const PgSessionPtr& pg_session)
      : BaseType(pg_session, YbcPgTransactionSetting::YB_TRANSACTIONAL) {}

  PgsqlWriteRequestPB::PgsqlStmtType stmt_type() const override {
    return PgsqlWriteRequestPB::PGSQL_LOG_TRUNCATE;
  }
};

} // namespace yb::pggate
