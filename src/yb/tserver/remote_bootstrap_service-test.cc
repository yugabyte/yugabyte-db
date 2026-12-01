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

#include <future>
#include <limits>

#include "yb/util/flags.h"

#include "yb/common/wire_protocol.h"

#include "yb/consensus/log_anchor_registry.h"
#include "yb/consensus/log_reader.h"
#include "yb/consensus/log_util.h"
#include "yb/consensus/metadata.pb.h"
#include "yb/consensus/opid_util.h"

#include "yb/rpc/messenger.h"
#include "yb/rpc/rpc_controller.h"
#include "yb/rpc/rpc_header.pb.h"

#include "yb/tserver/mini_tablet_server.h"
#include "yb/tserver/remote_bootstrap-test-base.h"
#include "yb/tserver/remote_bootstrap.pb.h"
#include "yb/tserver/remote_bootstrap.proxy.h"
#include "yb/tserver/remote_bootstrap_session.h"

#include "yb/util/crc.h"
#include "yb/util/env_util.h"
#include "yb/util/format.h"
#include "yb/util/logging_test_util.h"
#include "yb/util/monotime.h"
#include "yb/util/stopwatch.h"
#include "yb/util/test_util.h"

using std::string;
using std::vector;

#define ASSERT_REMOTE_ERROR(status, err, code, str) \
    ASSERT_NO_FATALS(AssertRemoteError(status, err, code, str))

DECLARE_uint64(remote_bootstrap_idle_timeout_ms);
DECLARE_uint64(remote_bootstrap_timeout_poll_period_ms);

DECLARE_int32(remote_bootstrap_begin_session_timeout_ms);
DECLARE_int32(rbs_init_max_number_of_retries);

DECLARE_bool(TEST_pause_create_checkpoint);

namespace yb {
namespace tserver {

using env_util::ReadFully;
using log::ReadableLogSegment;
using rpc::ErrorStatusPB;
using rpc::RpcController;

class RemoteBootstrapServiceTest : public RemoteBootstrapTest {
 public:
  RemoteBootstrapServiceTest() {
    // Poll for session expiration every 10 ms for the session timeout test.
    ANNOTATE_UNPROTECTED_WRITE(FLAGS_remote_bootstrap_timeout_poll_period_ms) = 10;
  }

 protected:
  void SetUp() override {
    RemoteBootstrapTest::SetUp();
    remote_bootstrap_proxy_.reset(
        new RemoteBootstrapServiceProxy(
            proxy_cache_.get(), HostPort::FromBoundEndpoint(mini_server_->bound_rpc_addr())));
  }

  Status DoBeginRemoteBootstrapSession(const string& tablet_id,
                                       const string& requestor_uuid,
                                       BeginRemoteBootstrapSessionResponsePB* resp,
                                       RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    BeginRemoteBootstrapSessionRequestPB req;
    req.set_tablet_id(tablet_id);
    req.set_requestor_uuid(requestor_uuid);
    return UnwindRemoteError(
        remote_bootstrap_proxy_->BeginRemoteBootstrapSession(req, resp, controller), controller);
  }

  Status DoBeginValidRemoteBootstrapSession(
      string* session_id,
      tablet::RaftGroupReplicaSuperBlockPB* superblock = nullptr,
      uint64_t* idle_timeout_millis = nullptr,
      uint64_t* first_sequence_number = nullptr) {
    BeginRemoteBootstrapSessionResponsePB resp;
    RpcController controller;
    RETURN_NOT_OK(DoBeginRemoteBootstrapSession(GetTabletId(), GetLocalUUID(), &resp, &controller));
    *session_id = resp.session_id();
    if (superblock) {
      *superblock = resp.superblock();
    }
    if (idle_timeout_millis) {
      *idle_timeout_millis = resp.session_idle_timeout_millis();
    }
    if (first_sequence_number) {
      *first_sequence_number = resp.first_wal_segment_seqno();
    }
    return Status::OK();
  }

  Status DoCheckSessionActive(const string& session_id,
                              CheckRemoteBootstrapSessionActiveResponsePB* resp,
                              RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    CheckRemoteBootstrapSessionActiveRequestPB req;
    req.set_session_id(session_id);
    return UnwindRemoteError(
        remote_bootstrap_proxy_->CheckRemoteBootstrapSessionActive(req, resp, controller),
        controller);
  }

