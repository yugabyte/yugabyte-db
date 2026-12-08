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
// ------------------------------------------------------------------------------------------------
// io_uring-backed event loop.
// ------------------------------------------------------------------------------------------------
//
// The RPC layer's Stream I/O is readiness-based (wait until a socket is readable/writable, then do
// recv()/writev()). This backend preserves that model but sources readiness from io_uring instead
// of epoll/libev:
//
//   * IoWatcher / AsyncWatcher: a one-shot IORING_OP_POLL_ADD is submitted for the fd. When it
//     completes, we translate the returned poll mask into kEvent* flags and invoke the callback,
//     then re-arm (a fresh POLL_ADD) to emulate libev's level-triggered "stays armed" behavior.
//     UpdateEvents() cancels the outstanding poll (POLL_REMOVE) and arms a new one with the new
//     mask.
//
//   * Cross-thread wakeup (AsyncWatcher::Send): backed by an eventfd. Send() writes 8 bytes to the
//     eventfd from any thread (never touching the io_uring SQ, which is single-producer). The loop
//     polls the eventfd for readability and drains it on wakeup.
//
//   * Timers: kept in a userspace min-deadline multimap on the loop thread. Each iteration computes
//     the time to the nearest deadline and passes it to io_uring_wait_cqe_timeout so the loop wakes
//     when the next timer is due; due timers are fired at the top of the next iteration.
//
// Completion / lifetime safety: every submitted poll gets a monotonically increasing id used as the
// SQE user_data and recorded in `ops_`. The id is erased from `ops_` when the poll is cancelled or
// completes. A completion whose id is no longer in `ops_` (a cancelled/stale poll) is ignored, so a
// poll completion can never dereference a destroyed watcher. user_data 0 marks POLL_REMOVE ops and
// LIBURING_UDATA_TIMEOUT marks the internal wait timeout; both are ignored on reap.

#include "yb/rpc/uring_event_loop.h"

#include <liburing.h>
#include <poll.h>
#include <sched.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>

#include "yb/util/async_io.h"
#include "yb/util/errno.h"
#include "yb/util/flags.h"
#include "yb/util/logging.h"
#include "yb/util/status_format.h"

DEFINE_RUNTIME_uint32(rpc_io_uring_entries, 4096,
    "Number of submission/completion queue entries for each io_uring RPC event loop ring.");

DEFINE_NON_RUNTIME_bool(rpc_io_uring_coop_taskrun, true,
    "Create io_uring event loops with IORING_SETUP_COOP_TASKRUN, so that completions do not "
    "interrupt a running reactor. Ignored by kernels that do not support it.");

DEFINE_test_flag(bool, rpc_fail_io_uring_init, false,
    "Fail io_uring ring creation with EPERM, as under kernel.io_uring_disabled.");

namespace yb {
namespace rpc {

namespace {

using SteadyClock = std::chrono::steady_clock;

// user_data sentinel that is never a real op id (ids start at 1). Marks POLL_REMOVE ops.
constexpr uint64_t kIgnoreUserData = 0;

unsigned PollMaskFromEvents(int events) {
  unsigned mask = 0;
  if (events & kEventRead) {
    mask |= POLLIN;
  }
  if (events & kEventWrite) {
    mask |= POLLOUT;
  }
  return mask;
}

int EventsFromPollResult(int res) {
  if (res < 0) {
    // A genuine poll error on a still-valid watcher (cancelled polls are filtered out earlier by
    // the ops_ lookup, so this is not -ECANCELED for something we still care about).
    return kEventError;
  }
  int events = 0;
  if (res & (POLLIN | POLLERR | POLLHUP)) {
    events |= kEventRead;
  }
  if (res & (POLLOUT | POLLERR | POLLHUP)) {
    events |= kEventWrite;
  }
  if (events == 0 && (res & POLLNVAL)) {
    events |= kEventError;
  }
  return events;
}

class UringEventLoop : public EventLoop, public AsyncIoBackend {
 public:
  UringEventLoop() {
    if (FLAGS_TEST_rpc_fail_io_uring_init) {
      init_rc_ = -EPERM;
    } else {
      // Without COOP_TASKRUN, a completion raised on another CPU interrupts the running shard with
      // an IPI to run its task work. With it, the work waits until the shard enters io_uring;
      // TASKRUN_FLAG makes the non-blocking peek in Reap enter when work is waiting. Kernels
      // before 5.19 reject the flags with EINVAL.
      init_rc_ = -EINVAL;
      if (FLAGS_rpc_io_uring_coop_taskrun) {
        init_rc_ = io_uring_queue_init(
            FLAGS_rpc_io_uring_entries, &ring_,
            IORING_SETUP_COOP_TASKRUN | IORING_SETUP_TASKRUN_FLAG);
      }
      if (init_rc_ == -EINVAL) {
        init_rc_ = io_uring_queue_init(FLAGS_rpc_io_uring_entries, &ring_, 0 /* flags */);
      }
    }
    ring_initialized_ = init_rc_ == 0;
  }

