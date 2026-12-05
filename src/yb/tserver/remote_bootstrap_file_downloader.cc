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

#include "yb/tserver/remote_bootstrap_file_downloader.h"
#include "yb/tserver/remote_client_base.h"

#include <iomanip>

#include "yb/ash/wait_state.h"

#include "yb/common/wire_protocol.h"

#include "yb/gutil/casts.h"

#include "yb/fs/fs_manager.h"

#include "yb/rpc/rpc_controller.h"

#include "yb/tserver/remote_bootstrap.proxy.h"

#include "yb/util/backoff_waiter.h"
#include "yb/util/crc.h"
#include "yb/util/env.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/monotime.h"
#include "yb/util/net/rate_limiter.h"
#include "yb/util/scope_exit.h"
#include "yb/util/size_literals.h"
#include "yb/util/status_format.h"
#include "yb/util/status_log.h"
#include "yb/util/stopwatch.h"

using namespace yb::size_literals;

DECLARE_uint64(rpc_max_message_size);
DEFINE_RUNTIME_int32(remote_bootstrap_max_chunk_size, 64_MB,
             "Maximum chunk size to be transferred at a time during remote bootstrap.");

DEPRECATE_FLAG(int64, remote_boostrap_rate_limit_bytes_per_sec, "10_2022");

DEFINE_RUNTIME_int64(remote_bootstrap_fetch_data_slow_rate_threshold_bytes_per_sec, 100_KB,
    "Log a warning when a successful remote bootstrap FetchData RPC completes slower than this "
    "rate (bytes/sec). Set to 0 to disable slow-fetch warnings.");
TAG_FLAG(remote_bootstrap_fetch_data_slow_rate_threshold_bytes_per_sec, hidden);

DEFINE_RUNTIME_int64(remote_bootstrap_rate_limit_bytes_per_sec, 256_MB,
             "Maximum transmission rate during a remote bootstrap. This is across all the remote "
             "bootstrap sessions for which this process is acting as a sender or receiver. So "
             "the total limit will be 2 * remote_bootstrap_rate_limit_bytes_per_sec because a "
             "tserver or master can act both as a sender and receiver at the same time.");

DEFINE_UNKNOWN_int32(bytes_remote_bootstrap_durable_write_mb, 1024,
             "Explicitly call fsync after downloading the specified amount of data in MB "
             "during a remote bootstrap session. If 0 fsync() is not called.");

// RETURN_NOT_OK_PREPEND() with a remote-error unwinding step.
#define RETURN_NOT_OK_UNWIND_PREPEND(status, controller, msg) \
  RETURN_NOT_OK_PREPEND(UnwindRemoteError(status, controller), msg)

