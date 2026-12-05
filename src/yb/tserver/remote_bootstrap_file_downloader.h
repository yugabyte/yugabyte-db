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

#include <functional>
#include <memory>
#include <string>
#include <unordered_map>

#include "yb/rpc/rpc_fwd.h"

#include "yb/tablet/metadata.pb.h"

#include "yb/tserver/remote_bootstrap.pb.h"

#include "yb/util/monotime.h"
#include "yb/util/status_fwd.h"

namespace yb {

class Env;
class FsManager;
class MonoDelta;

namespace tserver {

using FetchDataFunction =
    std::function<Status(const FetchDataRequestPB&, FetchDataResponsePB*, rpc::RpcController*)>;

template<typename T>
FetchDataFunction FetchDataFunctionCreator(const std::shared_ptr<T>& proxy) {
  return [proxy](
      const FetchDataRequestPB& req, FetchDataResponsePB* resp, rpc::RpcController* controller) {
    return proxy->FetchData(req, resp, controller);
  };
}

class RemoteBootstrapFileDownloader {
 public:
  // `is_cancelled`, if set, is polled on every FetchData retry; when it returns true the in-flight
  // download stops retrying and returns ShutdownInProgress, so a bootstrap downloading from a
  // source that is shutting down (or while this server itself is shutting down) exits promptly
  // instead of retrying until session_idle_timeout. See issue #32211.
  RemoteBootstrapFileDownloader(
      const std::string* log_prefix, FsManager* fs_manager,
      std::function<bool()> is_cancelled = {});

  void Start(
      FetchDataFunction fetch_data, std::string session_id,
      MonoDelta session_idle_timeout,
      std::optional<FetchDataFunction> uncompressed_fetch_data = std::nullopt);

  // Returns true when the download should stop (the is_cancelled predicate set at construction is
  // present and returns true). See issue #32211.
  bool IsCancelled() const {
    return is_cancelled_ && is_cancelled_();
  }

  Status DownloadFile(
      const tablet::FilePB& file_pb, const std::string& dir, DataIdPB* data_id,
      std::function<void(size_t)> chunk_download_cb = nullptr, bool skip_compression = false);

  // Download a single remote file. The block and WAL implementations delegate
  // to this method when downloading files.
  //
  // An Appendable is typically a WritableFile (WAL).
  //
  // Only used in one compilation unit, otherwise the implementation would
  // need to be in the header.
  template<class Appendable>
  Status DownloadFile(
      const DataIdPB& data_id, Appendable* appendable,
      std::function<void(size_t)> chunk_download_cb = nullptr, bool skip_compression = false);

  FsManager& fs_manager() const {
    return fs_manager_;
  }

  // When set, files downloaded by DownloadFile(file_pb, ...) are written through this env, to a
  // temp file in the target dir that is renamed over the target once synced. An encrypted env
  // encrypts only files it creates this way.
  void SetDownloadEnv(Env* download_env) {
    download_env_ = download_env;
  }

  const std::string& session_id() const {
    return session_id_;
  }

 private:
  Status VerifyData(uint64_t offset, const DataChunkPB& resp);

  const std::string& LogPrefix() const {
    return log_prefix_;
  }

  Env& env() const;

  const std::string& log_prefix_;
  FsManager& fs_manager_;

  FetchDataFunction fetch_data_;
  std::optional<FetchDataFunction> fetch_data_uncompressed_;
  std::string session_id_;
  MonoDelta session_idle_timeout_ = MonoDelta::kZero;
  std::function<bool()> is_cancelled_;
  Env* download_env_ = nullptr;
  std::unordered_map<uint64_t, std::string> inode2file_;
};

Status UnwindRemoteError(const Status& status, const rpc::RpcController& controller);

} // namespace tserver
} // namespace yb
