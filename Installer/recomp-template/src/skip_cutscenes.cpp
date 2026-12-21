// Skippable boot intro and substitution cutscene, with an on-screen prompt.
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

// Two cutscenes of the title cannot be skipped, and both double as loading
// screens.  Here A skips them, but never past the load they hide: a press that
// comes too early is remembered and acted upon when the load is done.
//
// Not built on Windows, where it has not been tried.
//
// Off switch: define REX_DISABLE_SKIP_CUTSCENES to fall back to the generated
// bodies.

#if !defined(_WIN32) && !defined(REX_DISABLE_SKIP_CUTSCENES)

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/guide_font.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/windowed_app_context.h>

#include <imgui.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>

REX_EXTERN(__imp__sub_8319BEC0);
REX_EXTERN(__imp__sub_82D21D38);
REX_EXTERN(__imp__sub_83664180);
REX_EXTERN(__imp__sub_83868DB8);
REX_EXTERN(__imp__sub_829DD288);
REX_EXTERN(__imp__sub_829D7B78);
REX_EXTERN(__imp__sub_829E2C78);
REX_EXTERN(__imp__sub_829D77B8);
REX_EXTERN(sub_829D5CC0);

namespace rex::kernel::xam {
uint32_t XGetLanguage_entry();  // xam_info.cpp: the game's current language (XLanguage)
}

namespace {

// ---------------------------------------------------------------------------
// On-screen prompt
// ---------------------------------------------------------------------------

enum class Prompt : uint32_t { kNone, kSkip, kLoading };

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// What one of the cutscenes wants shown.  It is refreshed by the guest update
// that also takes the press, so a value that has gone stale means a press
// would not be seen either (the guest thread is busy loading, or the cutscene
// is gone): nothing is shown then.
class PromptSource {
 public:
  void Set(Prompt prompt) {
    prompt_.store(prompt, std::memory_order_relaxed);
    updated_ms_.store(NowMs(), std::memory_order_relaxed);
  }
  Prompt Get() const {
    constexpr int64_t kStaleMs = 500;
    return NowMs() - updated_ms_.load(std::memory_order_relaxed) < kStaleMs
               ? prompt_.load(std::memory_order_relaxed)
               : Prompt::kNone;
  }

 private:
  std::atomic<Prompt> prompt_{Prompt::kNone};
  std::atomic<int64_t> updated_ms_{0};
};

PromptSource g_intro_prompt;
PromptSource g_substitution_prompt;

// Texts per game language (XLanguage: 1 EN, 3 DE, 4 FR, 5 ES, 6 IT, 9 PT).
// Others use English.
const char* PromptText(Prompt prompt) {
  const bool skip = prompt == Prompt::kSkip;
  switch (rex::kernel::xam::XGetLanguage_entry()) {
    case 3:
      return skip ? "\xC3\x9C" "BERSPRINGEN" : "LADEN...";
    case 4:
      return skip ? "PASSER" : "CHARGEMENT...";
    case 5:
      return skip ? "SALTAR" : "CARGANDO...";
    case 6:
      return skip ? "SALTA" : "CARICAMENTO...";
    case 9:
      return skip ? "SALTAR" : "A CARREGAR...";
    default:
      return skip ? "SKIP" : "LOADING...";
  }
}

// The same look as the button hints of the exit confirmation, which follow the
// footer of the game's menus: a ringed button and a label, on a slanted bar.
class SkipPromptDialog : public rex::ui::ImGuiDialog {
 public:
  explicit SkipPromptDialog(rex::ui::ImGuiDrawer* drawer) : rex::ui::ImGuiDialog(drawer) {}

