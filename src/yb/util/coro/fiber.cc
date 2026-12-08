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

#include "yb/util/coro/fiber.h"

#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "yb/util/coro/fiber_lock.h"
#include "yb/util/flags.h"
#include "yb/util/format.h"
#include "yb/util/logging.h"
#include "yb/util/stack_trace.h"
#include "yb/util/status.h"
#include "yb/util/status_log.h"
#include "yb/util/thread.h"
#include "yb/util/trace.h"

DEFINE_RUNTIME_uint32(fiber_lock_yield_us, 200,
    "How long LockOnFiber keeps yielding the fiber to its shard, retrying the mutex each time it "
    "comes back, before it sleeps the fiber with backoff. 0 goes straight to sleeping.");

DEFINE_RUNTIME_uint32(fiber_park_profile_every_n, 0,
    "Samples every Nth fiber park on each thread: where the fiber parked (its stack) and how long "
    "it stayed parked. Every --fiber_park_profile_report_s seconds the sites with the most parked "
    "time are logged. 0 disables.");
TAG_FLAG(fiber_park_profile_every_n, advanced);

DEFINE_RUNTIME_uint32(fiber_park_profile_report_s, 60,
    "How often the fiber park profile (--fiber_park_profile_every_n) is logged and reset.");
TAG_FLAG(fiber_park_profile_report_s, advanced);

DEFINE_NON_RUNTIME_uint64(fiber_stack_size_kb, 512,
    "Stack size of the fibers that run request handlers on thread-per-core shards.");
TAG_FLAG(fiber_stack_size_kb, advanced);

DEFINE_NON_RUNTIME_uint32(fiber_stacks_pooled_per_thread, 32,
    "Number of freed fiber stacks each shard thread keeps for reuse.");
TAG_FLAG(fiber_stacks_pooled_per_thread, advanced);

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
#define YB_CORO_HAS_FIBERS 1
#else
#define YB_CORO_HAS_FIBERS 0
#endif

#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define YB_CORO_ASAN 1
#endif
#if __has_feature(thread_sanitizer)
#define YB_CORO_TSAN 1
#endif
#endif

#if defined(YB_CORO_ASAN)
extern "C" {
void __sanitizer_start_switch_fiber(void** fake_stack_save, const void* bottom, size_t size);
void __sanitizer_finish_switch_fiber(void* fake_stack_save, const void** bottom_old,
                                     size_t* size_old);
}
#endif

#if defined(YB_CORO_TSAN)
extern "C" {
void* __tsan_get_current_fiber();
void* __tsan_create_fiber(unsigned flags);
void __tsan_destroy_fiber(void* fiber);
void __tsan_switch_to_fiber(void* fiber, unsigned flags);
}
#endif

#if YB_CORO_HAS_FIBERS

// yb_coro_fiber_switch(save_sp, load_sp): saves the callee-saved registers on the current stack,
// stores the stack pointer to *save_sp, switches to load_sp and restores the registers saved there.
//
// yb_coro_fiber_trampoline: the first "return address" of a new fiber. Calls the entry function
// (in a callee-saved register) with the Fiber* (in another). It never returns, and its CFI marks
// the outermost frame so unwinders stop there.
extern "C" {
void yb_coro_fiber_switch(void** save_sp, void* load_sp);
void yb_coro_fiber_trampoline();
}