namespace yb {
namespace tserver {

namespace {

// Decode the remote error into a human-readable Status object.
Status ExtractRemoteError(
    const rpc::ErrorStatusPB& remote_error, const Status& original_status) {
  if (!remote_error.HasExtension(RemoteBootstrapErrorPB::remote_bootstrap_error_ext)) {
    return original_status;
  }

  const RemoteBootstrapErrorPB& error =
      remote_error.GetExtension(RemoteBootstrapErrorPB::remote_bootstrap_error_ext);
  LOG(INFO) << "ExtractRemoteError: " << error.ShortDebugString();
  return StatusFromPB(error.status()).CloneAndPrepend(
      "Received error code " + RemoteBootstrapErrorPB::Code_Name(error.code()) +
          " from remote service");
}

} // namespace


RemoteBootstrapFileDownloader::RemoteBootstrapFileDownloader(
    const std::string* log_prefix, FsManager* fs_manager, std::function<bool()> is_cancelled)
    : log_prefix_(*log_prefix), fs_manager_(*fs_manager), is_cancelled_(std::move(is_cancelled)) {
}

void RemoteBootstrapFileDownloader::Start(
    FetchDataFunction fetch_data, std::string session_id,
    MonoDelta session_idle_timeout,
    std::optional<FetchDataFunction> uncompressed_fetch_data) {
  fetch_data_ = std::move(fetch_data);
  fetch_data_uncompressed_ = std::move(uncompressed_fetch_data);
  session_id_ = std::move(session_id);
  session_idle_timeout_ = session_idle_timeout;
}

Env& RemoteBootstrapFileDownloader::env() const {
  return *fs_manager_.env();
}

Status RemoteBootstrapFileDownloader::DownloadFile(
    const tablet::FilePB& file_pb, const std::string& dir, DataIdPB *data_id,
    std::function<void(size_t)> chunk_download_cb, bool skip_compression) {
  auto file_path = JoinPathSegments(dir, file_pb.name());
  RETURN_NOT_OK(env().CreateDirs(DirName(file_path)));

  if (file_pb.inode() != 0) {
    auto it = inode2file_.find(file_pb.inode());
    if (it != inode2file_.end()) {
      VLOG_WITH_PREFIX(2) << "File with the same inode already found: " << file_path
                          << " => " << it->second;
      auto link_status = env().LinkFile(it->second, file_path);
      if (link_status.ok()) {
        return Status::OK();
      }
      // TODO fallback to copy.
      LOG_WITH_PREFIX(WARNING)
          << "Failed to link file: " << file_path << " => " << it->second << ": " << link_status;
    }
  }

  data_id->set_file_name(file_pb.name());
  if (download_env_) {
    std::string temp_path;
    std::unique_ptr<WritableFile> file;
    RETURN_NOT_OK(download_env_->NewTempWritableFile(
        WritableFileOptions(), file_path + ".tmp.XXXXXX", &temp_path, &file));
    CancelableScopeExit delete_temp{[this, &temp_path] {
      WARN_NOT_OK(download_env_->DeleteFile(temp_path), "Failed to delete temporary file");
    }};
    RETURN_NOT_OK_PREPEND(
        DownloadFile(*data_id, file.get(), chunk_download_cb, skip_compression),
        Format("Unable to download $0 file $1",
               DataIdPB::IdType_Name(data_id->type()), file_path));
    RETURN_NOT_OK(file->Close());
    RETURN_NOT_OK(download_env_->RenameFile(temp_path, file_path));
    delete_temp.Cancel();
  } else {
    if (env().FileExists(file_path)) {
      LOG(INFO) << file_path << " already exists and will be replaced";
      RETURN_NOT_OK(env().DeleteFile(file_path));
    }
    std::unique_ptr<WritableFile> file;
    RETURN_NOT_OK(env().NewWritableFile(file_path, &file));

    RETURN_NOT_OK_PREPEND(
        DownloadFile(*data_id, file.get(), chunk_download_cb, skip_compression),
        Format("Unable to download $0 file $1",
               DataIdPB::IdType_Name(data_id->type()), file_path));
  }
  VLOG_WITH_PREFIX(2) << "Downloaded file " << file_path;

  if (file_pb.inode() != 0) {
    inode2file_.emplace(file_pb.inode(), file_path);
  }

  return Status::OK();
}

template<class Appendable>
Status RemoteBootstrapFileDownloader::DownloadFile(
    const DataIdPB& data_id, Appendable* appendable,
    std::function<void(size_t)> chunk_download_cb, bool skip_compression) {
  constexpr int kBytesReservedForMessageHeaders = 16384;

  // For periodic sync, indicates number of bytes which need to be sync'ed.
  size_t periodic_sync_unsynced_bytes = 0;
  uint64_t offset = 0;
  auto max_length = std::min<size_t>(FLAGS_remote_bootstrap_max_chunk_size,
                                     FLAGS_rpc_max_message_size - kBytesReservedForMessageHeaders);

  std::unique_ptr<RateLimiter> rate_limiter;

  if (FLAGS_remote_bootstrap_rate_limit_bytes_per_sec > 0) {
    static auto rate_updater = []() {
      auto remote_bootstrap_clients_started = RemoteClientBase::StartedClientsCount();
      if (remote_bootstrap_clients_started < 1) {
        YB_LOG_EVERY_N(DFATAL, 100) << "Invalid number of remote bootstrap sessions: "
                                     << remote_bootstrap_clients_started;
        return static_cast<uint64_t>(FLAGS_remote_bootstrap_rate_limit_bytes_per_sec);
      }
      return static_cast<uint64_t>(
          FLAGS_remote_bootstrap_rate_limit_bytes_per_sec / remote_bootstrap_clients_started);
    };

    rate_limiter = std::make_unique<RateLimiter>(rate_updater);
  } else {
    // Inactive RateLimiter.
    rate_limiter = std::make_unique<RateLimiter>();
  }

  rpc::RpcController controller;
  controller.set_timeout(session_idle_timeout_);
  FetchDataRequestPB req;
  Stopwatch verify_data_timer;
  Stopwatch append_data_timer;
  Stopwatch sync_timer;
  Stopwatch file_download_timer;
  file_download_timer.start();
  size_t iterations = 0;

  bool done = false;
  while (!done) {
    FetchDataResponsePB resp;
    auto deadline = CoarseMonoClock::Now() + session_idle_timeout_;
    const auto fetch_start = MonoTime::Now();
    auto status = RetryFunc(
        deadline, "FetchData", Format("FetchData timedout after deadline: $0", deadline),
        [&](CoarseTimePoint, bool *retry) -> Status {
          if (IsCancelled()) {
            *retry = false;
            return STATUS(
                ShutdownInProgress,
                "Remote bootstrap download cancelled (tserver is shutting down)");
          }
          resp.Clear();
          controller.Reset();
          req.set_session_id(session_id_);
          req.mutable_data_id()->CopyFrom(data_id);
          req.set_offset(offset);
          if (rate_limiter->active()) {
            auto max_size = rate_limiter->GetMaxSizeForNextTransmission();
            max_length = std::min(max_length, decltype(max_length)(max_size));
          }
          req.set_max_length(max_length);
          Status status;
          {
            SCOPED_WAIT_STATUS(RemoteBootstrap_RateLimiter);
            status = rate_limiter->SendOrReceiveData(
                  [this, &req, &resp, &controller, skip_compression]() {
              SCOPED_WAIT_STATUS(RemoteBootstrap_FetchData);
              if (skip_compression && fetch_data_uncompressed_) {
                return (*fetch_data_uncompressed_)(req, &resp, &controller);
              }
              return fetch_data_(req, &resp, &controller);
            }, [&resp]() { return resp.ByteSize(); });
          }
          if (!status.ok()) {
            status = UnwindRemoteError(status, controller);
            // When fetching WAL segments, we keep try to fetch segments in ascending order of
            // sequence numbers until the server responds with a NOT_FOUND (i.e the last active
            // segment was already sent). IllegalState is terminal for the session (e.g. a WAL
            // segment below the source's active one is gone, including after the source tablet
            // was deleted), so fail the bootstrap instead of retrying until the session idle
            // timeout. Retry other errors.
            if (!status.IsNotFound() && !status.IsIllegalState()) {
              LOG_AND_RETURN(
                  INFO,
                  status.CloneAndPrepend("Unable to fetch data from remote, will retry"));
            }
          }
          *retry = false;
          return status;
        });
    RETURN_NOT_OK_UNWIND_PREPEND(status, controller, "Unable to fetch data from remote");
    const auto chunk_size = resp.chunk().data().size();
    if (const auto threshold =
            FLAGS_remote_bootstrap_fetch_data_slow_rate_threshold_bytes_per_sec) {
      const auto fetch_rate_bytes_per_sec =
          chunk_size / MonoTime::Now().GetDeltaSince(fetch_start).ToSeconds();
      YB_LOG_IF_EVERY_N(WARNING, fetch_rate_bytes_per_sec < threshold, 50)
          << LogPrefix() << "Remote bootstrap FetchData slow: fetched " << chunk_size
          << " bytes (" << fetch_rate_bytes_per_sec << " bytes/sec)";
    }
    DCHECK_LE(chunk_size, max_length);
    iterations++;

    // Sanity-check for corruption.
    verify_data_timer.resume();
    RETURN_NOT_OK_PREPEND(VerifyData(offset, resp.chunk()),
                          Format("Error validating data item $0", data_id));
    verify_data_timer.stop();

    // Write the data.
    VLOG_WITH_PREFIX(3) << "Verifying received data";
    append_data_timer.resume();
    RETURN_NOT_OK(appendable->Append(resp.chunk().data()));
    append_data_timer.stop();
    VLOG_WITH_PREFIX(3) << "Verified and appended successfully: resp size: " << resp.ByteSize()
                        << ", chunk size: " << chunk_size;

    if (offset + chunk_size == implicit_cast<size_t>(resp.chunk().total_data_length())) {
      done = true;
    }
    offset += chunk_size;
    if (FLAGS_bytes_remote_bootstrap_durable_write_mb != 0) {
      periodic_sync_unsynced_bytes += chunk_size;
      if (periodic_sync_unsynced_bytes > FLAGS_bytes_remote_bootstrap_durable_write_mb * 1_MB) {
        sync_timer.resume();
        RETURN_NOT_OK(appendable->Sync());
        sync_timer.stop();
        periodic_sync_unsynced_bytes = 0;
      }
    }
    if (chunk_download_cb) {
      chunk_download_cb(chunk_size);
    }
  }

  sync_timer.resume();
  RETURN_NOT_OK(appendable->Sync());
  sync_timer.stop();

  file_download_timer.stop();

  const auto total_bytes = rate_limiter->total_bytes();
  LOG_WITH_PREFIX(INFO) << std::fixed << std::setprecision(3)
    << "Downloaded file: " << data_id.file_name()
    << "; Stats: Total time: " << file_download_timer.elapsed().wall_millis() << " ms"
    << ", iterations: " << iterations
    << ", Transmission rate: " << rate_limiter->GetRate()
    << ", RateLimiter total time slept: " << rate_limiter->total_time_slept().ToMilliseconds()
    << " ms, Total bytes: " << total_bytes
    << ", CRC/verify rate: " << (total_bytes / verify_data_timer.elapsed().wall_millis())
    << " bytes/msec (total_ms: " << verify_data_timer.elapsed().wall_millis()
    << "), Append rate " << (total_bytes / append_data_timer.elapsed().wall_millis())
    << " bytes/msec (total_ms: " << append_data_timer.elapsed().wall_millis()
    << "), File sync time " << sync_timer.elapsed().wall_millis() << "ms";

  return Status::OK();
}

Status RemoteBootstrapFileDownloader::VerifyData(uint64_t offset, const DataChunkPB& chunk) {
  // Verify the offset is what we expected.
  if (offset != chunk.offset()) {
    return STATUS_FORMAT(
        InvalidArgument, "Offset did not match what was asked for $0 vs $1",
        offset, chunk.offset());
  }

  // Verify the checksum.
  uint32_t crc32 = crc::Crc32c(chunk.data().data(), chunk.data().length());
  if (PREDICT_FALSE(crc32 != chunk.crc32())) {
    return STATUS_FORMAT(
        Corruption, "CRC32 does not match at offset $0 size $1: $2 vs $3",
        offset, chunk.data().size(), crc32, chunk.crc32());
  }
  return Status::OK();
}

// Enhance a RemoteError Status message with additional details from the remote.
Status UnwindRemoteError(const Status& status, const rpc::RpcController& controller) {
  if (!status.IsRemoteError()) {
    return status;
  }
  return ExtractRemoteError(*controller.error_response(), status);
}

} // namespace tserver
} // namespace yb