  Status DoFetchData(const string& session_id, const DataIdPB& data_id,
                     uint64_t* offset, int64_t* max_length,
                     FetchDataResponsePB* resp,
                     RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    FetchDataRequestPB req;
    req.set_session_id(session_id);
    req.mutable_data_id()->CopyFrom(data_id);
    if (offset) {
      req.set_offset(*offset);
    }
    if (max_length) {
      req.set_max_length(*max_length);
    }
    return UnwindRemoteError(
        remote_bootstrap_proxy_->FetchData(req, resp, controller), controller);
  }

  Status DoRegisterLogAnchor(const string& owner_info, int64_t log_index,
                             RegisterLogAnchorResponsePB* resp, RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    RegisterLogAnchorRequestPB req;
    req.set_owner_info(owner_info);
    req.set_tablet_id(GetTabletId());
    req.mutable_op_id()->set_term(-1);
    req.mutable_op_id()->set_index(log_index);
    return UnwindRemoteError(
        remote_bootstrap_proxy_->RegisterLogAnchor(req, resp, controller), controller);
  }

  Status DoUpdateLogAnchor(const string& owner_info, int64_t log_index,
                            UpdateLogAnchorResponsePB* resp, RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    UpdateLogAnchorRequestPB req;
    req.set_owner_info(owner_info);
    req.mutable_op_id()->set_term(-1);
    req.mutable_op_id()->set_index(log_index);
    return UnwindRemoteError(
        remote_bootstrap_proxy_->UpdateLogAnchor(req, resp, controller), controller);
  }

  Status DoEndRemoteBootstrapSession(const string& session_id, bool is_success,
                                     const Status* error_msg,
                                     EndRemoteBootstrapSessionResponsePB* resp,
                                     RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    EndRemoteBootstrapSessionRequestPB req;
    req.set_session_id(session_id);
    req.set_is_success(is_success);
    if (error_msg) {
      StatusToPB(*error_msg, req.mutable_error());
    }
    return UnwindRemoteError(
        remote_bootstrap_proxy_->EndRemoteBootstrapSession(req, resp, controller), controller);
  }

  Status DoEndRemoteBootstrapSessionOfRequestor(
      const string& session_id, const string& requestor_uuid, const string& tablet_id,
      RpcController* controller) {
    controller->set_timeout(MonoDelta::FromSeconds(1.0));
    EndRemoteBootstrapSessionRequestPB req;
    req.set_session_id(session_id);
    req.set_is_success(false);
    req.set_requestor_uuid(requestor_uuid);
    req.set_tablet_id(tablet_id);
    EndRemoteBootstrapSessionResponsePB resp;
    return UnwindRemoteError(
        remote_bootstrap_proxy_->EndRemoteBootstrapSession(req, &resp, controller), controller);
  }

  Result<bool> IsSessionActive(const string& session_id) {
    CheckRemoteBootstrapSessionActiveResponsePB resp;
    RpcController controller;
    RETURN_NOT_OK(DoCheckSessionActive(session_id, &resp, &controller));
    return resp.session_is_active();
  }

  // Decode the remote error into a Status object.
  Status ExtractRemoteError(const ErrorStatusPB* remote_error) {
    const RemoteBootstrapErrorPB& error =
        remote_error->GetExtension(RemoteBootstrapErrorPB::remote_bootstrap_error_ext);
    return StatusFromPB(error.status());
  }

  // Enhance a RemoteError Status message with additional details from the remote.
  Status UnwindRemoteError(Status status, const RpcController* controller) {
    if (!status.IsRemoteError()) {
      return status;
    }
    Status remote_error = ExtractRemoteError(controller->error_response());
    return status.CloneAndPrepend(remote_error.ToString());
  }

  void AssertRemoteError(Status status, const ErrorStatusPB* remote_error,
                         const RemoteBootstrapErrorPB::Code app_code,
                         const string& status_code_string) {
    ASSERT_TRUE(status.IsRemoteError()) << "Unexpected status code: " << status.ToString()
                                        << ", app code: "
                                        << RemoteBootstrapErrorPB::Code_Name(app_code)
                                        << ", status code string: " << status_code_string;
    const Status app_status = ExtractRemoteError(remote_error);
    const RemoteBootstrapErrorPB& error =
        remote_error->GetExtension(RemoteBootstrapErrorPB::remote_bootstrap_error_ext);
    ASSERT_EQ(app_code, error.code()) << error.ShortDebugString();
    ASSERT_EQ(status_code_string, app_status.CodeAsString()) << app_status.ToString();
    LOG(INFO) << app_status.ToString();
  }