 protected:
  void OnDraw(ImGuiIO& io) override {
    Prompt prompt = g_substitution_prompt.Get();
    if (prompt == Prompt::kNone) {
      prompt = g_intro_prompt.Get();
    }
    if (prompt == Prompt::kNone) {
      return;
    }

    // The title is 16:9; on other screens (the Deck's is 16:10) it is
    // letterboxed, and the prompt belongs to the picture, not to the bars.
    const float width = std::min(io.DisplaySize.x, io.DisplaySize.y * 16.0f / 9.0f);
    const float height = width * 9.0f / 16.0f;
    const float right = (io.DisplaySize.x + width) * 0.5f;
    const float bottom = (io.DisplaySize.y + height) * 0.5f;
    const float s = height / 720.0f;

    ImFont* font = rex::ui::g_guide_font ? rex::ui::g_guide_font : ImGui::GetFont();
    const char* text = PromptText(prompt);
    const float text_size = 24.0f * s;
    const float letter_size = 22.0f * s;
    const float radius = 15.0f * s;
    const float gap = 10.0f * s;
    const float padding = 18.0f * s;
    const float skew = 14.0f * s;
    const bool button = prompt == Prompt::kSkip;
    const float text_width = font->CalcTextSizeA(text_size, 3.4e38f, 0.0f, text).x;
    const float content = text_width + (button ? 2.0f * radius + gap : 0.0f);
    const float bar_width = content + 2.0f * padding;
    const float bar_height = 44.0f * s;
    const float x = right - 64.0f * s - bar_width;
    const float y = bottom - 48.0f * s - bar_height;
    const ImU32 yellow = IM_COL32(244, 196, 12, 255);

    ImDrawList* dl = ImGui::GetForegroundDrawList();
    const ImVec2 bar[4] = {ImVec2(x + skew, y), ImVec2(x + bar_width + skew, y),
                           ImVec2(x + bar_width, y + bar_height), ImVec2(x, y + bar_height)};
    dl->AddConvexPolyFilled(bar, 4, IM_COL32(12, 12, 14, 190));
    float cursor = x + padding + skew * 0.5f;
    const float middle = y + bar_height * 0.5f;
    if (button) {
      dl->AddCircle(ImVec2(cursor + radius, middle), radius, yellow, 24, 2.5f * s);
      const float letter_width = font->CalcTextSizeA(letter_size, 3.4e38f, 0.0f, "A").x;
      dl->AddText(font, letter_size,
                  ImVec2(cursor + radius - letter_width * 0.5f, middle - letter_size * 0.5f),
                  yellow, "A");
      cursor += 2.0f * radius + gap;
    }
    dl->AddText(font, text_size, ImVec2(cursor, middle - text_size * 0.5f),
                IM_COL32(255, 255, 255, 255), text);
  }
};

// Called from the guest updates.  The dialog is added once and stays for the
// life of the process; the exit confirmation of the runtime is always attached
// too, so this does not make the presenter repaint any more than it did.
void EnsurePromptDialog() {
  static std::atomic_bool created{false};
  if (created.load(std::memory_order_relaxed)) {
    return;
  }
  auto* state = REX_KERNEL_STATE();
  const rex::Runtime* runtime = state ? state->emulator() : nullptr;
  rex::ui::ImGuiDrawer* drawer = runtime ? runtime->imgui_drawer() : nullptr;
  rex::ui::WindowedAppContext* context = runtime ? runtime->app_context() : nullptr;
  if (!drawer || !context || created.exchange(true)) {
    return;
  }
  context->CallInUIThreadDeferred([drawer]() { new SkipPromptDialog(drawer); });
}

// ---------------------------------------------------------------------------
// Boot intro
// ---------------------------------------------------------------------------

// States of the boot flow (+24 of its object).  The guest loads behind them:
//
//   2  film               nothing is loading yet
//   3  legal screen       lets load 1 start; leaves after 4 s and load 1
//   4  film               lets load 2 start
//   5  legal screen       leaves after 4 s
//   6  film
//   7  title screen
//
// Nothing in the guest waits for load 2: the length of what follows is trusted
// to cover it.  Skipping has to check it instead.
//
// State 3 is left alone.  The menus lose the request to move on if it comes
// while that screen is still fading in (1.4 s and 2.6 s were both too early):
// film 2 never starts, nothing reports its end, and the boot stops there.
enum IntroState : uint32_t {
  kFilm1 = 2,
  kFilm2 = 4,
  kLegal2 = 5,
  kFilm3 = 6,
};

constexpr uint32_t kLoad2Done = 0x8398C4B0;

// The menus (Flash) animate from one screen to the next, and what reaches them
// before they are done gets lost as in state 3.  Film 1 cut after 70 to 157 ms
// of playing stopped the boot (4 runs out of 4), cut after 174 ms, 176 ms and
// 1.3 s it did not.  That is about ten frames, and it may well be frames that
// count, so what is on screen has to have been there for this long and for
// this many updates, whichever takes longer.
constexpr uint32_t kSettleMs = 1000;
constexpr uint32_t kSettleUpdates = 60;

enum class Request : uint32_t { kIdle, kPressed, kFinishFilm, kDone };

std::atomic_bool g_intro_listening{false};
std::atomic<Request> g_intro_request{Request::kIdle};

// Set while the film player updates, if its film has to end now.
thread_local bool t_finish_film = false;

constexpr uint16_t kButtonA = 0x1000;  // XINPUT_GAMEPAD_A

}  // namespace

