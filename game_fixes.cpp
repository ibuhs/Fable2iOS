// Fable II, default.xex 0.0.0.18 (title 4D5307F1, media 0962B000): game-specific host code.
//
// Every address belongs to that executable.

#include "fable2_pch.h"

#include <sched.h>
#include <time.h>

#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <unordered_set>

#include <rex/logging/log_category.h>

#include "game_fixes.h"

namespace {

using Clock = std::chrono::steady_clock;

void SleepMicroseconds(long microseconds) {
  const timespec pause = {0, microseconds * 1000};
  nanosleep(&pause, nullptr);
}

}  // namespace

// The XDK Direct3D library waits for the GPU (ring buffer space, fences) in loops that call
// sub_82B9B1B8 with a wait record its callers keep on their stack. It pauses with 32 db16cyc
// instructions, checks for a GPU hang, and returns 1 to keep waiting. The pause translates to
// nothing, so a waiting thread would spin a whole core. A check that says "keep waiting" yields
// during the first millisecond of a wait, so short waits end as soon as the GPU catches up, and
// sleeps 0.1 ms at a time after that. Checks more than 1 ms apart belong to different waits.
REX_EXTERN(__imp__sub_82B9B1B8);
REX_HOOK_RAW(sub_82B9B1B8) {
  thread_local u32 wait_record = 0;
  thread_local Clock::time_point wait_started;
  thread_local Clock::time_point last_check;
  const u32 record = ctx.r3.u32;
  __imp__sub_82B9B1B8(ctx, base);
  if (ctx.r3.u32 == 0) {
    wait_record = 0;
    return;
  }
  const auto now = Clock::now();
  if (record != wait_record || now - last_check > std::chrono::milliseconds(1)) {
    wait_record = record;
    wait_started = now;
  }
  if (now - wait_started < std::chrono::milliseconds(1)) {
    sched_yield();
  } else {
    SleepMicroseconds(100);
  }
  last_check = Clock::now();
}

// The lock on the renderer. The drawing thread (sub_8236FB40) holds it for the whole of each picture, the
// wait for the next tick included, lets it go and takes it again at once. The game thread needs it to begin or
// end a loading screen (sub_82370318). A lock let go while others wait stays free until one of them has
// woken, and here the drawing thread was always quicker: the game thread waited up to a minute and a half
// behind a black picture. On the console the lock goes to the thread that waits. So a thread about to take a lock
// that was let go for somebody else first gives that thread up to 20 ms to take it.
namespace {
std::atomic<u8*> g_guest_memory{nullptr};

void LetWaiterGoFirst(u8* base, u32 section) {
  // RTL_CRITICAL_SECTION: the count of owners and waiters, less one, at +16 and the owner at +24.
  const auto given_up = Clock::now() + std::chrono::milliseconds(20);
  while (static_cast<i32>(REX_LOAD_U32(section + 16)) >= 0 && REX_LOAD_U32(section + 24) == 0 &&
         Clock::now() < given_up) {
    SleepMicroseconds(20);
  }
}
}  // namespace

// The game's scoped lock: (lock object, section, whether to only try).
REX_EXTERN(__imp__sub_82200FD0);
REX_HOOK_RAW(sub_82200FD0) {
  g_guest_memory.store(base, std::memory_order_relaxed);
  if ((ctx.r5.u32 & 0xFF) == 0) {
    LetWaiterGoFirst(base, ctx.r4.u32);
  }
  __imp__sub_82200FD0(ctx, base);
}

// The drawing thread's own two calls (midasm_hook in the manifest). It has used the scoped lock before.
void Fable2TakeRendererLock(PPCRegister& section) {
  if (u8* base = g_guest_memory.load(std::memory_order_relaxed)) {
    LetWaiterGoFirst(base, section.u32);
  }
}

// SwitchToThread (sub_82CBD088). The game's two main loops (sub_82356598, sub_82277CA8) count ticks of 1/30 s
// and call it over and over until the next tick is due, as do a few waits for other threads. On the
// console the call gives the core to a thread of lower priority; here it returns at once, and the
// game thread took a whole core. Calls that follow each other closely are one wait: it yields for
// the first millisecond and sleeps 0.2 ms at a time after that.
namespace fable2 {
void (*g_between_frames)(PPCContext& ctx, u8* base) = nullptr;
}
REX_EXTERN(__imp__sub_82CBD088);
REX_HOOK_RAW(sub_82CBD088) {
  thread_local Clock::time_point wait_started;
  thread_local Clock::time_point last_call;
  if (fable2::g_between_frames != nullptr) {
    fable2::g_between_frames(ctx, base);
  }
  __imp__sub_82CBD088(ctx, base);
  const auto now = Clock::now();
  if (now - last_call > std::chrono::milliseconds(1)) {
    wait_started = now;
  } else if (now - wait_started > std::chrono::milliseconds(1)) {
    SleepMicroseconds(200);
  }
  last_call = Clock::now();
}