  // 0, or the negated errno of io_uring_queue_init (e.g. EPERM under kernel.io_uring_disabled).
  int init_rc() const { return init_rc_; }

  ~UringEventLoop() {
    if (ring_initialized_) {
      io_uring_queue_exit(&ring_);
    }
  }

  void Run() override;
  void Break() override { stop_ = true; }

  std::unique_ptr<IoWatcher> CreateIoWatcher(EventCallback callback) override;
  std::unique_ptr<TimerWatcher> CreateTimerWatcher(EventCallback callback) override;
  std::unique_ptr<AsyncWatcher> CreateAsyncWatcher(EventCallback callback) override;

  void SetBusyCallbacks(
      std::function<void()> on_release, std::function<void()> on_acquire) override {
    on_release_ = std::move(on_release);
    on_acquire_ = std::move(on_acquire);
  }

  const char* BackendName() const override { return "io_uring"; }

  void SetPreBlockHook(std::function<bool()> hook) override { pre_block_hook_ = std::move(hook); }

  AsyncIoBackend* async_io() override { return this; }

  // Applied at the loop's next submission.
  Status SetIoWorkerAffinityToCurrentThread() override {
    CPU_ZERO(&iowq_aff_);
    if (sched_getaffinity(0, sizeof(iowq_aff_), &iowq_aff_) != 0) {
      return STATUS_FROM_ERRNO("sched_getaffinity", errno);
    }
    iowq_aff_pending_ = true;
    return Status::OK();
  }

  void Submit(AsyncIoRequest* request) override;

  // ----------------------------------------------------------------------------------------------
  // Poll-based readiness watcher, shared by the io and async watchers. Its address is what we store
  // in ops_ / SQE user_data, so completion dispatch always goes through this exact subobject.
  // ----------------------------------------------------------------------------------------------
  class PollWatcher {
   public:
    PollWatcher(UringEventLoop* loop, EventCallback callback)
        : loop_(loop), callback_(std::move(callback)) {}

    virtual ~PollWatcher() = default;

    // Invoked by the loop when this watcher's outstanding poll completes.
    void OnCompletion(int events) {
      armed_ = false;  // the one-shot poll has been consumed (id already erased by the loop)
      OnReadyDrain();
      if (!active_) {
        return;
      }
      callback_(events);
      // Re-arm to keep watching, unless the callback stopped us or already re-armed via a mask
      // change. This reproduces libev's "watcher stays armed" (level-triggered) semantics.
      if (active_ && !armed_) {
        Arm();
      }
    }

   protected:
    // Hook run before the callback on completion. Used by the async watcher to drain its eventfd.
    virtual void OnReadyDrain() {}

    void DoStart(int fd, int events) {
      fd_ = fd;
      events_ = events;
      active_ = true;
      Arm();
    }

    void DoUpdateEvents(int events) {
      if (!active_) {
        return;
      }
      // TcpStream updates the mask after every send, mostly to the same value: an armed poll
      // already watches it, and re-arming would cost a cancel and an add.
      if (armed_ && events == events_) {
        return;
      }
      events_ = events;
      // Cancel the outstanding poll (if any) and arm a fresh one for the new mask.
      if (armed_) {
        loop_->CancelPoll(op_id_);
        armed_ = false;
      }
      Arm();
    }

    void DoStop() {
      active_ = false;
      if (armed_) {
        loop_->CancelPoll(op_id_);
        armed_ = false;
      }
    }

    bool is_active() const { return active_; }

    int fd_ = -1;

   private:
    void Arm() {
      op_id_ = loop_->SubmitPoll(fd_, events_, this);
      armed_ = true;
    }

    UringEventLoop* loop_;
    EventCallback callback_;
    int events_ = 0;
    bool active_ = false;
    bool armed_ = false;
    uint64_t op_id_ = 0;
  };