// XInputGetState(user, state), which every read of the pad goes through.  The
// boot flow itself takes no button before the title screen.
// Local multiplayer (mp_test.cpp): every read of the pad goes through it.
uint32_t MpPadRead(uint8_t* base, uint32_t user, uint32_t state, uint32_t lr, uint32_t result);
REX_HOOK_RAW(sub_8319BEC0) {
  const uint32_t mp_lr = static_cast<uint32_t>(ctx.lr);
  const uint32_t user = ctx.r3.u32;
  const uint32_t state = ctx.r4.u32;
  __imp__sub_8319BEC0(ctx, base);
  ctx.r3.u64 = MpPadRead(base, user, state, mp_lr, ctx.r3.u32);

  static std::array<std::atomic<uint16_t>, 4> previous{};
  if (user >= previous.size()) {
    return;
  }
  const uint16_t buttons = ctx.r3.u32 == 0 && state ? REX_LOAD_U16(state + 4) : 0;
  const uint16_t pressed =
      buttons & ~previous[user].exchange(buttons, std::memory_order_relaxed);
  if ((pressed & kButtonA) && g_intro_listening.load(std::memory_order_relaxed)) {
    Request idle = Request::kIdle;
    g_intro_request.compare_exchange_strong(idle, Request::kPressed);
  }
}

// The update of the boot flow, sub_82D21D38(flow, elapsed ms): +24 is the
// state, +44 the time spent in it.
REX_HOOK_RAW(sub_82D21D38) {
  const uint32_t flow = ctx.r3.u32;
  const uint32_t state = REX_LOAD_U32(flow + 24);
  EnsurePromptDialog();

  static uint32_t previous_state = 0;
  static uint32_t updates = 0;
  if (state != previous_state) {
    previous_state = state;
    updates = 0;
    // A press is for what was on screen when it came.
    g_intro_request.store(Request::kIdle);
  }
  ++updates;

  const bool film = state == kFilm1 || state == kFilm2 || state == kFilm3;
  const bool legal = state == kLegal2;
  g_intro_listening.store(film || legal, std::memory_order_relaxed);

  const bool loaded = state == kFilm1 || REX_LOAD_U8(kLoad2Done) != 0;
  if (g_intro_request.load() == Request::kPressed && loaded) {
    if (film) {
      // The film player takes it from here, once the film has settled.
      REXLOG_INFO("[SKIP] intro, state {}", state);
      g_intro_request.store(Request::kFinishFilm);
    } else if (updates >= kSettleUpdates && REX_LOAD_U32(flow + 44) >= kSettleMs) {
      REXLOG_INFO("[SKIP] intro, state {}", state);
      // More than any display time; the state change starts it over.
      REX_STORE_U32(flow + 44, 0x40000000);
      g_intro_request.store(Request::kDone);
    }
  }

  switch (g_intro_request.load()) {
    case Request::kIdle:
      g_intro_prompt.Set(film || legal ? Prompt::kSkip : Prompt::kNone);
      break;
    case Request::kPressed:
      g_intro_prompt.Set(loaded ? Prompt::kNone : Prompt::kLoading);
      break;
    default:
      g_intro_prompt.Set(Prompt::kNone);
      break;
  }

  ctx.r3.u64 = flow;
  __imp__sub_82D21D38(ctx, base);
}

// The update of a film player, sub_83664180(player, ...).  When its film is
// over (sub_83868DB8 says so) it tears the decoders down and goes to the
// stopped state; the menus see that and tell the boot flow that the film
// ended.  A skipped film takes the very same path, only earlier.
//   +5 loops, +12 state (3 = playing), +16 state the menus see (2 = playing,
//   from the first frame on)
REX_HOOK_RAW(sub_83664180) {
  const uint32_t player = ctx.r3.u32;
  if (g_intro_listening.load(std::memory_order_relaxed)) {
    // One film at a time here, and each begins with updates that do not play.
    static thread_local uint32_t updates = 0;
    static thread_local int64_t playing_since_ms = 0;
    if (REX_LOAD_U32(player + 12) != 3 || REX_LOAD_U32(player + 16) != 2) {
      updates = 0;
    } else if (++updates == 1) {
      playing_since_ms = NowMs();
    }
    t_finish_film = g_intro_request.load(std::memory_order_relaxed) == Request::kFinishFilm &&
                    updates >= kSettleUpdates && NowMs() - playing_since_ms >= kSettleMs &&
                    REX_LOAD_U8(player + 5) == 0;
  }
  __imp__sub_83664180(ctx, base);
  t_finish_film = false;
}