  // Wrap given file name in the protobuf format suitable for a FetchData() call.
  static DataIdPB AsDataTypeId(const string& file_name) {
    DataIdPB data_id;
    data_id.set_type(DataIdPB::ROCKSDB_FILE);
    data_id.set_file_name(file_name);
    return data_id;
  }

  std::unique_ptr<RemoteBootstrapServiceProxy> remote_bootstrap_proxy_;
};

// When a destination retries an RBS against the same source after a failed/abandoned attempt,
// BeginRemoteBootstrapSession on the source produces a new session id and must evict the prior
// session for the same (requestor_uuid, tablet_id). Otherwise the prior RemoteBootstrapSession
// keeps its source-side log anchor (RemoteBootstrapSession::log_anchor_) registered on the source
// tablet's LogAnchorRegistry, dragging GetEarliestNeededLogIndex down and defeating the
// GC-eligible boundary InitBootstrapSession now computes (D52827).
TEST_F(RemoteBootstrapServiceTest, TestPruneStaleRemoteBootstrapSessions) {
  string old_session_id;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&old_session_id));

  // MonoTime::ToString uses millisecond precision (%.3fs), so two BeginRBS calls fired in the
  // same millisecond would collide on session_id and skip the prune path. A short sleep is
  // sufficient to guarantee distinct suffixes.
  SleepFor(MonoDelta::FromMilliseconds(2));

  string new_session_id;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&new_session_id));
  ASSERT_NE(old_session_id, new_session_id)
      << "BeginRBS produced identical session ids; test cannot distinguish old from new";

  // The old session must have been pruned synchronously by the second BeginRBS. Confirm it via
  // EndRemoteBootstrapSession surfacing NO_SESSION on the now-evicted id.
  EndRemoteBootstrapSessionResponsePB end_old_resp;
  RpcController end_old_ctl;
  Status old_end_status = DoEndRemoteBootstrapSession(
      old_session_id, /*is_success=*/false, /*error_msg=*/nullptr, &end_old_resp, &end_old_ctl);
  ASSERT_REMOTE_ERROR(
      old_end_status, end_old_ctl.error_response(), RemoteBootstrapErrorPB::NO_SESSION,
      STATUS(NotFound, "").CodeAsString());

  // The new session is the only survivor; EndRemoteBootstrapSession on it succeeds.
  EndRemoteBootstrapSessionResponsePB end_new_resp;
  RpcController end_new_ctl;
  ASSERT_OK(DoEndRemoteBootstrapSession(
      new_session_id, /*is_success=*/false, /*error_msg=*/nullptr, &end_new_resp, &end_new_ctl));
}

