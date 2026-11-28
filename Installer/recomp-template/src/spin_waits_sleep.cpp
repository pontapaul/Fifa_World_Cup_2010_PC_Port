// Spin waits of the title: sleep instead of burning a core.
//
// Copyright (c) 2026, world-cup-2010-pc-port contributors
// All rights reserved.
//
// BSD 3-Clause License
//
// Redistribution and use in source and binary forms, with or without
// modification, are permitted provided that the following conditions are met:
//
// 1. Redistributions of source code must retain the above copyright notice,
//    this list of conditions and the following disclaimer.
//
// 2. Redistributions in binary form must reproduce the above copyright notice,
//    this list of conditions and the following disclaimer in the documentation
//    and/or other materials provided with the distribution.
//
// 3. Neither the name of the copyright holder nor the names of its
//    contributors may be used to endorse or promote products derived from this
//    software without specific prior written permission.
//
// THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
// AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
// IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE
// ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE
// LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
// CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
// SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
// INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
// CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
// ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
// POSSIBILITY OF SUCH DAMAGE.

// The title waits in two places by spinning on `db16cyc` ("or r31,r13,r31"),
// the PowerPC hint that tells a hardware thread it is idle.  On the console
// that costs nothing that matters.  Recompiled, each is a tight loop that
// keeps a core at 100% for as long as the title has nothing to do: measured on
// a Steam Deck, "Main XThread" and "RenderThread" each sat on a full core for
// the whole session - two of the four cores, and watts taken away from the
// GPU, which shares the same power budget.
//
// The strong definitions below override the weak aliases emitted by
// DEFINE_REX_FUNC and wait for the same thing by sleeping.
//
// Not built on Windows, where a sleep is only as fine as the timer resolution
// the process asked for; the generated bodies are left alone there.
//
// Off switch: define REX_DISABLE_SPIN_WAITS_SLEEP to fall back to the
// generated bodies.

#if !defined(_WIN32) && !defined(REX_DISABLE_SPIN_WAITS_SLEEP)

#include <rex/hook.h>
#include <rex/ppc.h>

#include <chrono>
#include <cstdint>
#include <thread>

REX_EXTERN(sub_8281FC90);
REX_EXTERN(sub_82658868);
REX_EXTERN(__imp__sub_82723220);

// A sleep comes back late by its timer slack (50 us by default on Linux) plus
// the scheduler.
constexpr std::chrono::microseconds kWakeUpMargin(150);

// 1. The frame limiter, sub_826588F8(timer, rate): how the simulation and the
//    render loop hold their rate.  The guest body, 0x826588F8..0x826589A4:
//
//      target = timer->start (+0x00) + timer->frequency (+0x18) / rate
//      do {
//        sub_8281FC90(&now);            // reads the time base
//        if (now >= target) break;
//        256 x db16cyc
//      } while (true);
//      sub_82658868(timer);             // restart the timer
//
//    Replaced whole: sleep until shortly before the target, and poll only the
//    last stretch, which is shorter than the wake-up latency of a sleep.
REX_HOOK_RAW(sub_826588F8) {
  const uint32_t timer = ctx.r3.u32;
  const int64_t rate = ctx.r4.s32;
  const int64_t frequency = static_cast<int64_t>(REX_LOAD_U64(timer + 24));
  const int64_t start = static_cast<int64_t>(REX_LOAD_U64(timer + 0));

  // The same 128-byte frame the guest body opens: the callees build theirs
  // below it, and the counter is read into the slot at +80.
  const uint32_t caller_stack = ctx.r1.u32;
  const uint64_t caller_lr = ctx.lr;
  ctx.r1.u32 = caller_stack - 128;
  REX_STORE_U32(ctx.r1.u32, caller_stack);
  const uint32_t now_address = ctx.r1.u32 + 80;

  // The guest traps on a rate that is not positive; there is nothing to wait
  // for in that case.
  if (rate > 0 && frequency > 0) {
    const int64_t target = start + frequency / rate;
    for (;;) {
      ctx.r3.u64 = now_address;
      sub_8281FC90(ctx, base);
      const int64_t remaining = target - static_cast<int64_t>(REX_LOAD_U64(now_address));
      if (remaining <= 0) {
        break;
      }
      // Less than a second of ticks times 1e9 fits in 64 bits.
      const std::chrono::nanoseconds wait(remaining < frequency
                                              ? remaining * INT64_C(1000000000) / frequency
                                              : INT64_C(1000000000));
      if (wait > kWakeUpMargin) {
        std::this_thread::sleep_for(wait - kWakeUpMargin);
      } else {
        std::this_thread::yield();
      }
    }
  }

  ctx.r3.u64 = timer;
  sub_82658868(ctx, base);

  ctx.r1.u32 = caller_stack;
  ctx.lr = caller_lr;
}

// 2. One step of the Direct3D wait for the GPU, sub_82723220(wait): 32
//    db16cyc, then a look at how far the command processor has come.  Its
//    callers (sub_82731880 blocks on a fence this way, which is where the
//    render thread spends two thirds of a 60 fps frame) call it in a loop
//    until what they wait for has happened.
//
//    The guest body is kept; a wait that has already gone on for a while just
//    sleeps between its steps.  Steps of one wait follow each other within
//    microseconds, which is how they are told from the first step of the next
//    wait: short waits, the ones that would only be made longer by a sleep,
//    still spin.
REX_HOOK_RAW(sub_82723220) {
  // Measured on a Steam Deck in the heaviest cutscene: a shorter sleep, a
  // tighter timer slack or no sleep at all change the frame rate by less than
  // the run-to-run noise, so the values are simply the ones that cost least.
  constexpr uint32_t kSpinSteps = 256;
  constexpr std::chrono::microseconds kSameWaitGap(20);
  constexpr std::chrono::microseconds kStepSleep(50);
  thread_local std::chrono::steady_clock::time_point previous_step_end{};
  thread_local uint32_t steps = 0;

  const auto now = std::chrono::steady_clock::now();
  steps = now - previous_step_end < kSameWaitGap ? steps + 1 : 0;
  if (steps >= kSpinSteps) {
    std::this_thread::sleep_for(kStepSleep);
  }
  __imp__sub_82723220(ctx, base);
  previous_step_end = std::chrono::steady_clock::now();
}

#endif  // !_WIN32 && !REX_DISABLE_SPIN_WAITS_SLEEP