REX_HOOK_RAW(sub_83868DB8) {
  __imp__sub_83868DB8(ctx, base);
  if (t_finish_film) {
    t_finish_film = false;
    Request finish = Request::kFinishFilm;
    if (g_intro_request.compare_exchange_strong(finish, Request::kDone)) {
      ctx.r3.u64 = 1;
    }
  }
}

// ---------------------------------------------------------------------------
// Substitution
// ---------------------------------------------------------------------------

// A substitution is a queue of tasks of the cutscene ("NIS") manager:
//
//   process 5        +12382 = 1: skipping is refused from here ...
//   process 6        the front end starts loading the new line-up
//   play sequence    the manager on the touchline (not always there)
//   [camera pan, if the load is still going on when the sequence ends]
//   delay marker     waits for the load
//   process 7
//   play sequence    the players change over
//   process 3        the substitution is over
//
// ... until TeamManagement::SubstitutionLoadEnd, which clears +12382.  Before
// it a press is dropped, with no sign that it was, and the sequence runs on.
//
// Here the press is remembered.  Once the load has ended, the title's own skip
// event is sent for each sequence of the substitution that starts playing.
// The title handles it as usual: it only drops tasks up to the next one that
// must run, so the delay marker and the process steps always do.

namespace {

// NIS manager.
constexpr uint32_t kNisQueueBegin = 3416;
constexpr uint32_t kNisQueueEnd = 3420;
constexpr uint32_t kNisState = 3468;
constexpr uint32_t kNisWaitingForFrontEnd = 3530;
constexpr uint32_t kNisNextProcess = 3540;
constexpr uint32_t kNisSkipPending = 3692;
constexpr uint32_t kNisOnline = 8389;
constexpr uint32_t kNisPauseRequested = 8516;
constexpr uint32_t kNisPaused = 12375;
constexpr uint32_t kNisSubstitutionLoading = 12382;
constexpr uint32_t kNisStateRunning = 2;

// Tasks.
constexpr uint32_t kTaskType = 4;
constexpr uint32_t kTaskPlaySequence = 1;
constexpr uint32_t kTaskDelayMarker = 16;
constexpr uint32_t kSequenceState = 1216;
constexpr uint32_t kSequencePlaying = 4;           // 3: asked for, not started yet
constexpr uint32_t kSequenceStopCountdown = 1564;  // negative: not stopping

constexpr uint32_t kProcessSubstitutionDone = 3;
constexpr uint32_t kProcessSubstitutionStart = 5;

// The object the title sends its events through: [[[this] + 4] + 20].
constexpr uint32_t kEventRoot = 0x839CADF4;

// Queued, possibly behind the cutscene of what stopped play (a foul, say),
// which can be skipped already: a press there is not for the substitution.
std::atomic_bool g_substitution_queued{false};
std::atomic_bool g_substitution_active{false};
std::atomic_bool g_substitution_skip{false};

void EndSubstitution() {
  g_substitution_queued = false;
  g_substitution_active = false;
  g_substitution_skip = false;
  g_substitution_prompt.Set(Prompt::kNone);
}

}  // namespace

// TeamManagement::SubNISPlayerList, sub_829E2C78(nis, list): type 2 (+0) builds
// the queue above.
void MpEvent(const char* name, uint32_t value);  // local multiplayer (mp_test.cpp)
REX_HOOK_RAW(sub_829E2C78) {
  MpEvent("substitution-list", REX_LOAD_U32(ctx.r4.u32));
  if (REX_LOAD_U32(ctx.r4.u32) == 2) {
    g_substitution_queued = true;
  }
  __imp__sub_829E2C78(ctx, base);
}

// A process step, sub_829D77B8(nis, step); -1 stands for the one put by.
REX_HOOK_RAW(sub_829D77B8) {
  uint32_t step = ctx.r4.u32;
  if (step == UINT32_MAX) {
    step = REX_LOAD_U32(ctx.r3.u32 + kNisNextProcess);
  }
  MpEvent("scene-step", step);
  __imp__sub_829D77B8(ctx, base);
  if (step == kProcessSubstitutionStart && g_substitution_queued) {
    g_substitution_queued = false;
    g_substitution_skip = false;
    g_substitution_active = true;
  } else if (step == kProcessSubstitutionDone && g_substitution_active) {
    EndSubstitution();
  }
}