// Verifies the leader-side prune of log_anchors_map_ also fires from the BeginRBS path, not just
// from RegisterLogAnchor. Without this, the corner case where a prior RBS attempt picked a
// follower (S != L), registered a remote anchor on the leader, then failed, would leave that
// anchor on the leader. The destination's retry, choosing the leader directly (S == L), never
// sends a RegisterLogAnchor RPC, so the existing prune would never fire.
TEST_F(RemoteBootstrapServiceTest, TestBeginRBSPrunesStaleRemoteLogAnchor) {
  auto log_reader = ASSERT_RESULT(tablet_peer_->log()->GetLogReader());
  int64_t min_index = log_reader->GetMinReplicateIndex();
  if (min_index < 0) {
    min_index = tablet_peer_->log()->GetMinReplicateIndex();
  }
  ASSERT_GE(min_index, 0);

  const string& requestor = GetLocalUUID();
  const string& tablet_id = GetTabletId();
  // Manually register a remote log anchor under the (requestor, tablet) tuple, mimicking what
  // an S != L source's RemoteBootstrapAnchorClient would have done on the leader before a prior
  // RBS attempt aborted.
  const string stale_owner =
      Format("$0-$1-$2", requestor, tablet_id, "1000.000s");
  RegisterLogAnchorResponsePB reg_resp;
  RpcController reg_ctl;
  ASSERT_OK(DoRegisterLogAnchor(stale_owner, min_index, &reg_resp, &reg_ctl));

  // Now retry RBS, this time with the leader as the source. CreateRemoteSession should prune
  // the stale leader-side anchor even though no RegisterLogAnchor RPC arrives.
  string new_session_id;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&new_session_id));

  // Confirm the stale anchor is gone: UpdateLogAnchor on the old owner_info now surfaces
  // NO_SESSION on the now-evicted entry.
  UpdateLogAnchorResponsePB upd_resp;
  RpcController upd_ctl;
  Status stale_update_status = DoUpdateLogAnchor(stale_owner, min_index, &upd_resp, &upd_ctl);
  ASSERT_REMOTE_ERROR(
      stale_update_status, upd_ctl.error_response(), RemoteBootstrapErrorPB::NO_SESSION,
      STATUS(IllegalState, "").CodeAsString());

  // The new session is the only survivor.
  EndRemoteBootstrapSessionResponsePB end_resp;
  RpcController end_ctl;
  ASSERT_OK(DoEndRemoteBootstrapSession(
      new_session_id, /*is_success=*/false, /*error_msg=*/nullptr, &end_resp, &end_ctl));
}

// An End whose session id matches no session ends the sessions of its requestor on its tablet.
TEST_F(RemoteBootstrapServiceTest, TestEndSessionsOfRequestor) {
  string session_id;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id));

  for (const auto& [requestor_uuid, tablet_id] : {
           std::pair<string, string>("other-requestor", GetTabletId()),
           std::pair<string, string>(GetLocalUUID(), "other-tablet")}) {
    RpcController controller;
    ASSERT_REMOTE_ERROR(
        DoEndRemoteBootstrapSessionOfRequestor("", requestor_uuid, tablet_id, &controller),
        controller.error_response(), RemoteBootstrapErrorPB::NO_SESSION,
        STATUS(NotFound, "").CodeAsString());
    ASSERT_TRUE(ASSERT_RESULT(IsSessionActive(session_id)));
  }

  {
    RpcController controller;
    ASSERT_OK(DoEndRemoteBootstrapSessionOfRequestor(
        "", GetLocalUUID(), GetTabletId(), &controller));
    ASSERT_FALSE(ASSERT_RESULT(IsSessionActive(session_id)));
  }

  // An exact session id ends that session as before.
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id));
  {
    RpcController controller;
    ASSERT_OK(DoEndRemoteBootstrapSessionOfRequestor(
        session_id, "other-requestor", "other-tablet", &controller));
    ASSERT_FALSE(ASSERT_RESULT(IsSessionActive(session_id)));
  }
  {
    EndRemoteBootstrapSessionResponsePB resp;
    RpcController controller;
    ASSERT_REMOTE_ERROR(
        DoEndRemoteBootstrapSession(session_id, false, nullptr, &resp, &controller),
        controller.error_response(), RemoteBootstrapErrorPB::NO_SESSION,
        STATUS(NotFound, "").CodeAsString());
  }
}

// Test beginning and ending a remote bootstrap session.
TEST_F(RemoteBootstrapServiceTest, TestSimpleBeginEndSession) {
  string session_id;
  tablet::RaftGroupReplicaSuperBlockPB superblock;
  uint64_t idle_timeout_millis;
  uint64_t first_segment_seqno;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id,
                                               &superblock,
                                               &idle_timeout_millis,
                                               &first_segment_seqno));
  // Basic validation of returned params.
  ASSERT_FALSE(session_id.empty());
  ASSERT_EQ(FLAGS_remote_bootstrap_idle_timeout_ms, idle_timeout_millis);
  ASSERT_TRUE(superblock.IsInitialized());
  ASSERT_EQ(1, first_segment_seqno);

  EndRemoteBootstrapSessionResponsePB resp;
  RpcController controller;
  ASSERT_OK(DoEndRemoteBootstrapSession(session_id, true, nullptr, &resp, &controller));
}

// Test starting two sessions. The current implementation will silently only create one.
TEST_F(RemoteBootstrapServiceTest, TestBeginTwice) {
  // Second time through should silently succeed.
  for (int i = 0; i < 2; i++) {
    string session_id;
    ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id));
    ASSERT_FALSE(session_id.empty());
  }
}