#if defined(__x86_64__)
asm(R"(
  .text
  .globl yb_coro_fiber_switch
  .type yb_coro_fiber_switch, @function
  .p2align 4
yb_coro_fiber_switch:
  pushq %rbp
  pushq %rbx
  pushq %r12
  pushq %r13
  pushq %r14
  pushq %r15
  subq $16, %rsp
  fnstcw (%rsp)
  stmxcsr 8(%rsp)
  movq %rsp, (%rdi)
  movq %rsi, %rsp
  fldcw (%rsp)
  ldmxcsr 8(%rsp)
  addq $16, %rsp
  popq %r15
  popq %r14
  popq %r13
  popq %r12
  popq %rbx
  popq %rbp
  ret
  .size yb_coro_fiber_switch, .-yb_coro_fiber_switch

  .globl yb_coro_fiber_trampoline
  .type yb_coro_fiber_trampoline, @function
  .p2align 4
yb_coro_fiber_trampoline:
  .cfi_startproc
  .cfi_undefined rip
  movq %r12, %rdi
  xorl %ebp, %ebp
  andq $-16, %rsp
  callq *%r13
  ud2
  .cfi_endproc
  .size yb_coro_fiber_trampoline, .-yb_coro_fiber_trampoline
)");
#elif defined(__aarch64__)
asm(R"(
  .text
  .globl yb_coro_fiber_switch
  .type yb_coro_fiber_switch, %function
  .p2align 4
yb_coro_fiber_switch:
  sub sp, sp, #176
  stp d8, d9, [sp, #0]
  stp d10, d11, [sp, #16]
  stp d12, d13, [sp, #32]
  stp d14, d15, [sp, #48]
  stp x19, x20, [sp, #64]
  stp x21, x22, [sp, #80]
  stp x23, x24, [sp, #96]
  stp x25, x26, [sp, #112]
  stp x27, x28, [sp, #128]
  stp x29, x30, [sp, #144]
  mov x9, sp
  str x9, [x0]
  mov sp, x1
  ldp d8, d9, [sp, #0]
  ldp d10, d11, [sp, #16]
  ldp d12, d13, [sp, #32]
  ldp d14, d15, [sp, #48]
  ldp x19, x20, [sp, #64]
  ldp x21, x22, [sp, #80]
  ldp x23, x24, [sp, #96]
  ldp x25, x26, [sp, #112]
  ldp x27, x28, [sp, #128]
  ldp x29, x30, [sp, #144]
  add sp, sp, #176
  ret
  .size yb_coro_fiber_switch, .-yb_coro_fiber_switch

  .globl yb_coro_fiber_trampoline
  .type yb_coro_fiber_trampoline, %function
  .p2align 4
yb_coro_fiber_trampoline:
  .cfi_startproc
  .cfi_undefined x30
  mov x0, x19
  mov x29, xzr
  blr x20
  brk #0
  .cfi_endproc
  .size yb_coro_fiber_trampoline, .-yb_coro_fiber_trampoline
)");
#endif

#endif // YB_CORO_HAS_FIBERS

namespace yb::coro {

namespace {

thread_local Fiber* current_fiber = nullptr;
thread_local size_t live_fibers = 0;
// ScopedFiberNoPark nesting depth. Fibers do not switch out while it is non-zero, so it is
// effectively per fiber.
thread_local int no_park_depth = 0;

// Deadlines of the parks of this thread's fibers.
using FiberTimers = std::multimap<std::chrono::steady_clock::time_point, FiberWaitToken*>;
thread_local FiberTimers fiber_timers;

size_t PageSize() {
  static const size_t result = sysconf(_SC_PAGESIZE);
  return result;
}

class StackPool {
 public:
  ~StackPool() {
    for (const auto& [base, size] : free_) {
      munmap(base, size);
    }
  }

  std::pair<void*, size_t> Get(size_t size) {
    while (!free_.empty()) {
      auto result = free_.back();
      free_.pop_back();
      if (result.second == size) {
        return result;
      }
      munmap(result.first, result.second);
    }
    auto* base = mmap(
        nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE,
        -1, 0);
    PCHECK(base != MAP_FAILED) << "Failed to allocate a fiber stack of " << size << " bytes";
    // Guard page at the low end: a stack overflow faults instead of corrupting memory.
    PCHECK(mprotect(base, PageSize(), PROT_NONE) == 0);
    return {base, size};
  }

  void Put(void* base, size_t size) {
    if (free_.size() < FLAGS_fiber_stacks_pooled_per_thread) {
      free_.emplace_back(base, size);
    } else {
      munmap(base, size);
    }
  }

 private:
  std::vector<std::pair<void*, size_t>> free_;
};

thread_local StackPool stack_pool;

std::array<FiberLocalSlot, kMaxFiberLocals> fiber_local_slots;
std::atomic<size_t> num_fiber_local_slots{0};

class FunctorTask : public ThreadPoolTask {
 public:
  explicit FunctorTask(std::function<void()> function) : function_(std::move(function)) {}

  void Run() override { function_(); }
  void Done(const Status& status) override { delete this; }

 private:
  std::function<void()> function_;
};

} // namespace

struct FiberAccess {
  static void EntryThunk(void* fiber) { Fiber::Entry(static_cast<Fiber*>(fiber)); }

  static void Wake(Fiber* fiber) { fiber->Wake(); }
  static void SwitchOut(Fiber* fiber) { fiber->SwitchOut(); }
  static void Ref(Fiber* fiber) { fiber->Ref(); }
  static void Unref(Fiber* fiber) { fiber->Unref(); }

  static Fiber* TokenFiber(const FiberWaitToken& token) { return token.fiber_; }
  static std::atomic<bool>& Woken(FiberWaitToken& token) { return token.woken_; }
  static bool& TimedOut(FiberWaitToken& token) { return token.timed_out_; }
  static bool& TimerArmed(FiberWaitToken& token) { return token.timer_armed_; }
};

namespace {

// Called by yb_coro_fiber_trampoline through a register, so asm never names a C++ symbol.
void FiberEntryThunk(void* fiber) {
  FiberAccess::EntryThunk(fiber);
}

} // namespace

bool FibersSupported() {
  return YB_CORO_HAS_FIBERS;
}

void RegisterFiberLocal(FiberLocalSlot slot) {
  auto index = num_fiber_local_slots.load(std::memory_order_acquire);
  CHECK_LT(index, kMaxFiberLocals);
  fiber_local_slots[index] = slot;
  num_fiber_local_slots.store(index + 1, std::memory_order_release);
}

Fiber* Fiber::Current() {
  return current_fiber;
}

void Fiber::Start(
    Executor* executor, Function function, const TaskContext* context, bool urgent) {
  if (!FibersSupported() || !executor->SupportsFibers()) {
    auto* task = new FunctorTask(std::move(function));
    if (urgent) {
      executor->PostUrgent(task);
    } else {
      executor->Post(task);
    }
    return;
  }
  auto* fiber = new Fiber(executor, std::move(function));
  fiber->urgent_ = urgent;
  if (context) {
    fiber->trace_ = context->trace.get();
    fiber->wait_state_ = context->wait_state;
  }
  fiber->ScheduleResume();
}

Fiber::Fiber(Executor* executor, Function function)
    : function_(std::move(function)), executor_(executor) {}

Fiber::~Fiber() {
  DCHECK(stack_base_ == nullptr) << "Fiber destroyed before it finished";
}

void Fiber::Unref() {
  if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    delete this;
  }
}

void Fiber::ReleaseStack() {
  if (stack_base_) {
    stack_pool.Put(stack_base_, stack_size_);
    stack_base_ = nullptr;
    --live_fibers;
  }
#if defined(YB_CORO_TSAN)
  if (tsan_fiber_) {
    __tsan_destroy_fiber(tsan_fiber_);
    tsan_fiber_ = nullptr;
  }
#endif
}

void Fiber::AllocateStack() {
#if YB_CORO_HAS_FIBERS
  auto page_size = PageSize();
  auto size =
      (FLAGS_fiber_stack_size_kb * 1024 + page_size - 1) / page_size * page_size + page_size;
  std::tie(stack_base_, stack_size_) = stack_pool.Get(size);
  ++live_fibers;

  auto top = reinterpret_cast<uintptr_t>(stack_base_) + stack_size_;
  top &= ~static_cast<uintptr_t>(15);
#if defined(__x86_64__)
  // The frame yb_coro_fiber_switch restores: x87 control word, MXCSR, r15, r14, r13, r12, rbx,
  // rbp, then the return address.
  auto* frame = reinterpret_cast<uint64_t*>(top - 80);
  frame[0] = 0x037F;                                                 // x87 control word.
  frame[1] = 0x1F80;                                                 // MXCSR.
  frame[2] = 0;                                                      // r15
  frame[3] = 0;                                                      // r14
  frame[4] = reinterpret_cast<uint64_t>(&FiberEntryThunk);           // r13
  frame[5] = reinterpret_cast<uint64_t>(this);                       // r12
  frame[6] = 0;                                                      // rbx
  frame[7] = 0;                                                      // rbp
  frame[8] = reinterpret_cast<uint64_t>(&yb_coro_fiber_trampoline);  // Return address.
  fiber_sp_ = frame;
#elif defined(__aarch64__)
  auto* frame = reinterpret_cast<uint64_t*>((top - 176) & ~static_cast<uintptr_t>(15));
  std::fill(frame, frame + 22, 0);
  frame[8] = reinterpret_cast<uint64_t>(this);                        // x19
  frame[9] = reinterpret_cast<uint64_t>(&FiberEntryThunk);            // x20
  frame[18] = 0;                                                      // x29
  frame[19] = reinterpret_cast<uint64_t>(&yb_coro_fiber_trampoline);  // x30
  fiber_sp_ = frame;
#endif

#if defined(YB_CORO_TSAN)
  tsan_fiber_ = __tsan_create_fiber(0);
#endif
#endif // YB_CORO_HAS_FIBERS
}

void Fiber::ResumeTask::Run() {
  fiber_->RunSlice();
}

void Fiber::ResumeTask::Done(const Status& status) {
  LOG_IF(DFATAL, !status.ok()) << "Fiber resume dropped: " << status;
  if (fiber_->finished_) {
    fiber_->ReleaseStack();
    fiber_->Unref();
  }
}

void Fiber::RunSlice() {
  DCHECK(current_fiber == nullptr) << "Fibers cannot be resumed from a fiber";
  if (!stack_base_) {
    AllocateStack();
  }
  for (;;) {
    SwitchIn();
    if (finished_) {
      return;
    }
    auto expected = State::kRunning;
    if (state_.compare_exchange_strong(expected, State::kParked, std::memory_order_acq_rel)) {
      return;
    }
    // Woken while switching out: run again right away.
    DCHECK(expected == State::kWakePending) << static_cast<int>(expected);
    state_.store(State::kRunning, std::memory_order_relaxed);
  }
}

void Fiber::SwitchIn() {
#if YB_CORO_HAS_FIBERS
  saved_trace_ = Trace::CurrentTrace();
  Trace::SetCurrentTrace(trace_);
  saved_wait_state_ = GetThreadWaitState();
  SetThreadWaitState(std::move(wait_state_));
  wait_state_ = nullptr;
  for (size_t i = 0, n = num_fiber_local_slots.load(std::memory_order_acquire); i != n; ++i) {
    saved_locals_[i] = fiber_local_slots[i].exchange(locals_[i]);
  }
  current_fiber = this;

#if defined(YB_CORO_TSAN)
  tsan_caller_ = __tsan_get_current_fiber();
  __tsan_switch_to_fiber(tsan_fiber_, 0);
#endif
#if defined(YB_CORO_ASAN)
  void* caller_fake_stack = nullptr;
  __sanitizer_start_switch_fiber(&caller_fake_stack, stack_base_, stack_size_);
#endif

  yb_coro_fiber_switch(&caller_sp_, fiber_sp_);

#if defined(YB_CORO_ASAN)
  __sanitizer_finish_switch_fiber(caller_fake_stack, nullptr, nullptr);
#endif
  current_fiber = nullptr;
#endif // YB_CORO_HAS_FIBERS
}

void Fiber::SwitchOut() {
#if YB_CORO_HAS_FIBERS
  trace_ = Trace::CurrentTrace();
  Trace::SetCurrentTrace(saved_trace_);
  wait_state_ = GetThreadWaitState();
  SetThreadWaitState(std::move(saved_wait_state_));
  saved_wait_state_ = nullptr;
  for (size_t i = 0, n = num_fiber_local_slots.load(std::memory_order_acquire); i != n; ++i) {
    locals_[i] = fiber_local_slots[i].exchange(saved_locals_[i]);
  }
  current_fiber = nullptr;

#if defined(YB_CORO_TSAN)
  __tsan_switch_to_fiber(tsan_caller_, 0);
#endif
#if defined(YB_CORO_ASAN)
  // A finished fiber passes nullptr so that ASAN drops its fake stack.
  __sanitizer_start_switch_fiber(
      finished_ ? nullptr : &sanitizer_fake_stack_, asan_caller_bottom_, asan_caller_size_);
#endif

  yb_coro_fiber_switch(&fiber_sp_, caller_sp_);

#if defined(YB_CORO_ASAN)
  __sanitizer_finish_switch_fiber(sanitizer_fake_stack_, &asan_caller_bottom_, &asan_caller_size_);
#endif
  current_fiber = this;
#endif // YB_CORO_HAS_FIBERS
}

void Fiber::Entry(Fiber* fiber) noexcept {
#if defined(YB_CORO_ASAN)
  __sanitizer_finish_switch_fiber(nullptr, &fiber->asan_caller_bottom_, &fiber->asan_caller_size_);
#endif
  current_fiber = fiber;
  try {
    fiber->function_();
  } catch (const std::exception& e) {
    LOG(FATAL) << "Unhandled exception on a fiber: " << e.what();
  } catch (...) {
    LOG(FATAL) << "Unhandled non-std exception on a fiber";
  }
  // Destroy the captured state while still on the fiber, where its destructors may park.
  fiber->function_ = nullptr;
  for (size_t i = 0, n = num_fiber_local_slots.load(std::memory_order_acquire); i != n; ++i) {
    if (fiber_local_slots[i].destroy) {
      fiber_local_slots[i].destroy();
    }
  }
  fiber->finished_ = true;
  fiber->SwitchOut();
  LOG(FATAL) << "Finished fiber resumed";
}

void Fiber::Wake() {
  auto state = state_.load(std::memory_order_acquire);
  for (;;) {
    switch (state) {
      case State::kParked:
        if (state_.compare_exchange_weak(state, State::kRunning, std::memory_order_acq_rel)) {
          ScheduleResume();
          return;
        }
        break;
      case State::kRunning:
        if (state_.compare_exchange_weak(state, State::kWakePending, std::memory_order_acq_rel)) {
          return;
        }
        break;
      case State::kWakePending:
        LOG(DFATAL) << "Fiber woken twice for one park";
        return;
    }
  }
}

void Fiber::ScheduleResume() {
  if (urgent_) {
    executor_->PostUrgent(&resume_task_);
  } else {
    executor_->Post(&resume_task_);
  }
}

bool OnFiber() {
  return current_fiber != nullptr && no_park_depth == 0;
}

bool InFiber() {
  return current_fiber != nullptr;
}

ScopedFiberNoPark::ScopedFiberNoPark() {
  ++no_park_depth;
}

ScopedFiberNoPark::~ScopedFiberNoPark() {
  --no_park_depth;
}

bool OnFiberInlineOk() {
  return OnFiber() && current_fiber->no_inline_depth_ == 0;
}

ScopedFiberNoInline::ScopedFiberNoInline() : fiber_(current_fiber) {
  if (fiber_) {
    ++fiber_->no_inline_depth_;
  }
}

ScopedFiberNoInline::~ScopedFiberNoInline() {
  if (fiber_) {
    --fiber_->no_inline_depth_;
  }
}

namespace {

// A token plus the fiber reference it holds, so a waker can always call Wake() on the fiber.
struct FiberWaitTokenHolder {
  explicit FiberWaitTokenHolder(Fiber* fiber) : token(fiber), fiber(fiber) {
    FiberAccess::Ref(fiber);
  }
  ~FiberWaitTokenHolder() { FiberAccess::Unref(fiber); }

  FiberWaitToken token;
  Fiber* const fiber;
};

} // namespace

FiberWaitTokenPtr NewFiberWaitToken() {
  DCHECK(current_fiber != nullptr);
  auto holder = std::make_shared<FiberWaitTokenHolder>(current_fiber);
  return FiberWaitTokenPtr(holder, &holder->token);
}

bool FiberWaitToken::Wake() {
  if (woken_.exchange(true, std::memory_order_acq_rel)) {
    return false;
  }
  FiberAccess::Wake(fiber_);
  return true;
}

namespace {

// Where sampled fiber parks happened and how long they lasted (--fiber_park_profile_every_n).
class ParkProfile {
 public:
  static ParkProfile& Instance() {
    static ParkProfile* instance = new ParkProfile();
    return *instance;
  }

  void Record(const StackTrace& stack, std::chrono::steady_clock::duration parked) {
    const auto ns = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(parked).count());
    std::lock_guard lock(mutex_);
    auto& site = sites_[std::string(stack.as_string_view())];
    if (site.count == 0) {
      site.stack = stack;
    }
    ++site.count;
    site.total_ns += ns;
    site.max_ns = std::max(site.max_ns, ns);
    if (!reporter_started_) {
      reporter_started_ = true;
      WARN_NOT_OK(Thread::Make("fiber", "park_profile", [this] { ReportLoop(); }),
                  "Failed to start the fiber park profile reporter");
    }
  }

 private:
  struct Site {
    StackTrace stack;
    uint64_t count = 0;
    uint64_t total_ns = 0;
    uint64_t max_ns = 0;
  };

  void ReportLoop() {
    for (;;) {
      const auto interval = std::max<uint32_t>(FLAGS_fiber_park_profile_report_s, 1);
      std::this_thread::sleep_for(std::chrono::seconds(interval));
      std::unordered_map<std::string, Site> sites;
      {
        std::lock_guard lock(mutex_);
        sites.swap(sites_);
      }
      if (sites.empty()) {
        continue;
      }
      std::vector<const Site*> sorted;
      uint64_t total_count = 0;
      uint64_t total_ns = 0;
      for (const auto& [_, site] : sites) {
        sorted.push_back(&site);
        total_count += site.count;
        total_ns += site.total_ns;
      }
      std::sort(sorted.begin(), sorted.end(), [](const Site* lhs, const Site* rhs) {
        return lhs->total_ns > rhs->total_ns;
      });
      const auto every_n = std::max<uint32_t>(FLAGS_fiber_park_profile_every_n, 1);
      std::string out = Format(
          "Fiber park profile over $0 s, 1 in $1 parks sampled: $2 samples at $3 sites, $4 ms "
          "parked in total\n",
          interval, every_n, total_count, sites.size(), total_ns / 1000000);
      constexpr size_t kMaxSites = 30;
      for (size_t i = 0; i != std::min(sorted.size(), kMaxSites); ++i) {
        const auto& site = *sorted[i];
        out += Format(
            "#$0 samples=$1 ($2%) parked_ms=$3 ($4%) mean_us=$5 max_us=$6\n$7\n", i + 1,
            site.count, site.count * 100 / total_count, site.total_ns / 1000000,
            total_ns ? site.total_ns * 100 / total_ns : 0, site.total_ns / site.count / 1000,
            site.max_ns / 1000, site.stack.Symbolize());
      }
      LOG(INFO) << out;
    }
  }

  std::mutex mutex_;
  std::unordered_map<std::string, Site> sites_;
  bool reporter_started_ = false;
};

thread_local uint32_t park_sample_counter = 0;

} // namespace

bool ParkFiber(const FiberWaitTokenPtr& token, std::chrono::steady_clock::time_point deadline) {
  auto* fiber = current_fiber;
  CHECK(fiber != nullptr) << "ParkFiber called off a fiber";
  DCHECK_EQ(FiberAccess::TokenFiber(*token), fiber);
  auto& timed_out = FiberAccess::TimedOut(*token);
  if (token->woken()) {
    return !timed_out;
  }

  FiberTimers::iterator timer;
  auto& timer_armed = FiberAccess::TimerArmed(*token);
  if (deadline != std::chrono::steady_clock::time_point::max()) {
    if (deadline <= std::chrono::steady_clock::now()) {
      if (FiberAccess::Woken(*token).exchange(true, std::memory_order_acq_rel)) {
        return !timed_out;
      }
      timed_out = true;
      return false;
    }
    timer = fiber_timers.emplace(deadline, token.get());
    timer_armed = true;
  }

  const auto profile_every_n = FLAGS_fiber_park_profile_every_n;
  const bool profiled = profile_every_n && ++park_sample_counter % profile_every_n == 0;
  StackTrace park_stack;
  std::chrono::steady_clock::time_point park_start;
  if (profiled) {
    park_stack.Collect(/* skip_frames= */ 1);
    park_start = std::chrono::steady_clock::now();
  }

  // A wake that belonged to an earlier park (its token was woken just before that park returned)
  // can resume the fiber once more; only this token's wake or timeout ends the park.
  do {
    FiberAccess::SwitchOut(fiber);
  } while (!token->woken());

  if (profiled) {
    ParkProfile::Instance().Record(park_stack, std::chrono::steady_clock::now() - park_start);
  }

  if (timer_armed) {
    fiber_timers.erase(timer);
    timer_armed = false;
  }
  return !timed_out;
}

std::chrono::microseconds FiberLockYieldFor() {
  return std::chrono::microseconds(FLAGS_fiber_lock_yield_us);
}

void YieldFiber() {
  if (!OnFiber()) {
    std::this_thread::yield();
    return;
  }
  auto token = NewFiberWaitToken();
  // The wake runs after what is already queued on the shard, and the resume after that.
  current_fiber->executor()->Post(new FunctorTask([token] { token->Wake(); }));
  ParkFiber(token);
}

void SleepFiber(std::chrono::steady_clock::duration duration) {
  if (!OnFiber()) {
    std::this_thread::sleep_for(duration);
    return;
  }
  ParkFiber(NewFiberWaitToken(), std::chrono::steady_clock::now() + duration);
}

std::chrono::steady_clock::time_point RunDueFiberTimers() {
  auto& timers = fiber_timers;
  if (timers.empty()) {
    return std::chrono::steady_clock::time_point::max();
  }
  auto now = std::chrono::steady_clock::now();
  while (!timers.empty() && timers.begin()->first <= now) {
    auto* token = timers.begin()->second;
    timers.erase(timers.begin());
    FiberAccess::TimerArmed(*token) = false;
    if (!FiberAccess::Woken(*token).exchange(true, std::memory_order_acq_rel)) {
      FiberAccess::TimedOut(*token) = true;
      FiberAccess::Wake(FiberAccess::TokenFiber(*token));
    }
  }
  return timers.empty() ? std::chrono::steady_clock::time_point::max() : timers.begin()->first;
}

size_t LiveFibersOnThisThread() {
  return live_fibers;
}

void FiberWaitQueue::Add(FiberWaitTokenPtr token) {
  std::lock_guard lock(mutex_);
  waiters_.push_back(std::move(token));
  size_.store(waiters_.size(), std::memory_order_seq_cst);
}

void FiberWaitQueue::Remove(const FiberWaitToken* token) {
  std::lock_guard lock(mutex_);
  auto it = std::find_if(waiters_.begin(), waiters_.end(), [token](const auto& waiter) {
    return waiter.get() == token;
  });
  if (it != waiters_.end()) {
    waiters_.erase(it);
    size_.store(waiters_.size(), std::memory_order_seq_cst);
  }
}

void FiberWaitQueue::WakeOne() {
  for (;;) {
    FiberWaitTokenPtr token;
    {
      std::lock_guard lock(mutex_);
      if (waiters_.empty()) {
        return;
      }
      token = std::move(waiters_.front());
      waiters_.erase(waiters_.begin());
      size_.store(waiters_.size(), std::memory_order_seq_cst);
    }
    // A waiter whose park already timed out does not count; wake the next one.
    if (token->Wake()) {
      return;
    }
  }
}

void FiberWaitQueue::WakeAll() {
  std::vector<FiberWaitTokenPtr> waiters;
  {
    std::lock_guard lock(mutex_);
    waiters.swap(waiters_);
    size_.store(0, std::memory_order_seq_cst);
  }
  for (const auto& token : waiters) {
    token->Wake();
  }
}

bool FiberAwaiter::Start(const TaskContext* context) {
  auto* executor = CurrentExecutor();
  if (!FibersSupported() || !executor || !executor->SupportsFibers() || current_fiber) {
    RunFunction();
    return false;
  }
  Fiber::Start(executor, [this] {
    RunFunction();
    suspension_.Resume();
  }, context);
  return true;
}

void FiberAwaiter::RunFunction() noexcept {
  try {
    function_();
  } catch (...) {
    exception_ = std::current_exception();
  }
}

} // namespace yb::coro