// Presentation::PresSkipNISEvent, sub_829D7B78(nis, event).  Byte 0 is set by
// the title itself and a pause request sends the event too: neither is a press.
REX_HOOK_RAW(sub_829D7B78) {
  const uint32_t nis = ctx.r3.u32;
  if (g_substitution_active && !REX_LOAD_U8(ctx.r4.u32) && !REX_LOAD_U8(nis + kNisOnline) &&
      !REX_LOAD_U8(nis + kNisPauseRequested)) {
    g_substitution_skip = true;
  }
  __imp__sub_829D7B78(ctx, base);
}

// The update of the NIS manager, sub_829DD288(nis).
REX_HOOK_RAW(sub_829DD288) {
  const uint32_t nis = ctx.r3.u32;
  __imp__sub_829DD288(ctx, base);
  if (!g_substitution_active) {
    return;
  }
  EnsurePromptDialog();

  const uint32_t begin = REX_LOAD_U32(nis + kNisQueueBegin);
  const uint32_t end = REX_LOAD_U32(nis + kNisQueueEnd);
  const uint32_t state = REX_LOAD_U32(nis + kNisState);
  if (begin == end) {
    if (state == 0) {
      EndSubstitution();  // dropped before its last step, by the end of the match for one
    }
    return;
  }
  if (state != kNisStateRunning || REX_LOAD_U8(nis + kNisOnline) ||
      REX_LOAD_U8(nis + kNisPauseRequested) || REX_LOAD_U8(nis + kNisPaused)) {
    g_substitution_prompt.Set(Prompt::kNone);
    return;
  }

  const uint32_t task = REX_LOAD_U32(begin);
  const uint32_t type = task ? REX_LOAD_U32(task + kTaskType) : 0;
  const bool loading = REX_LOAD_U8(nis + kNisSubstitutionLoading) != 0;
  if (!g_substitution_skip) {
    g_substitution_prompt.Set(Prompt::kSkip);
    return;
  }
  g_substitution_prompt.Set(loading || type == kTaskDelayMarker ? Prompt::kLoading
                                                                : Prompt::kNone);

  // Only a sequence that is playing and is not being stopped already.
  if (loading || type != kTaskPlaySequence || REX_LOAD_U8(nis + kNisSkipPending) ||
      REX_LOAD_U8(nis + kNisWaitingForFrontEnd) ||
      REX_LOAD_U32(task + kSequenceState) != kSequencePlaying ||
      static_cast<int32_t>(REX_LOAD_U32(task + kSequenceStopCountdown)) >= 0) {
    return;
  }
  // The event is queued, and what it does shows up some updates later: do not
  // send it at every one until then.
  constexpr int64_t kResendMs = 1000;
  static uint32_t sent_task = 0;
  static int64_t sent_ms = 0;
  const int64_t now = NowMs();
  if (task == sent_task && now - sent_ms < kResendMs) {
    return;
  }
  sent_task = task;
  sent_ms = now;
  REXLOG_INFO("[SKIP] substitution, sequence {:08X}", task);

  // Presentation::SkipNISEvent, the way the update sends it for a press: three
  // bytes, all clear.  The audio and the game flow listen to it as well, so it
  // is not enough to call the manager.
  const uint64_t caller_r3 = ctx.r3.u64;
  const uint64_t caller_lr = ctx.lr;
  const uint32_t caller_stack = ctx.r1.u32;
  ctx.r1.u32 = caller_stack - 128;
  REX_STORE_U32(ctx.r1.u32, caller_stack);
  const uint32_t event = ctx.r1.u32 + 80;
  REX_STORE_U32(event, 0);
  ctx.r3.u64 = REX_LOAD_U32(REX_LOAD_U32(REX_LOAD_U32(kEventRoot) + 4) + 20);
  ctx.r4.u64 = event;
  ctx.r5.u64 = 0;
  sub_829D5CC0(ctx, base);
  ctx.r1.u32 = caller_stack;
  ctx.lr = caller_lr;
  ctx.r3.u64 = caller_r3;
}

#endif  // !_WIN32 && !REX_DISABLE_SKIP_CUTSCENES
