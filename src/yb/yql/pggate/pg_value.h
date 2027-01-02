//--------------------------------------------------------------------------------------------------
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
//--------------------------------------------------------------------------------------------------

#pragma once

#include "yb/common/common_fwd.h"

#include "yb/dockv/dockv_fwd.h"

#include "yb/util/status_fwd.h"

#include "yb/yql/pggate/ybc_pg_typedefs.h"

namespace yb {
namespace pggate {

/*
 * Convert a PgValue to a Datum given its type entity.
 */
Status PgValueToDatum(const YbcPgTypeEntity *type_entity,
                      YbcPgTypeAttrs type_attrs,
                      const dockv::PgValue& ql_value,
                      uint64_t* datum);

/*
 * Convert a QLValue to a Datum given its type entity.
 */
Status PBToDatum(const YbcPgTypeEntity *type_entity,
                 YbcPgTypeAttrs type_attrs,
                 const QLValuePB& ql_value,
                 uint64_t* datum,
                 bool* is_null);

/*
 * Converts a Datum to its DocDB form, as type_entity->datum_to_yb does. datum_to_yb can raise a
 * Postgres error, so outside a Postgres backend this must set up Postgres error reporting first.
 */
using DatumToYbFn = Status (*)(const YbcPgTypeEntity* type_entity, uint64_t datum, void* ybdata,
                               int64_t* bytes);

/*
 * The DatumToYbFn for a Postgres backend, whose own error handling catches what datum_to_yb raises.
 */
Status DatumToYbInBackend(const YbcPgTypeEntity* type_entity, uint64_t datum, void* ybdata,
                          int64_t* bytes);

/*
 * Convert a Datum to QLValue given its type entity.
 */
Status PgValueToPB(const YbcPgTypeEntity *type_entity,
                   uint64_t datum,
                   bool is_null,
                   QLValuePB* ql_value,
                   DatumToYbFn datum_to_yb);

Status PgValueToPB(const YbcPgTypeEntity *type_entity,
                   uint64_t datum,
                   bool is_null,
                   LWQLValuePB* ql_value,
                   DatumToYbFn datum_to_yb);

}  // namespace pggate
}  // namespace yb