 private:
  class UringTimerWatcher;  // Defined below; needed by the TimerMap alias.
  using TimerMap = std::multimap<SteadyClock::time_point, UringTimerWatcher*>;

  class UringIoWatcher : public IoWatcher, public PollWatcher {
   public:
    UringIoWatcher(UringEventLoop* loop, EventCallback callback)
        : PollWatcher(loop, std::move(callback)) {}

    ~UringIoWatcher() { DoStop(); }

    void Start(int fd, int events) override { DoStart(fd, events); }
    void UpdateEvents(int events) override { DoUpdateEvents(events); }
    void Stop() override { DoStop(); }
    bool active() const override { return is_active(); }
  };

  class UringAsyncWatcher : public AsyncWatcher, public PollWatcher {
   public:
    UringAsyncWatcher(UringEventLoop* loop, EventCallback callback)
        : PollWatcher(loop, std::move(callback)) {
      event_fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
      PCHECK(event_fd_ >= 0) << "Failed to create eventfd for io_uring async watcher";
    }

    ~UringAsyncWatcher() {
      DoStop();
      if (event_fd_ >= 0) {
        ::close(event_fd_);
      }
    }

    void Start() override { DoStart(event_fd_, kEventRead); }

    void Send() override {
      // Thread-safe: just writes to the eventfd; does not touch the io_uring SQ.
      uint64_t value = 1;
      ssize_t rc;
      do {
        rc = ::write(event_fd_, &value, sizeof(value));
      } while (rc < 0 && errno == EINTR);
      // EAGAIN would only happen on counter overflow (2^64 - 1 pending), which is not realistic.
      LOG_IF(DFATAL, rc < 0 && errno != EAGAIN)
          << "Failed to signal io_uring async eventfd: " << ErrnoToString(errno);
    }

    void Stop() override { DoStop(); }

   protected:
    void OnReadyDrain() override {
      uint64_t value = 0;
      ssize_t rc;
      do {
        rc = ::read(event_fd_, &value, sizeof(value));
      } while (rc < 0 && errno == EINTR);
    }

   private:
    int event_fd_ = -1;
  };

  // ----------------------------------------------------------------------------------------------
  // Timer watcher, driven by a userspace min-deadline multimap on the loop.
  // ----------------------------------------------------------------------------------------------
  class UringTimerWatcher : public TimerWatcher {
   public:
    UringTimerWatcher(UringEventLoop* loop, EventCallback callback)
        : loop_(loop), callback_(std::move(callback)) {}

    ~UringTimerWatcher() {
      // Match ev::timer's forgiving destructor: if still active, just deregister from the loop.
      // Safe because timers are destroyed on the loop thread (or after it has joined), and the loop
      // outlives its watchers (loop_ is declared before the watchers that reference it).
      if (active_) {
        loop_->RemoveTimer(iterator_);
        active_ = false;
      }
    }

    void Start(double after_seconds, double repeat_seconds) override {
      repeat_seconds_ = repeat_seconds;
      Schedule(SteadyClock::now() + ToDuration(after_seconds));
    }

    void Stop() override {
      if (active_) {
        loop_->RemoveTimer(iterator_);
        active_ = false;
      }
    }

    bool active() const override { return active_; }

   private:
    friend class UringEventLoop;

    static SteadyClock::duration ToDuration(double seconds) {
      return std::chrono::duration_cast<SteadyClock::duration>(
          std::chrono::duration<double>(seconds));
    }

    void Schedule(SteadyClock::time_point deadline) {
      if (active_) {
        loop_->RemoveTimer(iterator_);
      }
      iterator_ = loop_->AddTimer(deadline, this);
      active_ = true;
    }

    // Invoked by the loop when this timer's deadline passes. The loop must not touch this object
    // after Fire() returns (the callback may have destroyed a one-shot timer).
    void Fire(SteadyClock::time_point now) {
      active_ = false;
      if (repeat_seconds_ > 0) {
        Schedule(now + ToDuration(repeat_seconds_));
      }
      callback_(0 /* no error */);
    }

    UringEventLoop* loop_;
    EventCallback callback_;
    double repeat_seconds_ = 0;
    bool active_ = false;
    TimerMap::iterator iterator_;
  };

