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

// Coroutine counterparts of the Status/Result macros, which expand to `return`.

#pragma once

#include "yb/util/result.h"
#include "yb/util/status.h"
#include "yb/util/status_format.h"

#define CO_RETURN_NOT_OK(s) do { \
    auto&& _s = (s); \
    if (PREDICT_FALSE(!_s.ok())) co_return ::yb::MoveStatus(std::move(_s)); \
  } while (false)

#define CO_RETURN_NOT_OK_PREPEND(s, msg) do { \
    auto&& _s = (s); \
    if (PREDICT_FALSE(!_s.ok())) co_return ::yb::MoveStatus(_s).CloneAndPrepend(msg); \
  } while (false)

#define CO_VERIFY_RESULT(expr) \
  RESULT_CHECKER_HELPER(expr, CO_RETURN_NOT_OK(__result))

#define CO_VERIFY_RESULT_REF(expr) \
  CO_VERIFY_RESULT(expr).get()

#define CO_SCHECK(expr, status_type, ...) do { \
    if (PREDICT_FALSE(!(expr))) co_return STATUS_FORMAT(status_type, __VA_ARGS__); \
  } while (false)

#define CO_SCHECK_FORMAT(expr, status_type, msg, ...) do { \
    if (PREDICT_FALSE(!(expr))) co_return STATUS_FORMAT(status_type, (msg), __VA_ARGS__); \
  } while (false)

#define CO_RSTATUS_DCHECK(expr, type, ...) CO_SCHECK(expr, type, __VA_ARGS__)
