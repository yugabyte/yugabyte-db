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
// Backend-abstracted event loop used by the RPC reactor and acceptor.
//
// Historically the RPC layer was tied directly to libev (ev::io / ev::timer / ev::async on an
// ev::dynamic_loop). This abstraction hides the event-loop backend behind a small interface so the
// same reactor code can run on either libev (the default) or io_uring, selected at runtime via the
// --rpc_event_loop_backend flag. The interface intentionally mirrors libev's readiness model:
// watchers report READ/WRITE readiness and the caller then performs the actual recv()/writev().

#pragma once

#include <functional>
#include <memory>
#include <string>

#include "yb/util/monotime.h"
#include "yb/util/status.h"

namespace yb {
class AsyncIoBackend;
}

namespace yb {
namespace rpc {

// Readiness event flags (bitmask). Semantics match libev's EV_READ / EV_WRITE / EV_ERROR.
constexpr int kEventRead = 0x01;
constexpr int kEventWrite = 0x02;
constexpr int kEventError = 0x04;

// Callback invoked when a watcher fires. `events` is a bitmask of the kEvent* flags above (unused
// for AsyncWatcher, which just signals that Send() was called).
using EventCallback = std::function<void(int events)>;

// Watches a file descriptor for read/write readiness. Mirrors ev::io.
class IoWatcher {
 public:
  virtual ~IoWatcher() = default;

  // Begin watching `fd` for the given `events` (kEventRead | kEventWrite). The watcher stays armed
  // (level-triggered semantics) until Stop() or a change via UpdateEvents().
  virtual void Start(int fd, int events) = 0;

  // Change the set of events being watched while the watcher is active (like ev::io::set(events)).
  virtual void UpdateEvents(int events) = 0;

  // Stop watching. Safe to call when already stopped.
  virtual void Stop() = 0;

  virtual bool active() const = 0;
};

// A timer. Mirrors ev::timer. Must be created, started, stopped, and destroyed on the loop thread.
class TimerWatcher {
 public:
  virtual ~TimerWatcher() = default;

  // Fire once after `after_seconds`. If `repeat_seconds` > 0, fire again every `repeat_seconds`
  // afterwards. Restarting an already-active timer reschedules it.
  virtual void Start(double after_seconds, double repeat_seconds) = 0;

  // Stop the timer. Safe to call when already stopped.
  virtual void Stop() = 0;

  virtual bool active() const = 0;
};

// A cross-thread wakeup. Mirrors ev::async. Send() is safe to call from any thread; the callback
// runs on the loop thread.
class AsyncWatcher {
 public:
  virtual ~AsyncWatcher() = default;

  virtual void Start() = 0;

  // Wake the loop and schedule the callback. Thread-safe.
  virtual void Send() = 0;

  virtual void Stop() = 0;
};

// An event loop. All watcher creation and manipulation (other than AsyncWatcher::Send) must happen
// on the loop thread, except that watchers may be created before Run() is called from the thread
// that will subsequently start the loop thread.
class EventLoop {
 public:
  virtual ~EventLoop() = default;

  // Run the loop until Break() is called (from within a callback on the loop thread).
  virtual void Run() = 0;

  // Request the loop to exit. Only called from the loop thread (inside a callback).
  virtual void Break() = 0;

  virtual std::unique_ptr<IoWatcher> CreateIoWatcher(EventCallback callback) = 0;
  virtual std::unique_ptr<TimerWatcher> CreateTimerWatcher(EventCallback callback) = 0;
  virtual std::unique_ptr<AsyncWatcher> CreateAsyncWatcher(EventCallback callback) = 0;

  // `on_release` is invoked right before the loop blocks waiting for events; `on_acquire` right
  // after it wakes. Used to maintain the busy-reactors gauge.
  virtual void SetBusyCallbacks(
      std::function<void()> on_release, std::function<void()> on_acquire) = 0;

  // `hook` runs on the loop thread once per iteration, before the loop would block. It returns true
  // if it still has queued work, in which case the loop polls for events without blocking.
  virtual void SetPreBlockHook(std::function<bool()> hook) = 0;

  // The loop's completion-based file IO backend, or nullptr if the backend has none.
  virtual AsyncIoBackend* async_io() { return nullptr; }

  // Lets the kernel worker threads that run this loop's punted IO use the CPUs the calling (loop)
  // thread may use now. They otherwise inherit the affinity of the loop thread when they start.
  virtual Status SetIoWorkerAffinityToCurrentThread() { return Status::OK(); }

  virtual const char* BackendName() const = 0;
};

// Creates an EventLoop for the backend selected by --rpc_event_loop_backend. Defaults to libev.
// Fatally fails if io_uring is requested but was not compiled in / is unavailable at runtime.
std::unique_ptr<EventLoop> CreateEventLoop();

// A timer holder whose owner may be destroyed from a thread other than the loop thread (e.g. an RPC
// Connection kept alive by an in-flight call). The underlying timer must be released via Shutdown()
// on the loop thread before the holder is destroyed. Backend-agnostic replacement for
// yb::EvTimerHolder. Not thread-safe apart from the destroy-after-Shutdown contract above.
class ScopedTimer {
 public:
  ScopedTimer() = default;
  ~ScopedTimer();

  ScopedTimer(const ScopedTimer&) = delete;
  void operator=(const ScopedTimer&) = delete;

  // Must be called (on the loop thread) before first use.
  void Init(EventLoop* loop, EventCallback callback);

  bool IsInitialized() const { return timer_ != nullptr; }

  // (Re)start the one-shot timer to fire after `after`.
  void Start(CoarseMonoClock::Duration after);

  // Stop and destroy the underlying timer. Must be invoked from the loop thread before holder
  // destruction. Safe to call multiple times.
  void Shutdown();

 private:
  std::unique_ptr<TimerWatcher> timer_;
};

}  // namespace rpc
}  // namespace yb