// Test bad session id error condition.
TEST_F(RemoteBootstrapServiceTest, TestInvalidSessionId) {
  vector<string> bad_session_ids;
  bad_session_ids.push_back("hodor");
  bad_session_ids.push_back(GetLocalUUID());

  // Fetch a block for a non-existent session.
  for (const string& session_id : bad_session_ids) {
    FetchDataResponsePB resp;
    RpcController controller;
    DataIdPB data_id;
    data_id.set_type(DataIdPB::LOG_SEGMENT);
    data_id.set_wal_segment_seqno(1);
    Status status = DoFetchData(session_id, data_id, nullptr, nullptr, &resp, &controller);
    ASSERT_REMOTE_ERROR(status, controller.error_response(), RemoteBootstrapErrorPB::NO_SESSION,
                        STATUS(NotFound, "").CodeAsString());
  }

  // End a non-existent session.
  for (const string& session_id : bad_session_ids) {
    EndRemoteBootstrapSessionResponsePB resp;
    RpcController controller;
    Status status = DoEndRemoteBootstrapSession(session_id, true, nullptr, &resp, &controller);
    ASSERT_REMOTE_ERROR(status, controller.error_response(), RemoteBootstrapErrorPB::NO_SESSION,
                        STATUS(NotFound, "").CodeAsString());
  }
}

// Test bad tablet id error condition.
TEST_F(RemoteBootstrapServiceTest, TestInvalidTabletId) {
  BeginRemoteBootstrapSessionResponsePB resp;
  RpcController controller;
  Status status =
      DoBeginRemoteBootstrapSession("some-unknown-tablet", GetLocalUUID(), &resp, &controller);
  ASSERT_REMOTE_ERROR(status, controller.error_response(), RemoteBootstrapErrorPB::TABLET_NOT_FOUND,
                      STATUS(NotFound, "").CodeAsString());
}

// Test DataIdPB validation.
TEST_F(RemoteBootstrapServiceTest, TestInvalidBlockOrOpId) {
  string session_id;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id));

  // Invalid Segment Sequence Number for log fetch.
  {
    FetchDataResponsePB resp;
    RpcController controller;
    DataIdPB data_id;
    data_id.set_type(DataIdPB::LOG_SEGMENT);
    data_id.set_wal_segment_seqno(31337);
    Status status = DoFetchData(session_id, data_id, nullptr, nullptr, &resp, &controller);
    ASSERT_REMOTE_ERROR(status, controller.error_response(),
                        RemoteBootstrapErrorPB::WAL_SEGMENT_NOT_FOUND,
                        STATUS(NotFound, "").CodeAsString());
  }

  // Invalid file name for rocksdb file fetch.
  {
    FetchDataResponsePB resp;
    RpcController controller;
    DataIdPB data_id;
    data_id.set_type(DataIdPB::ROCKSDB_FILE);
    data_id.set_file_name("random_file_name");
    Status status = DoFetchData(session_id, data_id, nullptr, nullptr, &resp, &controller);
    ASSERT_REMOTE_ERROR(status, controller.error_response(),
                        RemoteBootstrapErrorPB::ROCKSDB_FILE_NOT_FOUND,
                        STATUS(NotFound, "").CodeAsString());
  }

  // Empty data type id (no Segment Sequence Number and no RocksDB file);
  {
    FetchDataResponsePB resp;
    RpcController controller;
    DataIdPB data_id;
    data_id.set_type(DataIdPB::LOG_SEGMENT);
    Status status = DoFetchData(session_id, data_id, nullptr, nullptr, &resp, &controller);
    ASSERT_REMOTE_ERROR(status, controller.error_response(),
                        RemoteBootstrapErrorPB::INVALID_REMOTE_BOOTSTRAP_REQUEST,
                        STATUS(InvalidArgument, "").CodeAsString());
  }

  // Both RocksDB file and Segment Sequence Number in the same "union" PB (illegal).
  {
    FetchDataResponsePB resp;
    RpcController controller;
    DataIdPB data_id;
    data_id.set_type(DataIdPB::LOG_SEGMENT);
    data_id.set_wal_segment_seqno(0);
    data_id.set_file_name("dummy_file_name");
    Status status = DoFetchData(session_id, data_id, nullptr, nullptr, &resp, &controller);
    ASSERT_REMOTE_ERROR(status, controller.error_response(),
                        RemoteBootstrapErrorPB::INVALID_REMOTE_BOOTSTRAP_REQUEST,
                        STATUS(InvalidArgument, "").CodeAsString());
  }
}

