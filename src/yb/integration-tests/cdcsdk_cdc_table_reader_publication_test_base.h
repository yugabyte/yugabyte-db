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

// The helpers of the tests of the reader with pgoutput, which decode its binary output.

#pragma once

#include <string_view>
#include <unordered_map>

#include "yb/integration-tests/cdcsdk_cdc_table_reader_test_base.h"

namespace yb::cdc {

// Reads the pgoutput (proto_version 1) messages that pg_recvlogical wrote, each followed by a
// newline, as lines such as "BEGIN", "t1 INSERT id=1 v=a", "t1 UPDATE id=1 v=a -> id=1 v=b",
// "t1 DELETE id=1 v=b" and "COMMIT". Stops at a message that is not complete yet.
class PgoutputDecoder {
 public:
  explicit PgoutputDecoder(const std::string& data) : data_(data) {}
  virtual ~PgoutputDecoder() = default;

  Result<std::string> Decode() {
    std::string result;
    while (pos_ < data_.size()) {
      const auto start = pos_;
      auto line = DecodeMessage();
      if (!line.ok() && line.status().IsIncomplete()) {
        break;
      }
      RETURN_NOT_OK(line);
      auto newline = ReadBytes(1);
      if (!newline.ok() && newline.status().IsIncomplete()) {
        break;
      }
      RETURN_NOT_OK(newline);
      SCHECK_EQ(
          (*newline)[0], '\n', Corruption, Format("No newline after the message at $0", start));
      if (!line->empty()) {
        result += *line + "\n";
      }
    }
    return result;
  }

 protected:
  struct RelationInfo {
    std::string schema;
    std::string name;
    std::vector<std::string> columns;
    std::vector<uint32_t> type_oids;
  };

  // The line for a RELATION message, none by default.
  virtual std::string RelationLine(uint32_t relid, const RelationInfo& relation) { return ""; }

 private:
  // A line for the message, or none.
  Result<std::string> DecodeMessage() {
    const auto type = VERIFY_RESULT(ReadBytes(1))[0];
    switch (type) {
      case 'B':  // final LSN, commit time, xid
        RETURN_NOT_OK(ReadBytes(8 + 8 + 4));
        return "BEGIN";
      case 'C':  // flags, commit LSN, end LSN, commit time
        RETURN_NOT_OK(ReadBytes(1 + 8 + 8 + 8));
        return "COMMIT";
      case 'R': {
        const auto relid = VERIFY_RESULT(ReadInt(4));
        RelationInfo relation;
        relation.schema = VERIFY_RESULT(ReadString());
        relation.name = VERIFY_RESULT(ReadString());
        RETURN_NOT_OK(ReadBytes(1));  // replica identity
        relation.columns.resize(VERIFY_RESULT(ReadInt(2)));
        for (auto& column : relation.columns) {
          RETURN_NOT_OK(ReadBytes(1));  // flags
          column = VERIFY_RESULT(ReadString());
          relation.type_oids.push_back(VERIFY_RESULT(ReadInt(4)));
          RETURN_NOT_OK(ReadBytes(4));  // type modifier
        }
        auto line = RelationLine(relid, relation);
        relations_[relid] = std::move(relation);
        return line;
      }
      case 'I': {
        const auto* relation = VERIFY_RESULT(FindRelation());
        SCHECK_EQ(VERIFY_RESULT(ReadBytes(1))[0], 'N', Corruption, "No new tuple in INSERT");
        return Format("$0 INSERT $1", relation->name, VERIFY_RESULT(Tuple(*relation)));
      }
      case 'U': {
        const auto* relation = VERIFY_RESULT(FindRelation());
        auto kind = VERIFY_RESULT(ReadBytes(1))[0];
        std::string old_tuple;
        if (kind == 'K' || kind == 'O') {
          old_tuple = VERIFY_RESULT(Tuple(*relation)) + " -> ";
          kind = VERIFY_RESULT(ReadBytes(1))[0];
        }
        SCHECK_EQ(kind, 'N', Corruption, "No new tuple in UPDATE");
        return Format(
            "$0 UPDATE $1$2", relation->name, old_tuple, VERIFY_RESULT(Tuple(*relation)));
      }
      case 'D': {
        const auto* relation = VERIFY_RESULT(FindRelation());
        RETURN_NOT_OK(ReadBytes(1));  // 'K' or 'O'
        return Format("$0 DELETE $1", relation->name, VERIFY_RESULT(Tuple(*relation)));
      }
    }
    return STATUS_FORMAT(NotSupported, "pgoutput message type '$0'", type);
  }

