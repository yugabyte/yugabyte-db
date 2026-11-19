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

#include "yb/rpc/event_loop.h"

#include <mutex>

#include <ev++.h>  // NOLINT

#include "yb/rpc/thread_per_core.h"

#include "yb/util/flags.h"
#include "yb/util/logging.h"

#if defined(YB_HAS_IO_URING)
#include "yb/rpc/uring_event_loop.h"
#endif

DEFINE_RUNTIME_string(rpc_event_loop_backend, "libev",
    "Event loop backend used by RPC reactors and the acceptor. One of: "
    "'libev' (default, readiness via epoll/kqueue) or 'io_uring' (readiness via io_uring "
    "POLL_ADD). The io_uring backend is only available when YugabyteDB was built with liburing "
    "support. This flag is read once per reactor/acceptor at startup.");

namespace yb {
namespace rpc {

namespace {

// When compiling on macOS, use 'kqueue' rather than the default 'select', which cannot handle more
// than 1024 file descriptors. Matches the historical reactor behavior.
#if defined(__APPLE__)
constexpr unsigned int kDefaultLibEvFlags = ev::KQUEUE;
#else
constexpr unsigned int kDefaultLibEvFlags = ev::AUTO;
#endif

int FromEvFlags(int revents) {
  int events = 0;
  if (revents & ev::READ) {
    events |= kEventRead;
  }
  if (revents & ev::WRITE) {
    events |= kEventWrite;
  }
  if (revents & ev::ERROR) {
    events |= kEventError;
  }
  return events;
}

int ToEvFlags(int events) {
  int revents = 0;
  if (events & kEventRead) {
    revents |= ev::READ;
  }
  if (events & kEventWrite) {
    revents |= ev::WRITE;
  }
  return revents;
}

// Callback for libev fatal errors (e.g. running out of file descriptors). libev does not plumb
// these back to the caller and expects the callback to abort. We use a FATAL log message rather
// than libev's default stderr print, which may go nowhere in a daemonized context.
void LibevSysErr(const char* msg) noexcept {
  PLOG(FATAL) << "LibEV fatal error: " << msg;
}

class LibevIoWatcher : public IoWatcher {
 public:
  LibevIoWatcher(ev::loop_ref& loop, EventCallback callback) : callback_(std::move(callback)) {
    io_.set(loop);
    io_.set<LibevIoWatcher, &LibevIoWatcher::OnEvent>(this);
  }

  ~LibevIoWatcher() { io_.stop(); }

  void Start(int fd, int events) override { io_.start(fd, ToEvFlags(events)); }
  void UpdateEvents(int events) override { io_.set(ToEvFlags(events)); }
  void Stop() override { io_.stop(); }
  bool active() const override { return io_.is_active(); }

 private:
  void OnEvent(ev::io& io, int revents) { callback_(FromEvFlags(revents)); }  // NOLINT

  ev::io io_;
  EventCallback callback_;
};

class LibevTimerWatcher : public TimerWatcher {
 public:
  LibevTimerWatcher(ev::loop_ref& loop, EventCallback callback)
      : callback_(std::move(callback)) {
    timer_.set(loop);
    timer_.set<LibevTimerWatcher, &LibevTimerWatcher::OnEvent>(this);
  }

  ~LibevTimerWatcher() { timer_.stop(); }

  void Start(double after_seconds, double repeat_seconds) override {
    timer_.start(after_seconds, repeat_seconds);
  }
  void Stop() override { timer_.stop(); }
  bool active() const override { return timer_.is_active(); }

 private:
  void OnEvent(ev::timer& timer, int revents) { callback_(FromEvFlags(revents)); }  // NOLINT

  ev::timer timer_;
  EventCallback callback_;
};

class LibevAsyncWatcher : public AsyncWatcher {
 public:
  LibevAsyncWatcher(ev::loop_ref& loop, EventCallback callback)
      : callback_(std::move(callback)) {
    async_.set(loop);
    async_.set<LibevAsyncWatcher, &LibevAsyncWatcher::OnEvent>(this);
  }

  ~LibevAsyncWatcher() { async_.stop(); }

  void Start() override { async_.start(); }
  void Send() override { async_.send(); }
  void Stop() override { async_.stop(); }

 private:
  void OnEvent(ev::async& async, int revents) { callback_(FromEvFlags(revents)); }  // NOLINT

  ev::async async_;
  EventCallback callback_;
};

class LibevEventLoop : public EventLoop {
 public:
  LibevEventLoop() : loop_(kDefaultLibEvFlags) {
    static std::once_flag libev_once;
    std::call_once(libev_once, [] { ev::set_syserr_cb(&LibevSysErr); });
  }

