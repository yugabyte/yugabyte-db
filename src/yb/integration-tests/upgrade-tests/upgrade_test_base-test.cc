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

#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "yb/integration-tests/upgrade-tests/upgrade_test_base.h"

#include "yb/util/test_macros.h"

namespace yb {

namespace {

// Lines from `git ls-remote --tags https://github.com/yugabyte/yugabyte-db.git`.
constexpr auto kLsRemote2025_2 =
    "9d8ad8224b09ba476eabd672d4d4311db5d7ec38\trefs/tags/2025.2.10.0-b88\n"
    "2122ec3e61aa4d44913c87a8ce0f3ffdf229b209\trefs/tags/2025.2.2.0-b79\n"
    "2122ec3e61aa4d44913c87a8ce0f3ffdf229b209\trefs/tags/2025.2.2.0-b80\n"
    "94950cd5fad055a9c0750799415055c848d914cc\trefs/tags/2025.2.9.0-b86\n"
    "d5d75185f4200609f9f75e3d7e48ce350bb8a3cd\trefs/tags/2025.2.9.0-b87\n"
    "e02227ed5fe21653daa77d776b0766086e5829cf\trefs/tags/2025.2.9.1-b1\n"
    "21c5c4f089b1badd640456dba4298d2c470bd524\trefs/tags/2025.2.9.1-b2\n"
    "57682438db5920ec78c8caa1cc5e15b3b673e761\trefs/tags/2025.2.9.1-b3\n"
    "2122ec3e61aa4d44913c87a8ce0f3ffdf229b209\trefs/tags/v2025.2.2.0\n"
    "d5d75185f4200609f9f75e3d7e48ce350bb8a3cd\trefs/tags/v2025.2.9.0\n"
    "57682438db5920ec78c8caa1cc5e15b3b673e761\trefs/tags/v2025.2.9.1\n";

Result<std::vector<std::string>> Releases(const std::string& series, const std::string& ls_remote) {
  std::vector<std::string> result;
  for (const auto& release : VERIFY_RESULT(ParseReleases(series, ls_remote))) {
    result.push_back(release.version + "-" + release.build_number);
  }
  return result;
}

}  // namespace

// 2025.2.10.0-b88 was never released, so it has no v tag. 2025.2.2.0 shipped b80, which shares its
// commit with b79.
TEST(ParseReleasesTest, Released) {
  ASSERT_EQ(
      ASSERT_RESULT(Releases("2025.2", kLsRemote2025_2)),
      (std::vector<std::string>{"2025.2.9.1-b3", "2025.2.9.0-b87", "2025.2.2.0-b80"}));
}

TEST(ParseReleasesTest, NumericOrder) {
  constexpr auto kLsRemote =
      "aaaa\trefs/tags/2025.2.9.1-b3\n"
      "aaaa\trefs/tags/v2025.2.9.1\n"
      "bbbb\trefs/tags/2025.2.10.0-b5\n"
      "bbbb\trefs/tags/v2025.2.10.0\n";
  ASSERT_EQ(
      ASSERT_RESULT(Releases("2025.2", kLsRemote)),
      (std::vector<std::string>{"2025.2.10.0-b5", "2025.2.9.1-b3"}));
}

// An annotated release tag points at a tag object; its peeled ^{} line has the commit.
TEST(ParseReleasesTest, AnnotatedTag) {
  constexpr auto kLsRemote =
      "aaaa\trefs/tags/v2025.2.9.1\n"
      "bbbb\trefs/tags/v2025.2.9.1^{}\n"
      "bbbb\trefs/tags/2025.2.9.1-b3\n";
  ASSERT_EQ(
      ASSERT_RESULT(Releases("2025.2", kLsRemote)), (std::vector<std::string>{"2025.2.9.1-b3"}));
}

TEST(ParseReleasesTest, ReleaseWithoutBuildTag) {
  constexpr auto kLsRemote =
      "aaaa\trefs/tags/v2025.2.9.1\n"
      "bbbb\trefs/tags/2025.2.9.1-b3\n"
      "cccc\trefs/tags/v2025.2.9.0\n"
      "cccc\trefs/tags/2025.2.9.0-b87\n";
  ASSERT_EQ(
      ASSERT_RESULT(Releases("2025.2", kLsRemote)), (std::vector<std::string>{"2025.2.9.0-b87"}));
}

// 2025.20 is not part of 2025.2, so there is no 2025.2 build tag.
TEST(ParseReleasesTest, OtherSeries) {
  constexpr auto kLsRemote =
      "aaaa\trefs/tags/v2025.20.1.0\n"
      "aaaa\trefs/tags/2025.20.1.0-b1\n"
      "bbbb\trefs/tags/v2026.2.0.0\n"
      "bbbb\trefs/tags/2026.2.0.0-b65\n";
  ASSERT_NOK(Releases("2025.2", kLsRemote));
  ASSERT_EQ(
      ASSERT_RESULT(Releases("2026.2", kLsRemote)), (std::vector<std::string>{"2026.2.0.0-b65"}));
}

TEST(ParseReleasesTest, Unreleased) {
  constexpr auto kLsRemote =
      "aaaa\trefs/tags/2026.2.0.0-b65\n"
      "bbbb\trefs/tags/2026.2.1.0-b18\n";
  ASSERT_EQ(ASSERT_RESULT(Releases("2026.2", kLsRemote)), std::vector<std::string>{});
}

TEST(ParseReleasesTest, EmptyOutput) {
  ASSERT_NOK(Releases("2025.2", ""));
}

}  // namespace yb
