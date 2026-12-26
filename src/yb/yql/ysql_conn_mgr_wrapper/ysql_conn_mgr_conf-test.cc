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

#include <map>
#include <string>

#include <gtest/gtest.h>

#include "yb/util/test_macros.h"

#include "yb/yql/ysql_conn_mgr_wrapper/ysql_conn_mgr_wrapper.h"

namespace yb::ysql_conn_mgr_wrapper {

const std::map<std::string, std::string> kConfig = {
    {"{%host%}", "127.0.0.1"},
    {"{%port%}", "5433"},
    {"{%empty%}", ""},
};

TEST(YsqlConnMgrConfTest, SubstitutesPlaceholders) {
  ASSERT_EQ(ASSERT_RESULT(PutConfigValue("nodelay yes", kConfig)), "nodelay yes");
  ASSERT_EQ(ASSERT_RESULT(PutConfigValue("port {%port%}", kConfig)), "port 5433");
  ASSERT_EQ(
      ASSERT_RESULT(PutConfigValue("  {%empty%} addr \"{%host%}:{%port%}\" {%port%}", kConfig)),
      "   addr \"127.0.0.1:5433\" 5433");
}

TEST(YsqlConnMgrConfTest, UnknownPlaceholderIsAnError) {
  ASSERT_NOK_STR_CONTAINS(PutConfigValue("foo {%not_a_key%}", kConfig), "{%not_a_key%}");
  ASSERT_NOK_STR_CONTAINS(
      PutConfigValue("port {%port%} foo {%not_a_key%}", kConfig), "{%not_a_key%}");
}

}  // namespace yb::ysql_conn_mgr_wrapper