// Test that we are able to fetch log segments.
TEST_F(RemoteBootstrapServiceTest, TestFetchLog) {
  string session_id;
  tablet::RaftGroupReplicaSuperBlockPB superblock;
  uint64_t idle_timeout_millis;
  uint64_t segment_seqno;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id,
                                               &superblock,
                                               &idle_timeout_millis,
                                               &segment_seqno));

  ASSERT_EQ(1, segment_seqno);

  // Fetch the remote data.
  FetchDataResponsePB resp;
  RpcController controller;
  DataIdPB data_id;
  data_id.set_type(DataIdPB::LOG_SEGMENT);
  data_id.set_wal_segment_seqno(segment_seqno);
  ASSERT_OK(DoFetchData(session_id, data_id, nullptr, nullptr, &resp, &controller));

  // Fetch the local data.
  log::SegmentSequence local_segments;
  ASSERT_OK(ASSERT_RESULT(tablet_peer_->log()->GetLogReader())
      ->GetSegmentsSnapshot(&local_segments));

  uint64_t first_seg_seqno = (*local_segments.begin())->header().sequence_number();


  ASSERT_EQ(segment_seqno, first_seg_seqno)
      << "Expected equal sequence numbers: " << segment_seqno
      << " and " << first_seg_seqno;
  const scoped_refptr<ReadableLogSegment>& segment = ASSERT_RESULT(local_segments.front());
  faststring scratch;
  int64_t size = ASSERT_RESULT(segment->readable_file_checkpoint()->Size());
  scratch.resize(size);
  Slice slice;
  ASSERT_OK(ReadFully(segment->readable_file_checkpoint().get(), 0, size, &slice, scratch.data()));

  AssertDataEqual(slice.data(), slice.size(), resp.chunk());
}

// Test that the remote bootstrap session timeout works properly.
TEST_F(RemoteBootstrapServiceTest, TestSessionTimeout) {
  // This flag should be seen by the service due to TSO.
  // We have also reduced the timeout polling frequency in SetUp().
  // Expire the session almost immediately.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_remote_bootstrap_idle_timeout_ms) = 1;

  // Start session.
  string session_id;
  ASSERT_OK(DoBeginValidRemoteBootstrapSession(&session_id));

  MonoTime start_time = MonoTime::Now();
  CheckRemoteBootstrapSessionActiveResponsePB resp;

  do {
    RpcController controller;
    ASSERT_OK(DoCheckSessionActive(session_id, &resp, &controller));
    if (!resp.session_is_active()) {
      break;
    }
    SleepFor(MonoDelta::FromMilliseconds(1)); // 1 ms
  } while (MonoTime::Now().GetDeltaSince(start_time).ToSeconds() < 10);

  ASSERT_FALSE(resp.session_is_active()) << "Remote bootstrap session did not time out!";
}

// Test that when a BeginRemoteBootstrapSession RPC holds the checkpoint lock,
// a subsequent BeginRemoteBootstrapSession RPC call fails to acquire the lock.
// This tests the RPC-level behavior when checkpoint lock contention occurs.
TEST_F(RemoteBootstrapServiceTest, TestBeginRBSCheckpointLockContention) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;

  // Set up log waiter to detect when first RPC acquires the lock and starts sleeping.
  StringWaiterLogSink log_waiter("Pausing due to flag TEST_pause_create_checkpoint");

  // Start first RPC call in a separate thread - it will acquire the lock and sleep.
  // Use a longer timeout so the RPC doesn't timeout before the sleep completes.
  auto first_rpc_future = std::async(std::launch::async, [this]() {
    BeginRemoteBootstrapSessionResponsePB resp;
    RpcController controller;
    controller.set_timeout(MonoDelta::FromSeconds(30));
    BeginRemoteBootstrapSessionRequestPB req;
    req.set_tablet_id(GetTabletId());
    req.set_requestor_uuid(GetLocalUUID());
    return UnwindRemoteError(
        remote_bootstrap_proxy_->BeginRemoteBootstrapSession(req, &resp, &controller), &controller);
  });

  // Wait for first RPC to acquire the lock and start sleeping.
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(10)));

  // Now try to make a second RPC call - it should fail to acquire the lock with try_lock.
  BeginRemoteBootstrapSessionResponsePB resp;
  RpcController controller;
  Status second_rpc_status = DoBeginRemoteBootstrapSession(
      GetTabletId(), GetLocalUUID(), &resp, &controller);

  // Verify the second RPC failed with RemoteError status.
  ASSERT_TRUE(second_rpc_status.IsRemoteError())
      << "Expected RemoteError status, got: " << second_rpc_status;
  ASSERT_STR_CONTAINS(second_rpc_status.ToString(), "Internal error");
  ASSERT_STR_CONTAINS(second_rpc_status.ToString(),
                      "Unable to acquire checkpoint lock");

  // Release the lock and wait for first RPC to complete.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  Status first_rpc_status = first_rpc_future.get();
  ASSERT_OK(first_rpc_status);
}