  // ----------------------------------------------------------------------------------------------
  // Internal helpers used by the watchers above.
  // ----------------------------------------------------------------------------------------------
  struct io_uring_sqe* GetSqe() {
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (!sqe) {
      Submit();
      sqe = io_uring_get_sqe(&ring_);
      CHECK(sqe) << "io_uring submission queue is full even after submit";
    }
    return sqe;
  }

  uint64_t SubmitPoll(int fd, int events, PollWatcher* watcher) {
    uint64_t id = next_op_id_++;
    ops_.emplace(id, Op{.watcher = watcher});
    struct io_uring_sqe* sqe = GetSqe();
    io_uring_prep_poll_add(sqe, fd, PollMaskFromEvents(events));
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(id));
    return id;
  }

  void CancelPoll(uint64_t id) {
    auto it = ops_.find(id);
    if (it == ops_.end()) {
      return;  // already completed / reaped
    }
    ops_.erase(it);
    // Actively remove the outstanding kernel-side poll so it does not accumulate for connections
    // whose interest set changes while a poll is still pending. Its own completion (user_data 0)
    // and the cancelled poll's completion (id no longer in ops_) are both ignored on reap.
    struct io_uring_sqe* sqe = GetSqe();
    io_uring_prep_poll_remove(sqe, id);
    io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(kIgnoreUserData));
  }

  TimerMap::iterator AddTimer(SteadyClock::time_point deadline, UringTimerWatcher* timer) {
    return timers_.emplace(deadline, timer);
  }

  void RemoveTimer(TimerMap::iterator it) { timers_.erase(it); }

  void Submit() {
    int rc = io_uring_submit(&ring_);
    LOG_IF(DFATAL, rc < 0 && rc != -EINTR) << "io_uring_submit failed: " << ErrnoToString(-rc);
    if (rc >= 0 && iowq_aff_pending_) {
      // The kernel creates a thread's io-wq on its first submission and rejects the affinity
      // before.
      iowq_aff_pending_ = false;
      rc = io_uring_register_iowq_aff(&ring_, sizeof(iowq_aff_), &iowq_aff_);
      LOG_IF(WARNING, rc < 0) << "io_uring_register_iowq_aff failed: " << ErrnoToString(-rc);
    }
  }

  void ProcessExpiredTimers(SteadyClock::time_point now);
  void Reap();

  struct io_uring ring_;
  bool ring_initialized_ = false;
  int init_rc_ = 0;
  bool stop_ = false;
  cpu_set_t iowq_aff_;
  bool iowq_aff_pending_ = false;

  // An outstanding SQE: either a readiness poll for a watcher or a file IO request.
  struct Op {
    PollWatcher* watcher = nullptr;
    AsyncIoRequest* io = nullptr;
  };

  void WaitForEvents(bool block);
  void DrainInflightIo();

  uint64_t next_op_id_ = 1;
  std::unordered_map<uint64_t, Op> ops_;
  size_t inflight_io_ = 0;
  TimerMap timers_;

