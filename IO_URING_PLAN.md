# Rearchitecting YB inter-node RPC from libev Reactor → io_uring

## Goal
Replace the libev-based Reactor event loop that drives YB node-to-node RPC with an
io_uring-based event loop, verifiably using io_uring, without regressing correctness.

## Current architecture (investigation results)
- `Messenger` owns N `Reactor`s. Each `Reactor` runs one thread with a libev loop
  (`ev::dynamic_loop loop_`) plus:
  - `ev::async async_` — cross-thread wakeup (`WakeThread()` → runs pending tasks).
  - `ev::timer timer_` — periodic tick (idle-conn scan, stuck-call scan, cur_time).
- `Acceptor` has its own libev loop + `ev::async` + one `ev::io` per listen socket.
- `TcpStream` holds `ev::io io_` (socket readiness) and `ev::timer connect_delayer_`.
- `DelayedTask` holds `ev::timer timer_` (scheduled tasks).
- `Connection` and `yb_rpc` contexts hold `EvTimerHolder` (keepalive/timeout timers).
- The model is **readiness-based**: wait for READ/WRITE readiness, then do
  `recv`/`writev` in `TcpStream` (level-triggered).

libev usage is confined to `src/yb/rpc/*` and `yb/util/ev_util.h` (EvTimerHolder,
used only by rpc). No other subsystem uses these RPC watchers.

## io_uring capability on this host
- Kernel 4.18 (RHEL 8.10) backports io_uring syscalls (425/426/427 present).
- liburing 1.0.7 installed. Reliable ops: NOP, POLL_ADD, POLL_REMOVE, TIMEOUT,
  READV/WRITEV. NOT available: SEND/RECV (need kernel 5.6+).
- Therefore the io_uring backend uses **POLL_ADD for readiness** (drop-in for
  epoll-style readiness), which keeps the existing Stream read/write code intact and
  is the safest correctness path. `wait_cqe_timeout` provides timers; an `eventfd`
  polled via POLL_ADD provides cross-thread wakeups.

## Design: pluggable EventLoop backend
New `yb::rpc::EventLoop` abstraction (`event_loop.h`) with watcher interfaces:
- `IoWatcher`   : Start(fd,events) / UpdateEvents(events) / Stop()
- `TimerWatcher`: Start(after,repeat) / Stop()
- `AsyncWatcher`: Start() / Send()[thread-safe] / Stop()
- `EventLoop`   : Run() / Break() / Create*Watcher(cb) / SetBusyCallbacks()
Callbacks are `std::function<void(int events)>` with flags kEventRead/Write/Error.

Two backends, chosen at runtime by `--rpc_event_loop_backend={libev,io_uring}`:
1. **libev backend** (default) — thin wrappers over ev::io/timer/async. Preserves
   current behavior exactly.
2. **io_uring backend** (new) — single `io_uring` ring per loop:
   - IoWatcher: one-shot POLL_ADD, auto re-armed after each completion to emulate
     libev level-triggered "stays armed"; `UpdateEvents` re-arms with new mask.
     UAF-safety: loop keeps an id→watcher map; ids erased on Stop before the watcher
     dies, so stale completions are ignored (no poll_remove needed for correctness).
   - TimerWatcher: userspace min-deadline set; loop computes nearest deadline and
     blocks via `io_uring_wait_cqe_timeout`; expired timers fired each iteration.
   - AsyncWatcher: `eventfd` armed with POLL_ADD; `Send()` writes 8 bytes (thread
     safe, never touches the SQ); drained + re-armed on completion.
   - Busy gauge: decrement before the blocking wait, increment after.

## Files to change
- NEW `event_loop.h/.cc`         — abstraction + libev backend + factory + flag.
- NEW `uring_event_loop.h/.cc`   — io_uring backend (compiled iff liburing found).
- `reactor.h/.cc`                — loop_/async_/timer_ → abstraction; RunThread.
- `acceptor.h/.cc`               — loop_/async_/io map → abstraction.
- `tcp_stream.h/.cc`             — io_/connect_delayer_ + Start(EventLoop*).
- `delayed_task.h/.cc`           — timer_ → abstraction.
- `connection.h/.cc`, `stream.h`, `refined_stream.h/.cc`, `connection_context.h`,
  `yb_rpc.h/.cc` — thread `EventLoop*` instead of `ev::loop_ref*`; ScopedTimer.
- `CMakeLists.txt`               — new srcs; detect liburing; link uring when present.

## Testing
1. Build yrpc + rpc unit tests.
2. Run rpc-test / reactor-test / rpc_stub-test / mt-rpc-test under BOTH backends.
3. Verify io_uring is really used: `strace -f -e io_uring_enter` shows the loop
   blocking in `io_uring_enter` (not `epoll_wait`) with the flag on.
4. rpc-bench for a rough perf comparison.
5. Submit draft diff + trigger Jenkins (io_uring backend disabled by default and
   compiled-out when liburing absent, so Jenkins is unaffected).
