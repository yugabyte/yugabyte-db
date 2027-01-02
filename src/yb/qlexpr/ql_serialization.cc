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

#include "yb/qlexpr/ql_serialization.h"

#include "yb/common/jsonb.h"
#include "yb/common/ql_protocol_util.h"
#include "yb/common/ql_type.h"
#include "yb/common/ql_value.h"

#include "yb/gutil/casts.h"

#include "yb/util/date_time.h"
#include "yb/util/decimal.h"
#include "yb/util/logging.h"
#include "yb/util/status_log.h"

namespace yb::qlexpr {

namespace {

template <class Value>
Status DoSerializeValue(
    const std::shared_ptr<QLType>& ql_type, QLClient client, const Value& pb,
    WriteBuffer* buffer) {
  CHECK_EQ(client, YQL_CLIENT_CQL);
  if (IsNull(pb)) {
    CQLEncodeLength(-1, buffer);
    return Status::OK();
  }

  switch (ql_type->main()) {
    case DataType::INT8:
      CQLEncodeNum(Store8, static_cast<int8_t>(pb.int8_value()), buffer);
      return Status::OK();
    case DataType::INT16:
      CQLEncodeNum(NetworkByteOrder::Store16, static_cast<int16_t>(pb.int16_value()), buffer);
      return Status::OK();
    case DataType::INT32:
      CQLEncodeNum(NetworkByteOrder::Store32, pb.int32_value(), buffer);
      return Status::OK();
    case DataType::INT64:
      CQLEncodeNum(NetworkByteOrder::Store64, pb.int64_value(), buffer);
      return Status::OK();
    case DataType::FLOAT:
      CQLEncodeFloat(NetworkByteOrder::Store32, pb.float_value(), buffer);
      return Status::OK();
    case DataType::DOUBLE:
      CQLEncodeFloat(NetworkByteOrder::Store64, pb.double_value(), buffer);
      return Status::OK();
    case DataType::DECIMAL: {
      auto decimal = util::DecimalFromComparable(pb.decimal_value());
      if (decimal.IsSpecial()) {
        // Cassandra BigDecimal cannot represent NaN or Infinity, which YSQL can write. Fail the
        // read rather than send a value the driver would misread; CAST AS text or double works.
        return STATUS_FORMAT(
            NotSupported, "Unsupported decimal value $0: YCQL DECIMAL cannot represent it; "
            "CAST it AS text or double", decimal.ToString());
      }
      bool is_out_of_range = false;
      CQLEncodeBytes(decimal.EncodeToSerializedBigDecimal(&is_out_of_range), buffer);
      if(is_out_of_range) {
        LOG(DFATAL) << "Out of range: Unable to encode decimal " << decimal.ToString()
                    << " into a BigDecimal serialized representation";
      }
      return Status::OK();
    }
    case DataType::VARINT: {
      CQLEncodeBytes(QLValue::varint_value(pb).EncodeToTwosComplement(), buffer);
      return Status::OK();
    }
    case DataType::STRING:
      CQLEncodeBytes(pb.string_value(), buffer);
      return Status::OK();
    case DataType::BOOL:
      CQLEncodeNum(Store8, static_cast<uint8>(pb.bool_value() ? 1 : 0), buffer);
      return Status::OK();
    case DataType::BINARY:
      CQLEncodeBytes(pb.binary_value(), buffer);
      return Status::OK();
    case DataType::TIMESTAMP: {
      int64_t val = DateTime::AdjustPrecision(QLValue::timestamp_value_pb(pb),
                                              DateTime::kInternalPrecision,
                                              DateTime::CqlInputFormat.input_precision);
      CQLEncodeNum(NetworkByteOrder::Store64, val, buffer);
      return Status::OK();
    }
    case DataType::DATE: {
      CQLEncodeNum(NetworkByteOrder::Store32, pb.date_value(), buffer);
      return Status::OK();
    }
    case DataType::TIME: {
      CQLEncodeNum(NetworkByteOrder::Store64, pb.time_value(), buffer);
      return Status::OK();
    }
    case DataType::INET: {
      CQLEncodeBytes(QLValue::inetaddress_value(pb).ToBytes(), buffer);
      return Status::OK();
    }
    case DataType::JSONB: {
      std::string json;
      common::Jsonb jsonb(AsString(pb.jsonb_value()));
      CHECK_OK(jsonb.ToJsonString(&json));
      CQLEncodeBytes(json, buffer);
      return Status::OK();
    }
    case DataType::UUID: {
      std::string bytes;
      QLValue::uuid_value(pb).ToBytes(&bytes);
      CQLEncodeBytes(bytes, buffer);
      return Status::OK();
    }
    case DataType::TIMEUUID: {
      std::string bytes;
      Uuid uuid = QLValue::timeuuid_value(pb);
      CHECK_OK(uuid.IsTimeUuid());
      uuid.ToBytes(&bytes);
      CQLEncodeBytes(bytes, buffer);
      return Status::OK();
    }
    case DataType::MAP: {
      const auto& map = pb.map_value();
      DCHECK_EQ(map.keys_size(), map.values_size());
      auto start_pos = CQLStartCollection(buffer);
      int32_t length = static_cast<int32_t>(map.keys_size());
      CQLEncodeLength(length, buffer);
      const auto& keys_type = ql_type->params()[0];
      const auto& values_type = ql_type->params()[1];
      auto key_it = map.keys().begin();
      auto value_it = map.values().begin();
      for (int i = 0; i < length; ++i, ++key_it, ++value_it) {
        RETURN_NOT_OK(SerializeValue(keys_type, client, *key_it, buffer));
        RETURN_NOT_OK(SerializeValue(values_type, client, *value_it, buffer));
      }
      CQLFinishCollection(start_pos, buffer);
      return Status::OK();
    }
    case DataType::SET: {
      const auto& set = pb.set_value();
      auto start_pos = CQLStartCollection(buffer);
      int32_t length = static_cast<int32_t>(set.elems_size());
      CQLEncodeLength(length, buffer); // number of elements in collection
      const auto& elems_type = ql_type->param_type(0);
      for (auto& elem : set.elems()) {
        RETURN_NOT_OK(SerializeValue(elems_type, client, elem, buffer));
      }
      CQLFinishCollection(start_pos, buffer);
      return Status::OK();
    }
    case DataType::LIST: {
      const auto& list = pb.list_value();
      auto start_pos = CQLStartCollection(buffer);
      int32_t length = static_cast<int32_t>(list.elems_size());
      CQLEncodeLength(length, buffer);
      const auto& elems_type = ql_type->param_type(0);
      for (auto& elem : list.elems()) {
        RETURN_NOT_OK(SerializeValue(elems_type, client, elem, buffer));
      }
      CQLFinishCollection(start_pos, buffer);
      return Status::OK();
    }

    case DataType::USER_DEFINED_TYPE: {
      const auto& map = pb.map_value();
      DCHECK_EQ(map.keys_size(), map.values_size());
      auto start_pos = CQLStartCollection(buffer);

      // For every field the UDT has, we try to find a corresponding map entry. If found we
      // serialize the value, else null. Map keys should always be in ascending order.
      auto key_it = map.keys().begin();
      auto value_it = map.values().begin();
      for (size_t i = 0; i < ql_type->udtype_field_names().size(); i++) {
        if (key_it != map.keys().end() &&
            implicit_cast<size_t>(key_it->int16_value()) == i) {
          RETURN_NOT_OK(SerializeValue(ql_type->param_type(i), client, *value_it, buffer));
          ++key_it;
          ++value_it;
        } else { // entry not found -> writing null
          CQLEncodeLength(-1, buffer);
        }
      }

      CQLFinishCollection(start_pos, buffer);
      return Status::OK();
    }
    case DataType::FROZEN: {
      const auto& frozen = pb.frozen_value();
      const auto& type = ql_type->param_type(0);
      switch (type->main()) {
        case DataType::MAP: {
          DCHECK_EQ(frozen.elems_size() % 2, 0);
          auto start_pos = CQLStartCollection(buffer);
          int32_t length = static_cast<int32_t>(frozen.elems_size() / 2);
          CQLEncodeLength(length, buffer);
          const auto& keys_type = type->params()[0];
          const auto& values_type = type->params()[1];
          auto elem_it = frozen.elems().begin();
          for (int i = 0; i < length; i++) {
            RETURN_NOT_OK(SerializeValue(keys_type, client, *elem_it++, buffer));
            RETURN_NOT_OK(SerializeValue(values_type, client, *elem_it++, buffer));
          }
          CQLFinishCollection(start_pos, buffer);
          return Status::OK();
        }
        case DataType::SET: FALLTHROUGH_INTENDED;
        case DataType::LIST: {
          auto start_pos = CQLStartCollection(buffer);
          int32_t length = static_cast<int32_t>(frozen.elems_size());
          CQLEncodeLength(length, buffer); // number of elements in collection
          const auto& elems_type = type->param_type(0);
          for (auto &elem : frozen.elems()) {
            RETURN_NOT_OK(SerializeValue(elems_type, client, elem, buffer));
          }
          CQLFinishCollection(start_pos, buffer);
          return Status::OK();
        }
        case DataType::USER_DEFINED_TYPE: {
          auto start_pos = CQLStartCollection(buffer);
          int i = 0;
          for (const auto& elem : frozen.elems()) {
            RETURN_NOT_OK(SerializeValue(type->param_type(i), client, elem, buffer));
            ++i;
          }
          CQLFinishCollection(start_pos, buffer);
          return Status::OK();
        }

        default:
          break;
      }
      break;
    }
    case DataType::TUPLE: {
      const auto& tuple = pb.tuple_value();
      size_t num_elems = tuple.elems_size();
      DCHECK_EQ(num_elems, ql_type->params().size());
      auto start_pos = CQLStartCollection(buffer);
      auto elem_it = tuple.elems().begin();
      for (size_t i = 0; i < num_elems; ++i, ++elem_it) {
        RETURN_NOT_OK(SerializeValue(ql_type->param_type(i), client, *elem_it, buffer));
      }
      CQLFinishCollection(start_pos, buffer);
      return Status::OK();
    }

    QL_UNSUPPORTED_TYPES_IN_SWITCH:
      break;

    QL_INVALID_TYPES_IN_SWITCH:
      break;
    // default: fall through
  }

  LOG(FATAL) << "Internal error: unsupported type " << ql_type->ToString();
  return STATUS_FORMAT(InternalError, "Unsupported type $0", ql_type->ToString());
}

} // namespace

Status SerializeValue(
    const std::shared_ptr<QLType>& ql_type, QLClient client, const QLValuePB& pb,
    WriteBuffer* buffer) {
  return DoSerializeValue(ql_type, client, pb, buffer);
}

Status SerializeValue(
    const std::shared_ptr<QLType>& ql_type, QLClient client, const LWQLValuePB& pb,
    WriteBuffer* buffer) {
  return DoSerializeValue(ql_type, client, pb, buffer);
}

}  // namespace yb::qlexpr