  std::function<void()> on_release_;
  std::function<void()> on_acquire_;
  std::function<bool()> pre_block_hook_;
};

void UringEventLoop::Submit(AsyncIoRequest* request) {
  uint64_t id = next_op_id_++;
  ops_.emplace(id, Op{.io = request});
  ++inflight_io_;
  struct io_uring_sqe* sqe = GetSqe();
  switch (request->op) {
    case AsyncIoOp::kRead:
      io_uring_prep_read(
          sqe, request->fd, request->buffer, static_cast<unsigned>(request->length),
          request->offset);
      break;
    case AsyncIoOp::kWrite:
      io_uring_prep_write(
          sqe, request->fd, request->buffer, static_cast<unsigned>(request->length),
          request->offset);
      break;
    case AsyncIoOp::kWritev:
      io_uring_prep_writev(
          sqe, request->fd, request->iov, static_cast<unsigned>(request->length), request->offset);
      break;
    case AsyncIoOp::kFsync:
      io_uring_prep_fsync(sqe, request->fd, 0);
      break;
    case AsyncIoOp::kFdatasync:
      io_uring_prep_fsync(sqe, request->fd, IORING_FSYNC_DATASYNC);
      break;
  }
  io_uring_sqe_set_data(sqe, reinterpret_cast<void*>(id));
}

std::unique_ptr<IoWatcher> UringEventLoop::CreateIoWatcher(EventCallback callback) {
  return std::make_unique<UringIoWatcher>(this, std::move(callback));
}

std::unique_ptr<TimerWatcher> UringEventLoop::CreateTimerWatcher(EventCallback callback) {
  return std::make_unique<UringTimerWatcher>(this, std::move(callback));
}

std::unique_ptr<AsyncWatcher> UringEventLoop::CreateAsyncWatcher(EventCallback callback) {
  return std::make_unique<UringAsyncWatcher>(this, std::move(callback));
}

void UringEventLoop::ProcessExpiredTimers(SteadyClock::time_point now) {
  while (!timers_.empty()) {
    auto it = timers_.begin();
    if (it->first > now) {
      break;
    }
    UringTimerWatcher* timer = it->second;
    timers_.erase(it);
    timer->Fire(now);  // must not touch `timer` after this returns
    if (stop_) {
      return;
    }
  }
}

void UringEventLoop::Reap() {
  struct io_uring_cqe* cqe = nullptr;
  while (io_uring_peek_cqe(&ring_, &cqe) == 0 && cqe != nullptr) {
    uint64_t user_data = cqe->user_data;
    int res = cqe->res;
    io_uring_cqe_seen(&ring_, cqe);

    if (user_data == kIgnoreUserData || user_data == LIBURING_UDATA_TIMEOUT) {
      continue;  // POLL_REMOVE op or the internal wait-timeout op
    }

    auto it = ops_.find(user_data);
    if (it == ops_.end()) {
      continue;  // stale completion for a cancelled poll
    }
    Op op = it->second;
    ops_.erase(it);  // one-shot op consumed

    if (op.io) {
      --inflight_io_;
      op.io->Complete(res);
    } else {
      op.watcher->OnCompletion(EventsFromPollResult(res));
    }
    if (stop_) {
      return;
    }
  }
}

void UringEventLoop::WaitForEvents(bool block) {
  // Flush all pending SQEs (polls, file IO) before waiting. A blocking wait submits them in the
  // same io_uring_enter, except before the first submission, whose io-wq affinity Submit sets.
  if (!block || iowq_aff_pending_) {
    Submit();
  }

  struct __kernel_timespec ts{.tv_sec = 0, .tv_nsec = 0};
  struct __kernel_timespec* ts_ptr = &ts;
  if (block) {
    if (timers_.empty()) {
      ts_ptr = nullptr;
    } else {
      auto now = SteadyClock::now();
      auto next = timers_.begin()->first;
      auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                    next > now ? (next - now) : std::chrono::nanoseconds::zero())
                    .count();
      ts.tv_sec = ns / 1000000000LL;
      ts.tv_nsec = ns % 1000000000LL;
    }
  }

  struct io_uring_cqe* cqe = nullptr;
  if (block) {
    if (on_release_) {
      on_release_();
    }
    int rc = io_uring_submit_and_wait_timeout(&ring_, &cqe, 1, ts_ptr, nullptr);
    YB_LOG_IF_EVERY_N(WARNING, rc < 0 && rc != -ETIME && rc != -EINTR && rc != -EAGAIN, 100)
        << "io_uring_submit_and_wait_timeout failed: " << ErrnoToString(-rc);
    if (on_acquire_) {
      on_acquire_();
    }
  }
  Reap();
}

// The kernel writes into IO buffers until the matching completion arrives, so the loop cannot exit
// while any file IO is outstanding.
void UringEventLoop::DrainInflightIo() {
  while (inflight_io_ != 0) {
    Submit();
    struct io_uring_cqe* cqe = nullptr;
    io_uring_wait_cqe(&ring_, &cqe);
    stop_ = false;
    Reap();
  }
}

void UringEventLoop::Run() {
  stop_ = false;
  while (!stop_) {
    ProcessExpiredTimers(SteadyClock::now());
    if (stop_) {
      break;
    }
    bool has_queued_work = pre_block_hook_ && pre_block_hook_();
    if (stop_) {
      break;
    }
    WaitForEvents(/* block= */ !has_queued_work);
  }
  DrainInflightIo();
  stop_ = true;
}

}  // namespace

Result<std::unique_ptr<EventLoop>> CreateUringEventLoop() {
  auto loop = std::make_unique<UringEventLoop>();
  if (loop->init_rc() != 0) {
    return STATUS_FORMAT(
        RuntimeError, "io_uring_queue_init failed: $0", ErrnoToString(-loop->init_rc()));
  }
  return loop;
}

}  // namespace rpc
}  // namespace yb
