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

// Helpers shared by the pg_txn_site*-test.cc files. Each test there is derived from one
// transaction-handling code site (case id in its leading comment) and asserts the PostgreSQL 17
// answer or the YSQL rule the case names.

#pragma once

#include <chrono>
#include <future>
#include <string>

#include "yb/common/pgsql_error.h"

#include "yb/util/status.h"

#include "yb/yql/pgwrapper/libpq_utils.h"

namespace yb::pgwrapper::txn_site {

// SQLSTATE of a failed statement ("00000" for OK, "" if the status carries none).
inline std::string SqlState(const Status& s) {
  if (s.ok()) {
    return "00000";
  }
  if (const auto value = PgsqlError::ValueFromStatus(s)) {
    const auto code = static_cast<uint32_t>(*value);
    std::string state(5, '0');
    for (int i = 0; i < 5; ++i) {
      state[i] = static_cast<char>(((code >> (6 * i)) & 0x3F) + '0');
    }
    return state;
  }
  static const std::string kTag = "pgsql error ";
  const auto str = s.ToString();
  const auto pos = str.find(kTag);
  if (pos == std::string::npos || pos + kTag.size() + 5 > str.size()) {
    return "";
  }
  return str.substr(pos + kTag.size(), 5);
}

template <class T>
std::string SqlState(const Result<T>& r) {
  return r.ok() ? "00000" : SqlState(r.status());
}

// Runs one statement on `conn` in another thread, so the caller can check whether it waits.
// Statements starting with SELECT return rows, so they go through Fetch.
inline std::future<Status> ExecuteAsync(PGConn& conn, std::string sql) {
  return std::async(std::launch::async, [&conn, sql = std::move(sql)] {
    if (sql.starts_with("SELECT")) {
      return ResultToStatus(conn.Fetch(sql));
    }
    return conn.Execute(sql);
  });
}

template <class T>
std::future<Result<T>> FetchRowAsync(PGConn& conn, std::string sql) {
  return std::async(std::launch::async, [&conn, sql = std::move(sql)]() -> Result<T> {
    return conn.FetchRow<T>(sql);
  });
}

template <class F>
bool IsBlocked(F& fut, std::chrono::milliseconds how_long) {
  return fut.wait_for(how_long) == std::future_status::timeout;
}

} // namespace yb::pgwrapper::txn_site
