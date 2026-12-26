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

#include "yb/common/common_fwd.h"
#include "yb/common/common_types.pb.h"

#include "yb/util/status_fwd.h"

namespace yb {

class WriteBuffer;

}

namespace yb::qlexpr {

Status SerializeValue(
    const std::shared_ptr<QLType>& ql_type, QLClient client, const QLValuePB& pb,
    WriteBuffer* buffer);

Status SerializeValue(
    const std::shared_ptr<QLType>& ql_type, QLClient client, const LWQLValuePB& pb,
    WriteBuffer* buffer);

}  // namespace yb::qlexpr
