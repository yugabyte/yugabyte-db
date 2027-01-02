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

#include <boost/asio/executor_work_guard.hpp>
#include <boost/asio/io_context.hpp>
#include <boost/system/system_error.hpp>

#include "yb/util/net/net_fwd.h"

namespace yb {

using IoServiceWorkGuard = boost::asio::executor_work_guard<IoService::executor_type>;

inline boost::system::error_code RunIoServiceAndGetError(IoService& io_service) {
  try {
    io_service.run();
  } catch (const boost::system::system_error& e) {
    return e.code();
  }
  return {};
}

} // namespace yb