// XInputGetState (sub_822B3558) and XInputGetCapabilities (sub_821A8D90). Every question asks the app's UI thread
// for news of the controllers and waits for it, and the game asks about all four players every frame.
// A player without a controller is asked about again only twice a second.
namespace {
constexpr u32 kNotConnected = 1167;
std::array<std::atomic<i64>, 4> g_ask_again{};

i64 NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now().time_since_epoch()).count();
}

void AskController(PPCContext& ctx, u8* base, PPCFunc* ask) {
  const u32 user = ctx.r3.u32;
  if (user < 4 && NowMs() < g_ask_again[user].load(std::memory_order_relaxed)) {
    ctx.r3.u64 = kNotConnected;
    return;
  }
  ask(ctx, base);
  if (user < 4 && ctx.r3.u32 == kNotConnected) {
    g_ask_again[user].store(NowMs() + 500, std::memory_order_relaxed);
  }
}
}  // namespace

REX_EXTERN(__imp__sub_822B3558);
REX_HOOK_RAW(sub_822B3558) { AskController(ctx, base, __imp__sub_822B3558); }
REX_EXTERN(__imp__sub_821A8D90);
REX_HOOK_RAW(sub_821A8D90) { AskController(ctx, base, __imp__sub_821A8D90); }

// Thread names. The game names its threads through the SetThreadName exception (RaiseException,
// sub_82CC0D48), some of them from outside. In the runtime a new thread stores its own first name
// before it enters guest code; when both happen at the same moment, the same string is freed twice
// and the app aborts. Names only serve debuggers, so one that arrives before the thread has reached
// its XAPI entry (sub_82CCA3F0) is dropped.
namespace {
std::mutex g_thread_lock;
std::unordered_set<u32> g_started_threads;
}  // namespace

REX_EXTERN(__imp__sub_82CCA3F0);
REX_HOOK_RAW(sub_82CCA3F0) {
  const u32 thread = REX_LOAD_U32(ctx.r13.u32 + 256);
  {
    std::lock_guard guard(g_thread_lock);
    g_started_threads.insert(REX_LOAD_U32(thread + 332));
  }
  __imp__sub_82CCA3F0(ctx, base);
}

REX_EXTERN(__imp__sub_82CC0D48);
REX_HOOK_RAW(sub_82CC0D48) {
  constexpr u32 kSetThreadName = 0x406D1388;
  if (ctx.r3.u32 == kSetThreadName && ctx.r6.u32 != 0 && REX_LOAD_U32(ctx.r6.u32) == 0x1000) {
    const u32 target = REX_LOAD_U32(ctx.r6.u32 + 8);
    if (target != ~u32{0}) {
      std::lock_guard guard(g_thread_lock);
      if (!g_started_threads.contains(target)) {
        return;
      }
    }
  }
  __imp__sub_82CC0D48(ctx, base);
}

// XContentCreate (sub_82CBD108: user, drive name, content, flags, ...; the overlapped is the first
// argument on the stack). With an overlapped the runtime opens the package after this has returned
// and reads the drive name only then, but the name may be in the caller's stack frame. So the call
// comes back when the package is open.
REX_EXTERN(__imp__sub_82CBD108);
REX_HOOK_RAW(sub_82CBD108) {
  constexpr u32 kPending = 997;
  const u32 overlapped = REX_LOAD_U32(ctx.r1.u32 + 84);
  __imp__sub_82CBD108(ctx, base);
  if (ctx.r3.u32 != kPending || overlapped == 0) {
    return;
  }
  const auto start = Clock::now();
  while (REX_LOAD_U32(overlapped) == kPending) {
    if (Clock::now() - start > std::chrono::seconds(60)) {
      REXLOG_WARN("XContentCreate did not finish in 60 s");
      break;
    }
    SleepMicroseconds(1000);
  }
}

// Calls function r4 of a table of 12-byte entries, with the function at +8. Code generation took the
// jump for a switch inside the function and found no cases.
REX_HOOK_RAW(sub_831FD050) {
  constexpr u32 kTable = 0x8208F358;
  ctx.ctr.u64 = REX_LOAD_U32(kTable + ctx.r4.u32 * 12 + 8);
  REX_MUSTTAIL return rex::ppc::ResolveFunction(ctx.ctr.u32)(ctx, base);
}

// XUserReadProfileSettings(title, user, count, IDs, &bytes, buffer, overlapped). The game's own blobs
// (63E83FFD to 63E83FFF) are saved with 1,024 bytes, but the size asked for here counts the 1,000 a
// setting may hold. The runtime returns all 1,024, so reading them back on the next launch would write
// past the buffer. Ask for a buffer that holds them.
REX_EXTERN(__imp__sub_82CFAC78);
REX_HOOK_RAW(sub_82CFAC78) {
  const u32 bytes = ctx.r7.u32;
  __imp__sub_82CFAC78(ctx, base);
  constexpr u32 kInsufficientBuffer = 122;
  if (ctx.r3.u32 == kInsufficientBuffer && bytes) REX_STORE_U32(bytes, REX_LOAD_U32(bytes) + 256);
}

namespace fable2 {
void ResetGameFixes() {
  std::lock_guard guard(g_thread_lock);
  g_started_threads.clear();
}
}  // namespace fable2