  void Run() override { loop_.run(/* flags */ 0); }
  void Break() override { loop_.break_loop(); }

  std::unique_ptr<IoWatcher> CreateIoWatcher(EventCallback callback) override {
    return std::make_unique<LibevIoWatcher>(loop_, std::move(callback));
  }
  std::unique_ptr<TimerWatcher> CreateTimerWatcher(EventCallback callback) override {
    return std::make_unique<LibevTimerWatcher>(loop_, std::move(callback));
  }
  std::unique_ptr<AsyncWatcher> CreateAsyncWatcher(EventCallback callback) override {
    return std::make_unique<LibevAsyncWatcher>(loop_, std::move(callback));
  }

  void SetBusyCallbacks(
      std::function<void()> on_release, std::function<void()> on_acquire) override {
    on_release_ = std::move(on_release);
    on_acquire_ = std::move(on_acquire);
    ev_set_userdata(loop_.raw_loop, this);
    ev_set_loop_release_cb(loop_.raw_loop, &ReleaseTrampoline, &AcquireTrampoline);
  }

  const char* BackendName() const override { return "libev"; }

  void SetPreBlockHook(std::function<bool()> hook) override {
    pre_block_hook_ = std::move(hook);
    prepare_.set(loop_);
    prepare_.set<LibevEventLoop, &LibevEventLoop::OnPrepare>(this);
    idle_.set(loop_);
    idle_.set<LibevEventLoop, &LibevEventLoop::OnIdle>(this);
    prepare_.start();
  }

 private:
  void OnPrepare(ev::prepare&, int) {  // NOLINT
    if (pre_block_hook_ && pre_block_hook_()) {
      idle_.start();
    } else {
      idle_.stop();
    }
  }

  // An active idle watcher keeps libev from blocking; the work itself runs in OnPrepare.
  void OnIdle(ev::idle&, int) {}  // NOLINT

  static void ReleaseTrampoline(struct ev_loop* loop) noexcept {
    auto* self = static_cast<LibevEventLoop*>(ev_userdata(loop));
    if (self && self->on_release_) {
      self->on_release_();
    }
  }
  static void AcquireTrampoline(struct ev_loop* loop) noexcept {
    auto* self = static_cast<LibevEventLoop*>(ev_userdata(loop));
    if (self && self->on_acquire_) {
      self->on_acquire_();
    }
  }

  ev::dynamic_loop loop_;
  std::function<void()> on_release_;
  std::function<void()> on_acquire_;
  std::function<bool()> pre_block_hook_;
  ev::prepare prepare_;
  ev::idle idle_;
};

}  // namespace

std::unique_ptr<EventLoop> CreateEventLoop() {
  const std::string& backend =
      ThreadPerCoreEnabled() ? std::string("io_uring") : FLAGS_rpc_event_loop_backend;
  if (backend == "io_uring") {
#if defined(YB_HAS_IO_URING)
    auto loop = CreateUringEventLoop();
    if (loop.ok()) {
      return std::move(*loop);
    }
    // A node must not crash-loop because a reboot restored kernel.io_uring_disabled.
    YB_LOG_EVERY_N_SECS(WARNING, 60)
        << "Falling back to the libev event loop: " << loop.status();
    return std::make_unique<LibevEventLoop>();
#else
    LOG(FATAL) << "--rpc_event_loop_backend=io_uring was requested, but this build does not "
               << "include io_uring support (liburing was not found at build time).";
#endif
  }
  LOG_IF(FATAL, backend != "libev")
      << "Unknown --rpc_event_loop_backend value: '" << backend << "'. "
      << "Expected 'libev' or 'io_uring'.";
  return std::make_unique<LibevEventLoop>();
}

// ------------------------------------------------------------------------------------------------
// ScopedTimer
// ------------------------------------------------------------------------------------------------

ScopedTimer::~ScopedTimer() {
  LOG_IF(DFATAL, timer_ != nullptr)
      << "ScopedTimer " << this << " should be Shutdown() before destruction";
}

void ScopedTimer::Init(EventLoop* loop, EventCallback callback) {
  timer_ = loop->CreateTimerWatcher(std::move(callback));
}

void ScopedTimer::Start(CoarseMonoClock::Duration after) {
  LOG_IF(DFATAL, !IsInitialized()) << "ScopedTimer should be initialized before Start()";
  timer_->Start(MonoDelta(after).ToSeconds(), 0 /* repeat */);
}

void ScopedTimer::Shutdown() {
  if (timer_) {
    timer_->Stop();
    timer_.reset();
  }
}

}  // namespace rpc
}  // namespace yb
