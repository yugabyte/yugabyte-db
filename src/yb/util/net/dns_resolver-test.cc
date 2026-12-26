// Licensed to the Apache Software Foundation (ASF) under one
// or more contributor license agreements.  See the NOTICE file
// distributed with this work for additional information
// regarding copyright ownership.  The ASF licenses this file
// to you under the Apache License, Version 2.0 (the
// "License"); you may not use this file except in compliance
// with the License.  You may obtain a copy of the License at
//
//   http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing,
// software distributed under the License is distributed on an
// "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
// KIND, either express or implied.  See the License for the
// specific language governing permissions and limitations
// under the License.
//
// The following only applies to changes made to this file as part of YugabyteDB development.
//
// Portions Copyright (c) YugabyteDB, Inc.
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

#include "yb/util/net/dns_resolver.h"

#include <vector>

#include <boost/asio/executor_work_guard.hpp>

#include <gtest/gtest.h>

#include "yb/gutil/strings/util.h"

#include "yb/util/countdown_latch.h"
#include "yb/util/metrics.h"
#include "yb/util/net/sockaddr.h"
#include "yb/util/status_log.h"
#include "yb/util/test_macros.h"
#include "yb/util/test_util.h"
#include "yb/util/thread.h"

using namespace std::literals;

namespace yb {

class DnsResolverTest : public YBTest {
 protected:
  void SetUp() override {
    io_thread_ = CHECK_RESULT(Thread::Make("io_thread", "io_thread", [this] {
      boost::system::error_code ec;
      try {
        io_service_.run();
      } catch (const boost::system::system_error& e) {
        ec = e.code();
      }
      LOG_IF(DFATAL, ec) << "Failed to run io service: " << ec;
    }));
  }

  void TearDown() override {
    work_.reset();
    Join();
  }

 protected:
  void Join() {
    auto deadline = std::chrono::steady_clock::now() + 15s;
    while (!io_service_.stopped()) {
      if (std::chrono::steady_clock::now() >= deadline) {
        LOG(DFATAL) << "Io service failed to stop";
        io_service_.stop();
        break;
      }
      std::this_thread::sleep_for(10ms);
    }
    io_thread_->Join();
  }

  ThreadPtr io_thread_;
  IoService io_service_;
  std::optional<boost::asio::executor_work_guard<IoService::executor_type>> work_{
      io_service_.get_executor()};

  DnsResolver resolver_{&io_service_, nullptr};
};

TEST_F(DnsResolverTest, TestResolution) {
  auto future = resolver_.ResolveFuture("localhost");
  ASSERT_EQ(future.wait_for(1s), std::future_status::ready);
  auto addr = ASSERT_RESULT(Copy(future.get()));
  LOG(INFO) << "Address: " << addr;
  if (addr.is_v4()) {
    EXPECT_TRUE(HasPrefixString(ToString(addr), "127."));
  } else if (addr.is_v6()) {
    EXPECT_TRUE(HasPrefixString(ToString(addr), "[::1]"));
  }
}

} // namespace yb