// Test that when a BeginRemoteBootstrapSession RPC times out while holding
// the checkpoint lock, the RPC returns a timeout status.
// This simulates the scenario where:
// 1. First RPC acquires checkpoint lock and takes longer than RPC timeout (sleeps)
// 2. Client times out on first RPC
// 3. Second RPC sent now fails to acquire the lock and returns RemoteError
//    if sleep of step 1 is still in progress (lock is still held).
// 4. Once the sleep of step 1 completes, the second RPC should succeed.
TEST_F(RemoteBootstrapServiceTest, TestBeginRBSRPCTimeoutWithCheckpointLock) {
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = true;

  const auto kRPCTimeoutSec = 5;

  // Start first RPC call - it will acquire the lock and sleep indefinitely,
  // but the RPC timeout is 5 seconds, so it should timeout.
  BeginRemoteBootstrapSessionResponsePB resp;
  RpcController controller;
  controller.set_timeout(MonoDelta::FromSeconds(kRPCTimeoutSec));
  Status first_rpc_status = DoBeginRemoteBootstrapSession(
      GetTabletId(), GetLocalUUID(), &resp, &controller);

  // Verify the first RPC timed out.
  LOG(INFO) << "First RPC status: " << first_rpc_status.ToString();
  ASSERT_TRUE(first_rpc_status.IsTimedOut() || first_rpc_status.IsRemoteError())
      << "Expected TimedOut or RemoteError status, got: " << first_rpc_status;
  ASSERT_STR_CONTAINS(first_rpc_status.ToString(), "Timed out");

  // The server-side thread is still holding the lock. A second RPC should fail with contention.
  BeginRemoteBootstrapSessionResponsePB resp2;
  RpcController controller2;
  Status second_rpc_status = DoBeginRemoteBootstrapSession(
      GetTabletId(), GetLocalUUID(), &resp2, &controller2);

  LOG(INFO) << "Second RPC status after first RPC timed out: " << second_rpc_status.ToString();
  ASSERT_TRUE(second_rpc_status.IsRemoteError())
      << "Expected RemoteError, got: " << second_rpc_status;
  ASSERT_STR_CONTAINS(second_rpc_status.ToString(), "Internal error");
  ASSERT_STR_CONTAINS(second_rpc_status.ToString(), "Unable to acquire checkpoint lock");

  // Set up a log waiter to detect when the checkpoint is created (=> lock released).
  StringWaiterLogSink log_waiter("Checkpoint created in");

  // Reset the flag to unblock the server-side thread and let it create the checkpoint.
  ANNOTATE_UNPROTECTED_WRITE(FLAGS_TEST_pause_create_checkpoint) = false;
  ASSERT_OK(log_waiter.WaitFor(MonoDelta::FromSeconds(10)));

  // Now a third RPC should succeed.
  BeginRemoteBootstrapSessionResponsePB resp3;
  RpcController controller3;
  Status third_rpc_status = DoBeginRemoteBootstrapSession(
      GetTabletId(), GetLocalUUID(), &resp3, &controller3);
  LOG(INFO) << "Third RPC status: " << third_rpc_status.ToString();
  ASSERT_OK(third_rpc_status);
}

} // namespace tserver
} // namespace yb
