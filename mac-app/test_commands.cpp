// Test commands for the macOS build only; the iOS app does not contain them.
//
// The retail executable still has Lua 5.1 with its compiler, and its "Debug" table. A line
// "lua <code>" or "luafile <path>" in the input script (input_script.cpp) runs a chunk in the game's
// script machine while the main loop waits for its next tick, and prints what the chunk returns.
// "Debug.LoadLevel('Albion', 'BowerLake', '')" opens any region, as the developers' own debug menu
// on the disc does (data/scripts/startup/debugmenulevellist.txt), so that more of the game can be
// loaded and its shaders recorded.
//
// Addresses belong to default.xex 0.0.0.18 (title 4D5307F1, media 0962B000).

#include "fable2_pch.h"

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include <rex/logging/log_category.h>

namespace fable2 {
extern void (*g_between_frames)(PPCContext& ctx, uint8_t* base);
}

namespace {

std::mutex g_mutex;
std::deque<std::string> g_code;
std::atomic<int> g_waiting{0};
std::vector<uint32_t> g_machines;  // the main lua_State of every script machine seen, by g_mutex
thread_local bool t_running = false;

// Lua 5.1 with 32-bit pointers and float numbers: lua_State has its top at +8, the global state at
// +16, the stack at +32; the global state points to its main thread after +92. A value is 8 bytes, the type
// second (4 is a string, whose text starts 16 bytes into the object).
REX_EXTERN(sub_82A204C0);         // luaL_loadbuffer(L, text, size, name)
REX_EXTERN(sub_8219AB58);         // luaD_pcall(L, function, argument, old top, error function)
constexpr uint32_t kCall = 0x82A1F278;  // f_call(L, {function, results})

uint32_t MainThread(uint8_t* base, uint32_t global) {
  if (global < 0x10000 || global >= 0xC0000000) return 0;
  for (uint32_t at = 92; at < 132; at += 4) {
    const uint32_t state = REX_LOAD_U32(global + at);
    if (state >= 0x10000 && state < 0xC0000000 && REX_LOAD_U32(state + 16) == global) return state;
  }
  return 0;
}

void RunChunk(PPCContext& ctx, uint8_t* base, uint32_t state, const std::string& code) {
  const PPCContext saved = ctx;
  // The text goes below the stack pointer, which is far from the end of the game thread's stack.
  const uint32_t room = (static_cast<uint32_t>(code.size()) + 256 + 15) & ~15u;
  ctx.r1.u64 = (ctx.r1.u32 - room - 512) & ~15u;
  const uint32_t name = ctx.r1.u32 + 256;
  const uint32_t call = name + 16;
  const uint32_t text = call + 16;
  std::memcpy(base + name, "=test", 6);
  std::memcpy(base + text, code.c_str(), code.size() + 1);
  const uint32_t top = REX_LOAD_U32(state + 8) - REX_LOAD_U32(state + 32);
  ctx.r3.u64 = state;
  ctx.r4.u64 = text;
  ctx.r5.u64 = code.size();
  ctx.r6.u64 = name;
  sub_82A204C0(ctx, base);
  uint32_t status = ctx.r3.u32;
  if (status == 0) {
    const uint32_t function = REX_LOAD_U32(state + 8) - 8;
    REX_STORE_U32(call, function);
    REX_STORE_U32(call + 4, 1);
    ctx.r3.u64 = state;
    ctx.r4.u64 = kCall;
    ctx.r5.u64 = call;
    ctx.r6.u64 = function - REX_LOAD_U32(state + 32);
    ctx.r7.u64 = 0;
    sub_8219AB58(ctx, base);
    status = ctx.r3.u32;
  }
  const uint32_t value = REX_LOAD_U32(state + 8) - 8;
  const uint32_t type = REX_LOAD_U32(value + 4);
  std::string result = "(type " + std::to_string(type) + ")";
  if (type == 4) {
    result = reinterpret_cast<const char*>(base + REX_LOAD_U32(value) + 16);
  } else if (type == 3) {
    const uint32_t bits = REX_LOAD_U32(value);
    float number;
    std::memcpy(&number, &bits, 4);
    result = std::to_string(number);
  } else if (type == 1) {
    result = REX_LOAD_U32(value) ? "true" : "false";
  } else if (type == 0) {
    result = "nil";
  }
  REXLOG_INFO("lua {:08X}: {}{}", state, status ? "ERROR " : "", result);
  REX_STORE_U32(state + 8, REX_LOAD_U32(state + 32) + top);
  ctx = saved;
}

void BetweenFrames(PPCContext& ctx, uint8_t* base) {
  if (g_waiting.load(std::memory_order_relaxed) == 0 || t_running) {
    return;
  }
  const uint32_t loop = ctx.lr;
  if (loop != 0x82356B2C && loop != 0x82278294) {
    return;
  }
  std::string code;
  std::vector<uint32_t> machines;
  {
    std::lock_guard lock(g_mutex);
    if (g_code.empty()) return;
    code = g_code.front();
    g_code.pop_front();
    machines = g_machines;
    --g_waiting;
  }
  t_running = true;
  for (const uint32_t state : machines) {
    if (MainThread(base, REX_LOAD_U32(state + 16)) != state) continue;  // closed since
    RunChunk(ctx, base, state, code);
  }
  t_running = false;
}

}  // namespace

// Every protected call and coroutine shows which script machine it belongs to.
REX_EXTERN(__imp__sub_82278B80);  // luaD_rawrunprotected(L, function, argument)
REX_HOOK_RAW(sub_82278B80) {
  thread_local uint32_t last = 0;
  if (const uint32_t global = REX_LOAD_U32(ctx.r3.u32 + 16); global != last) {
    last = global;
    uint32_t main = MainThread(base, global);
    if (main == 0) main = ctx.r3.u32;
    std::lock_guard lock(g_mutex);
    bool known = false;
    for (const uint32_t state : g_machines) known |= state == main;
    if (!known) {
      REXLOG_INFO("lua: script machine {:08X}", main);
      g_machines.push_back(main);
    }
  }
  __imp__sub_82278B80(ctx, base);
}

void RequestLua(const std::string& name, std::string rest) {
  fable2::g_between_frames = BetweenFrames;
  if (name == "luafile") {
    std::ifstream in(rest);
    std::stringstream text;
    text << in.rdbuf();
    rest = text.str();
  }
  std::lock_guard lock(g_mutex);
  g_code.push_back(rest);
  ++g_waiting;
}
