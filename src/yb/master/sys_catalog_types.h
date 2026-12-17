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

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include "yb/common/pg_types.h"

namespace yb::master {

struct PgTypeInfo {
  char typtype;
  uint32_t typbasetype;
  PgTypeInfo(char typtype_, uint32_t typbasetype_) : typtype(typtype_), typbasetype(typbasetype_) {}
};

struct PgTableAllOids {
  bool initiated() const { return database_oid != kPgInvalidOid; }

  PgOid database_oid = kPgInvalidOid;
  PgOid relfilenode_oid = kPgInvalidOid;
  PgOid pg_table_oid = kPgInvalidOid;
};

// Represents a row of the pg_publication catalog table.
struct PgPublicationInfo {
  std::string pub_name;
  bool all_tables_pub;
};

// Used internally to store the publications of one database: [publication oid -> publication info].
using PgPublicationInfoMap = std::unordered_map<PgOid, PgPublicationInfo>;

// Used internally to store the member tables of the publications of one database:
// [publication oid -> relation oids (prrelid)].
using PgPublicationToRelationOidsMap = std::unordered_map<PgOid, std::vector<PgOid>>;

// Used internally to store the inheritance children of the relations of one database, which
// includes the partitions of a partitioned table: [relation oid (inhparent) -> relation oids
// (inhrelid)].
using PgParentToChildRelationOidsMap = std::unordered_map<PgOid, std::vector<PgOid>>;

// What pg_class has for a relation, of the columns that say where it is stored and how its
// changes are replicated.
struct PgRelfilenodeAndReplident {
  PgOid relfilenode;
  char relreplident;
};

// [relation oid -> relfilenode and relreplident].
using PgOidToRelfilenodeAndReplidentMap = std::unordered_map<PgOid, PgRelfilenodeAndReplident>;

// Generic PG OID -> PG OID map.
// Used internally to store collections like: [table oid -> relnamespace oid].
using PgOidToOidMap = std::unordered_map<PgOid, PgOid>;

// Generic PG OID -> String map.
// Used internally to store collections like: [relnamespace oid -> relnamespace name].
using PgOidToStringMap = std::unordered_map<PgOid, std::string>;

struct PgRelNamespaceData {
  PgOidToStringMap rel_nsp_name_map; // [relnamespace oid -> relnamespace name]
  PgOidToOidMap rel_nsp_oid_map;     // [table oid -> relnamespace oid]
};
// Cached data: db oid -> ( [nsp oid -> nsp name], [tbl oid -> nsp oid] ).
using PgDbRelNamespaceMap = std::unordered_map<PgOid, PgRelNamespaceData>;

} // namespace yb::master