  // The relation that a change names, from the RELATION message that came before it.
  Result<const RelationInfo*> FindRelation() {
    const auto relid = VERIFY_RESULT(ReadInt(4));
    auto it = relations_.find(relid);
    SCHECK(it != relations_.end(), Corruption, Format("No RELATION message for $0", relid));
    return &it->second;
  }

  // "name=value" for each column, "name=null" for a NULL, "name=unchanged" for a value that the
  // change does not have.
  Result<std::string> Tuple(const RelationInfo& relation) {
    const auto num_columns = VERIFY_RESULT(ReadInt(2));
    SCHECK_EQ(num_columns, relation.columns.size(), Corruption, "Tuple of an unexpected width");
    std::vector<std::string> values;
    for (const auto& column : relation.columns) {
      const auto kind = VERIFY_RESULT(ReadBytes(1))[0];
      if (kind == 'n' || kind == 'u') {
        values.push_back(column + (kind == 'n' ? "=null" : "=unchanged"));
        continue;
      }
      SCHECK_EQ(kind, 't', Corruption, "Not a text value");
      const auto size = VERIFY_RESULT(ReadInt(4));
      values.push_back(column + "=" + std::string(VERIFY_RESULT(ReadBytes(size))));
    }
    return JoinStrings(values, " ");
  }

  Result<std::string_view> ReadBytes(size_t size) {
    if (data_.size() - pos_ < size) {
      return STATUS(Incomplete, "Message not complete");
    }
    std::string_view result(data_.data() + pos_, size);
    pos_ += size;
    return result;
  }

  // A big-endian unsigned integer of the given number of bytes.
  Result<uint32_t> ReadInt(size_t size) {
    uint32_t result = 0;
    for (const auto byte : VERIFY_RESULT(ReadBytes(size))) {
      result = (result << 8) | static_cast<uint8_t>(byte);
    }
    return result;
  }

  Result<std::string> ReadString() {
    const auto end = data_.find('\0', pos_);
    if (end == std::string::npos) {
      return STATUS(Incomplete, "Message not complete");
    }
    std::string result = data_.substr(pos_, end - pos_);
    pos_ = end + 1;
    return result;
  }

  const std::string& data_;
  size_t pos_ = 0;
  std::unordered_map<uint32_t, RelationInfo> relations_;
};

class CDCSDKCdcTableReaderPublicationTest : public CDCSDKCdcTableReaderTest {
 public:
  // A HYBRID_TIME slot with the pgoutput plugin, which streams only the tables of the publications
  // that the client names.
  Status CreatePgoutputSlot(pgwrapper::PGConn& conn, const std::string& slot_name) {
    RETURN_NOT_OK(conn.FetchFormat(
        "SELECT * FROM pg_create_logical_replication_slot('$0', 'pgoutput', false, false, "
        "false, 'HYBRID_TIME')", slot_name));
    return SetStreamOfSlot(conn);
  }

  // As StartRecvlogical, for a pgoutput slot. DecodePgoutput reads what it writes.
  Result<std::unique_ptr<Subprocess>> StartPgoutputRecvlogical(
      const std::string& slot_name, const std::string& publication, const std::string& out_file,
      const std::vector<std::string>& extra_args = {}) {
    std::vector<std::string> args{
        "--option=proto_version=1", Format("--option=publication_names=$0", publication)};
    args.insert(args.end(), extra_args.begin(), extra_args.end());
    return StartRecvlogicalWithArgs(slot_name, out_file, args);
  }

  static Result<std::string> DecodePgoutput(const std::string& data) {
    return PgoutputDecoder(data).Decode();
  }
};

}  // namespace yb::cdc
