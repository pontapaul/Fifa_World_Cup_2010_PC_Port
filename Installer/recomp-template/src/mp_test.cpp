// Local multiplayer (experimental): two machines on the same network play the same match by
// exchanging pad input step by step, each with its own copy of the game. See section 5 of
// linux/README.md for what it does and its limits; the on-screen lobby is in mp_lobby.cpp.
//
// This file grew out of test hooks, and it shows: it still carries the options of the test
// bench it was developed with (the FWC_* environment variables below; a lobby session needs
// none of them), and its log lines start with FWCTEST and are in Italian, because the test
// scripts read them.
//
// What is known about the game (measured in WSL):
//  - sub_82A4F560 sets up every match (also the arena and the menu backgrounds) and seeds the
//    FifaSimRand generator with sub_82E7ABB0; the seed comes from the AI_RANDOMSEED option.
//  - sub_8265EFF8 is the main update. While the match is running, on every update
//    sub_82652F30 receives a sync message (the one the online code derives SyncFrame from):
//    their sequence number since the start of the match is the same on every machine (the
//    kick-off is always at 1804). While the simulation is stopped (half time, pause) the
//    updates go on, the messages do not.
//  - The pads are read by a separate thread (InputThread, sub_8265ACA0, 30 times a second),
//    which also acts as a metronome: without its reads the update runs free.
//  - Every pad read goes through XInputGetState (hook in skip_cutscenes.cpp -> MpPadRead).
//
// What the hooks do:
//  - FWC_SEED=<n>: match seed.
//  - In the log: when the generator stops and restarts, at which sync message and with what
//    state (the fingerprint of the match up to that point).
//  - FWC_PAD_GAME=<n>: the match that tape and network work on (seeding number; 4 on the
//    World Cup path). In that match the pads are read by the update itself, once per
//    update, and the pace (30 per second) is kept by the hook.
//    Every read has a key: (sync messages received, updates elapsed since the last message).
//    The first number advances while the match is running, the second while it is stopped.
//  - FWC_PAD_REC=<file>: records the pad state per (player, key).
//    FWC_PAD_PLAY=<file>: on every read returns the state recorded for that key.
//  - FWC_NET=listen:<port> or connect:<address>:<port>: live exchange with another
//    instance. The real pad of this machine (player 1 for the game) becomes player
//    FWC_NET_ME (0 or 1) of the shared match, with FWC_NET_DELAY updates of delay (2);
//    the other player comes from the network and the read waits for it. Every 60 sync
//    messages the two instances exchange the generator fingerprint and write to the log
//    if it does not match (DESYNC).
//  - FWC_DB_DUMP=<prefix>: saves the block the game uses to set up every match.

#include <rex/hook.h>
#include <rex/logging.h>
#include <rex/ppc.h>
#include <rex/ppc/func.h>
#include <rex/system/kernel_state.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

REX_EXTERN(__imp__sub_82664D90);
REX_EXTERN(__imp__sub_82E7ABB0);
REX_EXTERN(__imp__sub_82652F30);
REX_EXTERN(__imp__sub_8265EFF8);
REX_EXTERN(__imp__sub_82658E48);
REX_EXTERN(__imp__sub_829D6838);
REX_EXTERN(__imp__sub_82A3F9F0);
REX_EXTERN(__imp__sub_833DCF68);
REX_EXTERN(__imp__sub_8268F008);
REX_EXTERN(__imp__sub_82DCDF40);
REX_EXTERN(__imp__sub_82DCDF88);

// The lobby (mp_lobby.cpp).
bool MpLobbyPad(uint8_t* base, uint32_t user, uint32_t state, uint32_t result);
void MpLobbyFlash(const char* name);
uint16_t MpLobbyMask();
void DumpTwisters(uint32_t match);
std::string MpLobbyDataRoot();                    // the game's user data folder
void MpLobbyUseDataRoot(const std::string& dir);  // from now on the saves live there
// Defined further below, outside the anonymous namespace.
uint64_t FeStatus();
int64_t MpNowMs();

namespace {

constexpr uint32_t kFifaSimRandVtable = 0x82583858;
constexpr uint32_t kNeutralSyncs = 60;  // the first two seconds of the match: pads at rest

std::atomic<uint32_t> g_rand{0};
std::atomic<uint32_t> g_seedings{0};
std::atomic<uint32_t> g_syncs{0};      // sync messages received by the current match
std::atomic<uint64_t> g_key{0};        // key of the reads of this update
std::atomic<uint64_t> g_apply{0};      // key at which the pad read in this update applies
std::atomic<bool> g_own_polls{false};  // the pads are read by the update, not by InputThread
std::atomic<uint32_t> g_frame{0};      // update number within the tape/network match
std::atomic<uint32_t> g_substate{0};   // match flow state (sub_82D14158): 15 = in match
std::atomic<bool> g_left_match{false}; // the match was in play and has left it (half time, switch)
std::atomic<bool> g_flow_seen{false};  // in this match the flow has already had a state other than 0
std::atomic<bool> g_tick_frame{false}; // this update advances the simulation
// The internal pause of the simulation (sub_82A3F9F0 and the byte at +3734): other threads
// set and clear it whenever they happen to, and one machine restarts one update before the other.
std::atomic<bool> g_step_frame{false};  // this update does a real step (not paused)
std::atomic<uint32_t> g_sim{0};         // the simulation object, from the first step
std::atomic<int> g_pause_agreed{-1};    // -1 the game decides; 0/1 the pause agreed for the step
std::atomic<uint32_t> g_pause_writes{0};  // writes of the byte at +3734 by its handlers
thread_local bool t_in_tick = false;
thread_local bool t_in_update = false;  // inside the main update of the network match
thread_local bool t_flushing = false;   // the hooks are flushing the command queue
std::atomic<bool> g_no_flush{false};    // flushing it starts an update: do not do it
// The game state lives in an object with the command at +604, the state at +608 and, at +620,
// the state set aside when the game stops: "paused" means +604 and +608 both zero. The resume
// (sub_833D4A80: +608 goes back to the value at +620) arrives whenever it happens to; over the
// network it is held pending and applied in the same update on both machines.
std::atomic<uint32_t> g_resume_pending{0};
std::atomic<uint32_t> g_resume_obj{0};
// The match seed: FWC_SEED on the host (or on all, without FWC_DB_SEND); the guest, with
// FWC_DB_SEND, uses the one that arrives together with the match block.
std::atomic<uint32_t> g_session_seed{0};
std::atomic<bool> g_have_seed{false};
bool HaveSeed() {
  static const bool from_env = [] {
    if (const char* text = std::getenv("FWC_SEED")) {
      g_session_seed.store(static_cast<uint32_t>(std::strtoul(text, nullptr, 0)));
      g_have_seed.store(true);
    }
    return true;
  }();
  (void)from_env;
  return g_have_seed.load();
}
uint32_t SessionSeed() { return HaveSeed() ? g_session_seed.load() : 0; }
// The side-selection screen ("Select Sides") done together: open on this machine, and the pad
// exchange in the menus that starts there and ends at the arena.
std::atomic<bool> g_sides_open{false};
std::atomic<bool> g_mirror{false};
// The session decided by the lobby (mp_lobby.cpp) instead of by the test bench variables: it
// counts as FWC_DB_SEND, FWC_SIDES_TOGETHER, FWC_MENU_MIRROR and FWC_AUTO_START together, and
// the network match (FWC_PAD_GAME) is the second one set up after the side screen opens.
std::atomic<bool> g_scene_active{false};       // an in-match scene's process is running (MpEvent)
std::atomic<bool> g_match_menu{false};         // a menu inside the network match is open here (MatchMenuStatus)
std::atomic<uint32_t> g_match_menu_count{0};   // the screens' announcement count when it opened
std::atomic<bool> g_lobby{false};
std::atomic<uint32_t> g_match_index{0};  // how many times the side screen has been opened
std::atomic<bool> g_profile_wait{false};  // the guest is (again) receiving the host's saves
std::atomic<int64_t> g_resend_at{0};      // the host left the tournament (when): saves to be resent
std::mutex g_send_mutex;                  // one packet (or a whole profile) at a time on the link
// Link state, for the lobby: 0 nothing, 1 listening, 2 connecting,
// 3 connected, 4 wrong password, 5 connection failed, 6 connection lost.
std::atomic<int> g_link{0};
std::atomic<uint64_t> g_password{0};  // fingerprint of the lobby password
std::atomic<bool> g_join_pending{false};  // the connection in progress is a join from the lobby
std::mutex g_names_mutex;
char g_my_name[17] = {}, g_peer_name[17] = {};
std::string g_profile_dir;  // user data folder decided by the lobby
void EnterGuestMode();
// The "FE" update (screens, match flow, pause menu: sub_8265E810) in the network match: made
// by the main update itself in the updates that advance the simulation, by its own thread in
// the others. See the sub_8265E810 hook.
std::timed_mutex g_fe_mutex;            // one FE update at a time, whoever makes it
std::atomic<bool> g_fe_inline{false};   // this update makes it itself
// The sending of the in-game lineup change held pending (see the hook of sub_82A5E038).
std::atomic<uint32_t> g_lineup_pending{0};
std::atomic<uint32_t> g_lineup_obj{0};
thread_local bool t_lineup_apply = false;
REX_EXTERN(__imp__sub_82A5E038);
// The same for the end of the loading of a substitution (sub_829D6838).
std::atomic<uint32_t> g_load_pending{0};
std::atomic<uint32_t> g_load_obj{0};
bool PauseSync() {
  static const bool on = std::getenv("FWC_PAUSE_FREE") == nullptr;
  return on;
}
std::atomic<uint64_t> g_last_hash{0};  // generator fingerprint at the last message
std::atomic<uint32_t> g_last_counter{0};  // game step counter at the last message

constexpr uint64_t Key(uint32_t syncs, uint32_t idle) { return uint64_t(syncs) << 24 | idle; }

// The draws of the match generator in the last sync messages: who asked for them (return
// address and that of its caller) and from which thread. At the first divergence they end up
// in <FWC_RING>-draws.txt: where the two instances stop matching is the piece of game that
// behaved differently.
struct Draw {
  uint32_t lr, caller, thread;
  uint32_t chain[4];  // the callers further up: the direct one is almost always a helper
};
std::mutex g_draw_mutex;
std::map<uint32_t, std::vector<Draw>> g_draws;  // by message count
std::vector<std::thread::id> g_draw_threads;

void DumpDraws(const char* prefix, uint64_t first) {
  std::lock_guard lock(g_draw_mutex);
  std::FILE* f = std::fopen((std::string(prefix) + "-draws.txt").c_str(), "w");
  if (!f) return;
  std::fprintf(f, "# prima divergenza al messaggio %llu, %zu thread hanno estratto\n",
               static_cast<unsigned long long>(first), g_draw_threads.size());
  for (const auto& [syncs, draws] : g_draws) {
    std::fprintf(f, "%u %zu", syncs, draws.size());
    for (const Draw& d : draws) {
      std::fprintf(f, " %08X/%08X/%u/%08X/%08X/%08X/%08X", d.lr, d.caller, d.thread, d.chain[0],
                   d.chain[1], d.chain[2], d.chain[3]);
    }
    std::fputc('\n', f);
  }
  std::fclose(f);
}

// The contributions to the game's sync sum (sub_82A67290: chained sum over ball position and
// velocity and little else) in the last steps: who asked for it and the summed data.
// At the first divergence they end up in <FWC_RING>-sums.txt: the first differing contribution
// says which quantity diverged first and at which step.
struct Sum {
  uint32_t lr, length, data, after;
};
std::map<uint32_t, std::vector<Sum>> g_sums;  // by step counter; under g_draw_mutex

// The last ball record passed to the sum (sub_82A67318 gives it in seven pieces, one per
// call): [ball+76], position x y z and velocity x y z, as float bits. Under g_draw_mutex.
struct Ball {
  uint32_t v[7];
  bool operator==(const Ball& other) const { return std::memcmp(v, other.v, sizeof(v)) == 0; }
};
Ball g_ball{};

void DumpSums(const char* prefix, uint64_t first) {
  std::lock_guard lock(g_draw_mutex);
  std::FILE* f = std::fopen((std::string(prefix) + "-sums.txt").c_str(), "w");
  if (!f) return;
  std::fprintf(f, "# prima divergenza al passo %llu\n", static_cast<unsigned long long>(first));
  for (const auto& [syncs, sums] : g_sums) {
    std::fprintf(f, "%u %zu", syncs, sums.size());
    for (const Sum& s : sums) {
      std::fprintf(f, " %08X/%u/%08X/%04X", s.lr, s.length, s.data, s.after);
    }
    std::fputc('\n', f);
  }
  std::fclose(f);
}

uint32_t Load(const uint8_t* base, uint32_t address) {
  uint32_t value;
  std::memcpy(&value, base + address, 4);
  return __builtin_bswap32(value);
}

// State of a pad by key.
struct PadRead {
  uint8_t seeding, user, result, pad[5];
  uint64_t key;
  uint8_t state[16];  // X_INPUT_STATE as laid out in guest memory: packet and pad
};
static_assert(sizeof(PadRead) == 32);
// For the "per step" states: at which update they were read from the pad (in the spare bytes).
uint32_t SampledAt(const PadRead& read) {
  uint32_t frame;
  std::memcpy(&frame, read.pad + 1, 4);
  return frame;
}
void SetSampledAt(PadRead& read, uint32_t frame) { std::memcpy(read.pad + 1, &frame, 4); }

// The latest state with key <= the requested one.
const PadRead* Latest(const std::map<uint64_t, PadRead>& table, uint64_t key) {
  auto after = table.upper_bound(key);
  if (after == table.begin()) return nullptr;
  return &std::prev(after)->second;
}

struct Tape {
  std::mutex mutex;
  uint32_t game = 0;
  std::FILE* record = nullptr;
  bool playing = false;
  std::map<uint64_t, PadRead> keys[4];  // per player
  uint32_t recorded = 0, replaced = 0, missing = 0;
  uint64_t last_key[4] = {~0ull, ~0ull, ~0ull, ~0ull};
};

Tape& TheTape() {
  static Tape tape;
  static std::once_flag once;
  std::call_once(once, [] {
    if (const char* game = std::getenv("FWC_PAD_GAME")) tape.game = std::atoi(game);
    if (const char* path = std::getenv("FWC_PAD_REC")) tape.record = std::fopen(path, "wb");
    if (const char* path = std::getenv("FWC_PAD_PLAY")) {
      if (std::FILE* f = std::fopen(path, "rb")) {
        PadRead read;
        while (std::fread(&read, sizeof(read), 1, f) == 1) {
          if (read.seeding == tape.game && read.user < 4) tape.keys[read.user].emplace(read.key, read);
        }
        std::fclose(f);
        tape.playing = true;
      }
    }
    REXLOG_INFO("FWCTEST nastro: partita {} registra {} riproduce {} ({} stati del giocatore 1)",
                tape.game, tape.record ? 1 : 0, tape.playing ? 1 : 0, tape.keys[0].size());
  });
  return tape;
}

// Live exchange.
struct Wire {
  uint32_t kind;  // 1 = pad state, 2 = generator fingerprint
  uint32_t result;
  uint64_t key;   // for the fingerprint: the number of the sync message
  uint64_t hash;
  uint8_t state[16];
};
static_assert(sizeof(Wire) == 40);
constexpr uint32_t kProtocol = 1;  // version of the exchange, in the greeting

struct Net {
  std::atomic<bool> enabled{false};
  std::atomic<int> fd{-1};
  uint32_t me = 0, delay = 2;
  std::mutex mutex;
  std::condition_variable arrived;
  std::map<uint64_t, PadRead> own, remote;            // per update
  std::map<uint64_t, PadRead> own_step, remote_step;  // per simulation step
  // The last update that made a step, and the last resume after a long pause
  // (update and step): the per-step states read before it are no longer valid.
  uint64_t step_frame = 0, resume_frame = 0, resume_step = 0;
  // The other machine has left the match (packet 11): it is no longer waited for.
  bool remote_left = false;
  std::map<uint64_t, uint64_t> own_hash, remote_hash;
  std::map<uint64_t, Ball> own_sum, remote_sum;  // ball state, per step
  uint32_t sum_checked = 0, sum_low = 0;
  uint64_t dump_at = 0;  // step at which to save the log after the first differing ball
  // The camera's view after each step (fingerprint): the sticks are relative to it.
  std::map<uint64_t, uint32_t> own_view, remote_view;
  uint32_t view_checked = 0, view_low = 0;
  uint64_t view_equal = 0;  // the last step at which the two views were the same
  int64_t dump_ms = 0;   // ... and when it was decided: if the match stops, it is saved by the clock
  // End of the loading of a substitution: at which sync message it arrived here
  // (by sequence number) and on the other side, and the one still to be applied.
  std::map<uint32_t, uint32_t> remote_loaded;
  uint32_t loads = 0, pending_nis = 0, pending_at = 0, pending_load = 0;
  // The match block sent by the host (FWC_DB_SEND).
  std::string blob;
  bool blob_ready = false;
  int32_t sides[4] = {-1, -1, -1, -1};  // the pad sides confirmed by the other instance
  bool sides_ready = false;
  int32_t my_sides[4] = {-1, -1, -1, -1};  // those confirmed here
  bool my_sides_ready = false;
  // Pad exchange in the menus (side screen): the last state of the real pad here and there.
  uint8_t menu_local[16] = {}, menu_remote[16] = {};
  uint32_t menu_local_result = 0, menu_remote_result = 0;
  bool menu_remote_on = false;
  // The menu gate: the state of the other machine's screens (FeStatus) and since when
  // the gate has been closed.
  uint64_t menu_remote_status = 0;
  int64_t menu_gate_since = 0, menu_disabled_since = 0, menu_press_ms = 0, menu_apart_since = 0;
  uint32_t menu_gate_offset = 0;  // difference of the counts when the machines are aligned
  int64_t menu_lone_ms = 0;       // the last time only one of the two had a popup
  int64_t menu_uneven_since = 0;  // since when the two machines' popups have not matched
  int64_t menu_db_since = 0;      // since when the in-memory tournaments of the two differ
  bool menu_db_gave_up = false;   // ... and did not align in time: no longer waited for
  int64_t menu_resend_until = 0;  // the saves are being resent to the guest: keys wait
  int64_t menu_auto_ms = 0;       // the last time the guest closed one of its popups by itself
  bool menu_press_local = false;  // the key in progress counts only for the host
  bool menu_press = false, menu_press_pass = false;  // a key is in progress; it has passed
  uint8_t menu_held[16] = {};                        // the state that passes while it lasts
  // Profile and saves of the host (FWC_PROFILE_DIR): have they all arrived?
  std::atomic<bool> profile_ready{false};
  // The last states given to the game for the two players, by key: at the first divergence
  // they end up in a file (FWC_RING=<prefix>) to be compared with the other instance's.
  struct Given {
    uint8_t state[2][16];
    uint8_t result[2];
    uint8_t seen;
  };
  std::map<uint64_t, Given> given;
  bool dumped = false;
  // For each update of the other instance: would its match like to advance? (sub_8265EFF8)
  std::map<uint32_t, uint64_t> remote_want;  // (counter << 2) | paused << 1 | wants to advance
  // The menus inside the match (pause, half time, team management). For each update of the
  // other instance: are its screens in such a menu, ready for a key, and how many
  // announcements have they made since it opened (MatchMenuStatus). And the gate that comes
  // out of it for the current update, the same on both machines, with one key filter per pad.
  std::map<uint32_t, uint32_t> remote_ui;
  bool match_menu = false, match_gate = false;
  struct KeyFilter {
    uint64_t key = ~0ull, start = 0;
    bool pressing = false, pass = false;
    uint8_t held[12] = {}, out[12] = {};
  } key_filter[2];
  uint32_t pause_logs = 0, phase_apart = 0, resume_ticks = 0, resume_wait = 0;
  bool remote_started = false;
  uint32_t held = 0, held_there = 0, apart = 0;
  bool apart_waiting = false;
  // Agreed pause (sub_829A06B0): it starts paused (cycle 1), odd cycles are pauses.
  bool paused = true, pause_asked = false, ready_sent = false, ready_last = false;
  uint32_t cycle = 1, pause_at = 0;
  std::map<uint32_t, uint32_t> remote_pause;  // cycle -> message at which the other asked for it
  std::map<uint32_t, bool> remote_ready;      // cycle -> the other is ready to resume
  // Match stopped: at what count and with what fingerprint, here and on the other side.
  uint32_t freeze_remote = 0, freezes = 0;
  uint64_t freeze_remote_hash = 0;
  bool freeze_remote_new = false;
  uint64_t sampled = ~0ull;
  uint32_t waits = 0, timeouts = 0, desyncs = 0, checked = 0;
  uint64_t waited_us = 0, worst_us = 0;
};

// The packets that concern a match (1 to 10) carry in the high half of "kind" the sequence
// number of the match in the session (how many times the side screen has been opened):
// those of another match are discarded, so that several can be played in one session.
bool MatchKind(uint32_t kind) { return kind >= 1 && kind <= 11; }

// The other machine will send nothing more for this match: link dropped, or it has left the
// match. Whoever is waiting for it stops.
bool Gone(const Net& net) { return net.fd.load() < 0 || net.remote_left; }

void Send(Net& net, const Wire& original) {
  const int fd = net.fd.load();
  if (fd < 0) return;
  Wire wire = original;
  if (MatchKind(wire.kind)) wire.kind |= g_match_index.load() << 16;
  std::lock_guard sending(g_send_mutex);
  const char* data = reinterpret_cast<const char*>(&wire);
  for (size_t sent = 0; sent < sizeof(wire);) {
    const ssize_t n = ::send(fd, data + sent, sizeof(wire) - sent, MSG_NOSIGNAL);
    if (n <= 0) return;
    sent += static_cast<size_t>(n);
  }
}

// With the mutex held, when the side screen opens in a lobby session: everything Net keeps
// for a match goes back to how it was at the start, for the next one.
void ResetNetMatch(Net& net) {
  net.own.clear();
  net.remote.clear();
  net.own_step.clear();
  net.remote_step.clear();
  net.own_hash.clear();
  net.remote_hash.clear();
  net.own_sum.clear();
  net.remote_sum.clear();
  net.sum_checked = net.sum_low = 0;
  net.dump_at = 0;
  net.own_view.clear();
  net.remote_view.clear();
  net.view_checked = net.view_low = 0;
  net.view_equal = 0;
  net.remote_loaded.clear();
  net.loads = net.pending_nis = net.pending_at = net.pending_load = 0;
  net.blob.clear();
  net.blob_ready = false;
  for (int32_t& side : net.sides) side = -1;
  for (int32_t& side : net.my_sides) side = -1;
  net.sides_ready = net.my_sides_ready = false;
  net.given.clear();
  net.dumped = false;
  net.remote_want.clear();
  net.pause_logs = net.phase_apart = net.resume_ticks = net.resume_wait = 0;
  net.remote_started = false;
  net.held = net.held_there = net.apart = 0;
  net.apart_waiting = false;
  net.paused = true;
  net.pause_asked = net.ready_sent = net.ready_last = false;
  net.cycle = 1;
  net.pause_at = 0;
  net.remote_pause.clear();
  net.remote_ready.clear();
  net.freeze_remote = net.freezes = 0;
  net.freeze_remote_hash = 0;
  net.freeze_remote_new = false;
  net.sampled = ~0ull;
  net.step_frame = net.resume_frame = net.resume_step = 0;
  net.remote_left = false;
  net.waits = net.timeouts = net.desyncs = net.checked = 0;
  net.waited_us = net.worst_us = 0;
}

// With the mutex held, at the first difference of any kind: saves draws, contributions
// to the sync sum and inputs given to the game in the last steps.
void DumpRing(Net& net, uint64_t first) {
  if (net.dumped) return;
  net.dumped = true;
  const char* prefix = std::getenv("FWC_RING");
  if (!prefix) return;
  DumpDraws(prefix, first);
  DumpSums(prefix, first);
  if (std::FILE* f = std::fopen((std::string(prefix) + ".txt").c_str(), "w")) {
    std::fprintf(f, "# prima divergenza al messaggio %llu\n",
                 static_cast<unsigned long long>(first));
    for (const auto& [key, g] : net.given) {
      std::fprintf(f, "%u.%u", static_cast<uint32_t>(key >> 24),
                   static_cast<uint32_t>(key & 0xFFFFFF));
      for (int u = 0; u < 2; ++u) {
        std::fprintf(f, "  g%d %s r%u ", u + 1, (g.seen >> u) & 1 ? "" : "(non letto)",
                     g.result[u]);
        for (int i = 4; i < 16; ++i) std::fprintf(f, "%02x", g.state[u][i]);
      }
      std::fputc('\n', f);
    }
    std::fclose(f);
  }
}

// With the mutex held: the same for the camera's view after each step (packet 12).
void CompareViews(Net& net) {
  for (auto mine = net.own_view.begin(); mine != net.own_view.end();) {
    const auto theirs = net.remote_view.find(mine->first);
    if (theirs == net.remote_view.end()) {
      ++mine;
      continue;
    }
    ++net.view_checked;
    if (theirs->second == mine->second) {
      if (mine->first > net.view_equal) net.view_equal = mine->first;
    } else if (++net.view_low <= 20) {
      REXLOG_INFO("FWCTEST DIVERSO lo stato della telecamera al passo {}: qui {:08X}, di la' {:08X}", mine->first,
                  mine->second, theirs->second);
    }
    net.remote_view.erase(theirs);
    mine = net.own_view.erase(mine);
  }
  while (net.own_view.size() > 900) net.own_view.erase(net.own_view.begin());
  while (net.remote_view.size() > 900) net.remote_view.erase(net.remote_view.begin());
}

// With the mutex held: compares the fingerprints present on both sides.
void CompareHashes(Net& net) {
  for (auto mine = net.own_hash.begin(); mine != net.own_hash.end();) {
    const auto theirs = net.remote_hash.find(mine->first);
    if (theirs == net.remote_hash.end()) {
      ++mine;
      continue;
    }
    ++net.checked;
    if (theirs->second != mine->second) {
      if (++net.desyncs <= 5) {
        REXLOG_INFO("FWCTEST DESYNC al messaggio {}: qui {:016X}, di la' {:016X}", mine->first,
                    mine->second, theirs->second);
      }
      if (!net.dump_at) DumpRing(net, mine->first);
    } else if (mine->first % 1800 == 0) {
      REXLOG_INFO("FWCTEST sincroni fino al messaggio {} ({} confronti, {} diversi, {} attese, "
                  "{} ms in tutto, peggiore {} ms, {} scadute)",
                  mine->first, net.checked, net.desyncs, net.waits, net.waited_us / 1000,
                  net.worst_us / 1000, net.timeouts);
    }
    net.remote_hash.erase(theirs);
    mine = net.own_hash.erase(mine);
  }
}

// Like CompareHashes, for the ball state (position and velocity) that the game itself gives
// to its sync sum at every step. The game's sum is not compared: it is chained, and one extra
// record taken while the simulation is stopped changes it forever even if the match is
// identical. The ball instead tells at which step the two matches really differ.
void CompareSums(Net& net) {
  for (auto mine = net.own_sum.begin(); mine != net.own_sum.end();) {
    const auto theirs = net.remote_sum.find(mine->first);
    if (theirs == net.remote_sum.end()) {
      ++mine;
      continue;
    }
    ++net.sum_checked;
    if (!(theirs->second == mine->second)) {
      const auto f = [](uint32_t bits) {
        float value;
        std::memcpy(&value, &bits, 4);
        return value;
      };
      const Ball& a = mine->second;
      const Ball& b = theirs->second;
      if (++net.sum_low <= 8) {
        REXLOG_INFO("FWCTEST DIVERSO lo stato della palla al passo {}: qui {:04X} ({:.3f} {:.3f} {:.3f}) "
                    "v ({:.3f} {:.3f} {:.3f}), di la' {:04X} ({:.3f} {:.3f} {:.3f}) v ({:.3f} {:.3f} {:.3f})",
                    mine->first, a.v[0], f(a.v[1]), f(a.v[2]), f(a.v[3]), f(a.v[4]), f(a.v[5]),
                    f(a.v[6]), b.v[0], f(b.v[1]), f(b.v[2]), f(b.v[3]), f(b.v[4]), f(b.v[5]),
                    f(b.v[6]));
      }
      // The save waits 500 steps: this way the log also covers what comes after.
      if (!net.dump_at && !net.dumped && mine->first >= 200) {
        net.dump_at = mine->first + 500;
        net.dump_ms = MpNowMs();
      }
    }
    if (net.dump_at && mine->first >= net.dump_at) DumpRing(net, net.dump_at - 500);
    if (mine->first % 3600 == 0) {
      REXLOG_INFO("FWCTEST palla fino al passo {}: {} confronti, diversa {} volte", mine->first,
                  net.sum_checked, net.sum_low);
    }
    net.remote_sum.erase(theirs);
    mine = net.own_sum.erase(mine);
  }
}

// With the mutex held: when both the sides confirmed here and those of the other instance are
// available, says whether they match (see the hook of sub_82958638).
void CheckSides(Net& net) {
  if (!net.sides_ready || !net.my_sides_ready) return;
  const bool same = std::memcmp(net.sides, net.my_sides, sizeof(net.sides)) == 0;
  REXLOG_INFO("FWCTEST lati alla conferma {}: qui {} {} {} {}, di la' {} {} {} {}",
              same ? "UGUALI" : "DIVERSI", net.my_sides[0], net.my_sides[1], net.my_sides[2],
              net.my_sides[3], net.sides[0], net.sides[1], net.sides[2], net.sides[3]);
}

// Profile and saves of the host. FWC_PROFILE_DIR=<user data folder of this instance> (the
// same as --user_data_root). As soon as the other machine connects, the host sends it all the
// files in the folder except cache/ (settings, saved tournaments): packet 15 (start,
// key = how many files), one 16 per file (result = path length, key = bytes; path and
// contents follow), 17 (end). The guest writes them into its own folder in place of what was
// there, and until all have arrived its pad does not count: it stays on "Press Start",
// because the game reads the settings right after. The guest's folder must be made on purpose
// and contain the file ".ospite": without it nothing is touched, so that the guest machine's
// own saves cannot be deleted by mistake.
const char* ProfileDir() {
  static const char* dir = std::getenv("FWC_PROFILE_DIR");
  if (g_lobby.load(std::memory_order_relaxed) && !g_profile_dir.empty()) return g_profile_dir.c_str();
  return dir && *dir ? dir : nullptr;
}

bool SendAll(int fd, const void* data, size_t size) {
  const char* bytes = static_cast<const char*>(data);
  for (size_t sent = 0; sent < size;) {
    const ssize_t n = ::send(fd, bytes + sent, size - sent, MSG_NOSIGNAL);
    if (n <= 0) return false;
    sent += static_cast<size_t>(n);
  }
  return true;
}

bool RecvAll(int fd, void* data, size_t size) {
  char* bytes = static_cast<char*>(data);
  for (size_t got = 0; got < size;) {
    const ssize_t n = ::recv(fd, bytes + got, size - got, 0);
    if (n <= 0) return false;
    got += static_cast<size_t>(n);
  }
  return true;
}

// Host side: called by the link thread before the channel is used for anything else.
void SendProfile(int fd) {
  const char* dir = ProfileDir();
  if (!dir) return;
  namespace fs = std::filesystem;
  std::error_code ec;
  std::vector<std::pair<std::string, std::string>> files;  // relative path, contents
  uint64_t total = 0;
  for (fs::recursive_directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
    const std::string relative = it->path().lexically_relative(dir).generic_string();
    // At the top level only the profile folders count (sixteen hex digits): no shader cache,
    // no guest folder, no lobby settings.
    if (it.depth() == 0) {
      const bool profile = relative.size() == 16 &&
                           relative.find_first_not_of("0123456789ABCDEFabcdef") == std::string::npos &&
                           it->is_directory(ec);
      if (!profile) {
        if (it->is_directory(ec)) it.disable_recursion_pending();
        continue;
      }
    }
    if (!it->is_regular_file(ec) || relative == ".ospite") continue;
    std::ifstream in(it->path(), std::ios::binary);
    std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    total += data.size();
    files.emplace_back(relative, std::move(data));
  }
  std::lock_guard sending(g_send_mutex);  // whole profile in a row, no other packets between
  Wire wire{};
  wire.kind = 15;
  wire.key = files.size();
  bool ok = SendAll(fd, &wire, sizeof(wire));
  for (const auto& [relative, data] : files) {
    if (!ok) break;
    wire = Wire{};
    wire.kind = 16;
    wire.result = static_cast<uint32_t>(relative.size());
    wire.key = data.size();
    ok = SendAll(fd, &wire, sizeof(wire)) && SendAll(fd, relative.data(), relative.size()) &&
         SendAll(fd, data.data(), data.size());
  }
  wire = Wire{};
  wire.kind = 17;
  wire.key = files.size();
  ok = ok && SendAll(fd, &wire, sizeof(wire));
  REXLOG_INFO("FWCTEST profilo: {} {} file, {} byte, da {}", ok ? "mandati" : "NON mandati",
              files.size(), total, dir);
}

// Guest side: a packet 15, 16 or 17 just read. Returns false if the channel broke.
bool ReceiveProfile(Net& net, int fd, const Wire& wire) {
  namespace fs = std::filesystem;
  static bool writable = false;
  static uint32_t written = 0;
  static uint64_t bytes = 0;
  const char* dir = ProfileDir();
  std::error_code ec;
  if (wire.kind == 15) {
    g_profile_wait.store(true);
    written = 0;
    bytes = 0;
    writable = dir && fs::exists(fs::path(dir) / ".ospite", ec);
    if (!writable) {
      REXLOG_INFO("FWCTEST profilo: chi ospita manda {} file ma qui non c'e' una cartella da "
                  "ospite (FWC_PROFILE_DIR con dentro .ospite): non scrivo niente",
                  wire.key);
      return true;
    }
    // Remove everything that was there, except the shader cache and the folder marker.
    for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
      const std::string name = it->path().filename().string();
      if (name == "cache" || name == ".ospite") continue;
      std::error_code removed;
      fs::remove_all(it->path(), removed);
    }
    return true;
  }
  if (wire.kind == 16) {
    if (wire.result > 4096 || wire.key > (256u << 20)) return false;
    std::string relative(wire.result, '\0'), data(static_cast<size_t>(wire.key), '\0');
    if (!RecvAll(fd, relative.data(), relative.size()) || !RecvAll(fd, data.data(), data.size())) {
      return false;
    }
    // The path comes from the network: it must stay inside the folder.
    const fs::path path = fs::path(relative).lexically_normal();
    const bool inside = !path.empty() && path.is_relative() && *path.begin() != ".." &&
                        *path.begin() != "cache";
    if (!writable || !inside) return true;
    const fs::path target = fs::path(dir) / path;
    fs::create_directories(target.parent_path(), ec);
    std::ofstream out(target, std::ios::binary | std::ios::trunc);
    out.write(data.data(), static_cast<std::streamsize>(data.size()));
    if (out) {
      ++written;
      bytes += data.size();
    } else {
      REXLOG_INFO("FWCTEST profilo: non riesco a scrivere {}", target.string());
    }
    return true;
  }
  REXLOG_INFO("FWCTEST profilo: ricevuti {} file di {} ({} byte) in {}", written, wire.key, bytes,
              dir ? dir : "(nessuna cartella)");
  net.profile_ready.store(true);
  g_profile_wait.store(false);
  return true;
}

// ---------------------------------------------------------------------------------------------
// The tournament state from the host to the guest, without menus and without files (14/12/2026).
//
// The tournaments of the two machines do not evolve identically (creation, simulated match
// days: it depends on timing, see the notes), and reloading it from the host's save means going
// through the menus. But the whole tournament state lives in three EA databases (t3db), and the
// game already has the functions to write them into a buffer and read them back: they are the
// ones used by saving, messages 77, 78 and 79 of the tournament manager (sub_82D20090):
//   sub_82CE93D8()            how long it is (sum of sub_82C552B0(id) for the three databases,
//                             whose ids are at 0x83A468D0, +4, +8)
//   sub_82D4A0E8(manager)     dumps into the databases the state the manager keeps for itself
//   sub_82CE9460(buf, len)    writes the three databases one after the other (format "DB\0\x08")
//   sub_82CE94B8(buf)         reads them back; if it returns true the game calls
//   sub_82D53DE8(manager)     which rebuilds the manager's state from the databases
// with manager = [[0x83A4648C] + 80]. In the "Tournament0" file the three images follow
// a 28-byte header: the first (0x4F75C bytes) and the second
// (0x16114) change and differ between the two machines, the third (the rosters, 0x191E08) not.
// (In memory the databases are NOT in that format: searched all 4 GB, they are not there.)
//
// So: in the menus of a tournament, on the screens thread, each machine writes its state
// into a buffer and sends its fingerprint (packet 22). The host also sends the first two
// databases (packet 24 + bytes) whenever its own change, or if the guest's fingerprint stays
// different; the guest puts them in its buffer in place of its own, reads them back with the
// game's loading routine and replies with the new fingerprint. The host's keys wait until the
// two fingerprints are equal (see the gate in MenuPadRead).
REX_EXTERN(__imp__sub_82C552B0);
REX_EXTERN(__imp__sub_82CE9460);
REX_EXTERN(__imp__sub_82CE94B8);
REX_EXTERN(__imp__sub_82D4A0E8);
REX_EXTERN(__imp__sub_82D53DE8);
Net& TheNet();

constexpr uint32_t kTournamentDbs = 0x83A468D0;  // three database ids
constexpr uint32_t kModeManagers = 0x83A4648C;   // [[here] + 80] = the tournament manager
constexpr uint32_t kSharedDbs = 2;               // the first two make part 0 of the state, the third part 1

std::atomic<bool> g_in_tournament{false};         // we are at the tournament hub (or beyond)
std::atomic<bool> g_db_dirty{false};              // the screens did something since the last check
std::atomic<int64_t> g_db_sim_ms{0};              // a simulation started (when) and has not saved yet
std::atomic<uint64_t> g_db_mine{0}, g_db_theirs{0};        // fingerprints of the two sides together (0 = unknown)
std::atomic<int64_t> g_db_mine_ms{0}, g_db_theirs_ms{0};  // since when they have been valid
std::atomic<int64_t> g_db_tick_ms{0}, g_db_sent_ms{0};
std::atomic<uint32_t> g_db_copies{0};             // guest: how many times it has loaded the host's state
std::mutex g_db_mutex;

uint64_t Fnv64(const uint8_t* data, size_t size) {
  uint64_t hash = 0xCBF29CE484222325ull;
  for (size_t i = 0; i < size; ++i) hash = (hash ^ data[i]) * 0x100000001B3ull;
  return hash ? hash : 1;
}

uint32_t GuestCall(PPCFunc* function, PPCContext& ctx, uint8_t* base, uint32_t a = 0, uint32_t b = 0) {
  ctx.r3.u64 = a;
  ctx.r4.u64 = b;
  function(ctx, base);
  return ctx.r3.u32;
}

// The tournament state of this machine written into a buffer of the game's memory (always
// the same one). To be called on the screens thread. false if there is no tournament.
struct DbState {
  uint32_t buffer = 0, total = 0, shared = 0, manager = 0;
};
bool DbSerialize(PPCContext& ctx, uint8_t* base, DbState& state) {
  const uint32_t modes = Load(base, kModeManagers);
  if (modes < 0x40000000) return false;
  state.manager = Load(base, modes + 80);
  if (state.manager < 0x40000000 || base[state.manager + 332] != 0) return false;
  state.total = state.shared = 0;
  for (uint32_t i = 0; i < 3; ++i) {
    const uint32_t size = GuestCall(__imp__sub_82C552B0, ctx, base, Load(base, kTournamentDbs + 4 * i));
    if (size < 0x100 || size > (8u << 20)) return false;
    state.total += size;
    if (i < kSharedDbs) state.shared += size;
  }
  static uint32_t buffer = 0, room = 0;
  if (state.total > room) {
    buffer = rex::system::kernel_state()->memory()->SystemHeapAlloc(state.total + 0x1000);
    room = buffer ? state.total : 0;
    REXLOG_INFO("FWCTEST db: buffer di {} byte a {:08X}", state.total, buffer);
  }
  if (!buffer) return false;
  state.buffer = buffer;
  GuestCall(__imp__sub_82D4A0E8, ctx, base, state.manager);
  GuestCall(__imp__sub_82CE9460, ctx, base, buffer, state.total);
  return std::memcmp(base + buffer, "DB\0\x08", 4) == 0;
}

// The state is sent in two parts, each with its own fingerprint: part 0 = the first two
// databases (416 KB: calendar, results, news), part 1 = the third (2 MB: the rosters). The
// third rarely changes, but it does: a training injury that happens on one machine only
// touches its players (seen on 14/12/2026: 30 bytes different). Only the part that is
// needed travels.
constexpr int kDbParts = 2;
std::atomic<uint64_t> g_db_mine_part[kDbParts], g_db_theirs_part[kDbParts];
std::atomic<uint64_t> g_db_sent_part[kDbParts];
uint64_t DbCombine(uint64_t a, uint64_t b) {
  if (!a || !b) return 0;
  const uint64_t both = a ^ (b * 0x9E3779B97F4A7C15ull);
  return both ? both : 1;
}

// Host side: sends the guest one part of the state just written (a copy), on its own thread.
void SendDbState(int fd, int part, std::vector<uint8_t> data, uint64_t hash) {
  std::lock_guard sending(g_send_mutex);
  Wire wire{};
  wire.kind = 24;
  wire.result = static_cast<uint32_t>(part);
  wire.key = data.size();
  wire.hash = hash;
  const bool ok = SendAll(fd, &wire, sizeof(wire)) && SendAll(fd, data.data(), data.size());
  REXLOG_INFO("FWCTEST db: stato del torneo, parte {}, {} all'ospite ({} byte, impronta {:016X})", part,
              ok ? "mandata" : "NON mandata", data.size(), hash);
}

// Guest side: a packet 24, the bytes follow. false = channel broken.
// An arrived state is valid until something that changes the tournament starts here (a
// simulated match day, a match set up): after that it is stale and is not loaded (seen on
// 14/12/2026: the state from before "Continue", arrived a moment earlier, loaded on top of
// the later one).
std::atomic<uint32_t> g_db_epoch{0};
struct DbPending {  // (g_db_mutex)
  std::vector<uint8_t> data;
  uint64_t hash = 0;
  uint32_t epoch = 0;
  bool has = false;
};
DbPending g_db_pending_part[kDbParts];
bool ReceiveDbState(int fd, const Wire& wire) {
  if (wire.key > (8u << 20)) return false;
  std::vector<uint8_t> data(static_cast<size_t>(wire.key));
  if (!RecvAll(fd, data.data(), data.size())) return false;
  if (wire.result >= kDbParts || Fnv64(data.data(), data.size()) != wire.hash) {
    REXLOG_INFO("FWCTEST db: stato del torneo arrivato rovinato, lasciato");
    return true;
  }
  std::lock_guard lock(g_db_mutex);
  DbPending& pending = g_db_pending_part[wire.result];
  pending.data = std::move(data);
  pending.hash = wire.hash;
  pending.epoch = g_db_epoch.load();
  pending.has = true;
  return true;
}

// On the screens thread (from the hooks of the calls between game and screens), before the
// call goes ahead. Works at most once every second and a half, while the screens are idle.
void DbTick(PPCContext& ctx, uint8_t* base) {
  if (!g_lobby.load(std::memory_order_relaxed) || !g_in_tournament.load(std::memory_order_relaxed) ||
      g_link.load() != 3 || g_own_polls.load(std::memory_order_relaxed)) {
    return;
  }
  static thread_local bool inside = false;  // the functions called from here may call the screens
  if (inside) return;
  const int64_t now = MpNowMs();
  if (now - g_db_tick_ms.load() < 1500) return;
  const uint64_t status = FeStatus();
  if ((status & 1) != 0 || (status >> 17 & 1) != 0 || (static_cast<uint32_t>(status >> 1) & 0x7FFF) < 500) return;
  // A match day being simulated ("Continue", or the creation of the tournament): until the
  // save that closes it the state is changing, so it is neither read nor replaced.
  const int64_t sim = g_db_sim_ms.load();
  if (sim != 0 && now - sim < 120000) return;
  // Nor in the arena or in a match: the match is already set up.
  const uint32_t game = TheTape().game, seeding = g_seedings.load();
  if (game && (seeding + 1 == game || seeding == game)) return;
  static std::mutex tick_mutex;  // one at a time, in case the calls ever came from two threads
  std::unique_lock ticking(tick_mutex, std::try_to_lock);
  if (!ticking) return;
  Net& net = TheNet();
  const bool host = net.me == 0;
  bool pending = false;
  {
    std::lock_guard lock(g_db_mutex);
    for (DbPending& part : g_db_pending_part) {
      if (part.has && part.epoch != g_db_epoch.load()) {
        part.has = false;
        part.data.clear();
        REXLOG_INFO("FWCTEST db: lo stato di chi ospita arrivato prima e' vecchio: lasciato");
      }
      pending = pending || part.has;
    }
  }
  const uint64_t mine = g_db_mine.load(), theirs = g_db_theirs.load();
  const bool apart = mine != 0 && theirs != 0 && mine != theirs && now - g_db_mine_ms.load() > 2000 &&
                     now - g_db_theirs_ms.load() > 2000;
  if (!g_db_dirty.load() && !pending && mine != 0 && !(host && apart && now - g_db_sent_ms.load() > 5000)) return;
  g_db_tick_ms.store(now);
  g_db_dirty.store(false);
  inside = true;
  const auto saved = ctx;
  DbState state;
  bool ok = DbSerialize(ctx, base, state);
  // Guest side: the last host state it loaded, and the bytes that its game rewrites in its own
  // way anyway every time it dumps the state into the databases (settings the manager keeps
  // for itself: six bytes in the second database, seen on 14/12/2026). As long as its state is
  // the loaded one, apart from those bytes, its fingerprint is the host's.
  struct Loaded {
    std::vector<uint8_t> data;
    std::vector<uint32_t> own;  // positions of its "own" bytes, in order
    uint64_t hash = 0;
  };
  static Loaded loaded[kDbParts];
  const auto begin = [&](int part) { return part == 0 ? 0u : state.shared; };
  const auto length = [&](int part) { return part == 0 ? state.shared : state.total - state.shared; };
  const auto differing = [&](int part, const std::vector<uint8_t>& want, const std::vector<uint32_t>* skip) {
    size_t different = 0, k = 0;
    const uint8_t* have = base + state.buffer + begin(part);
    for (size_t i = 0; i < want.size(); ++i) {
      if (want[i] == have[i]) continue;
      if (skip) {
        while (k < skip->size() && (*skip)[k] < i) ++k;
        if (k < skip->size() && (*skip)[k] == i) continue;
      }
      ++different;
    }
    return different;
  };
  if (ok && !host && pending) {
    DbPending arrived[kDbParts];
    {
      std::lock_guard lock(g_db_mutex);
      for (int part = 0; part < kDbParts; ++part) {
        arrived[part] = std::move(g_db_pending_part[part]);
        g_db_pending_part[part] = DbPending{};
      }
    }
    // Which parts really need loading (different from mine, apart from my "own" bytes).
    size_t different[kDbParts] = {};
    bool load = false;
    for (int part = 0; part < kDbParts; ++part) {
      DbPending& in = arrived[part];
      if (!in.has) continue;
      // The database header must match mine (same length).
      if (in.data.size() != length(part) || std::memcmp(in.data.data(), base + state.buffer + begin(part), 12) != 0) {
        REXLOG_INFO("FWCTEST db: parte {} di chi ospita di {} byte, qui ne servono {}: lasciata", part, in.data.size(),
                    length(part));
        in.has = false;
        continue;
      }
      different[part] = differing(part, in.data, &loaded[part].own);
      load = load || different[part] != 0;
    }
    // The loading reads back all three databases and marks the table headers also in the part
    // that did not arrive: if that part was already equal to the host's, it is treated as
    // arrived (with the previous bytes), so that afterwards we know what stays "mine" there
    // too and the fingerprint does not change. (Without this: ten extra seconds waiting for
    // the host to resend the 2 MB of rosters, seen on 14/12/2026.)
    for (int part = 0; load && part < kDbParts; ++part) {
      DbPending& in = arrived[part];
      if (in.has) continue;
      const uint8_t* have = base + state.buffer + begin(part);
      const uint64_t there = g_db_theirs_part[part].load();
      if (loaded[part].data.size() == length(part) && loaded[part].hash == there &&
          differing(part, loaded[part].data, &loaded[part].own) == 0) {
        in.data = loaded[part].data;
      } else if (there != 0 && Fnv64(have, length(part)) == there) {
        in.data.assign(have, have + length(part));
      } else {
        continue;
      }
      in.hash = there;
      in.has = true;
    }
    if (load) {
      for (int part = 0; part < kDbParts; ++part) {
        if (arrived[part].has) std::memcpy(base + state.buffer + begin(part), arrived[part].data.data(), length(part));
      }
      const bool taken = (GuestCall(__imp__sub_82CE94B8, ctx, base, state.buffer, state.total) & 0xFF) != 0;
      if (taken) GuestCall(__imp__sub_82D53DE8, ctx, base, state.manager);
      g_db_copies.fetch_add(1);
      ok = DbSerialize(ctx, base, state);  // as it is now: what stays "mine"
      for (int part = 0; part < kDbParts; ++part) {
        DbPending& in = arrived[part];
        if (!in.has) continue;
        std::vector<uint32_t> rest;
        std::string where;
        const uint8_t* have = base + state.buffer + begin(part);
        for (size_t i = 0; ok && i < in.data.size(); ++i) {
          if (in.data[i] == have[i]) continue;
          rest.push_back(static_cast<uint32_t>(i));
          if (rest.size() <= 8) where += fmt::format(" {:X}:{:02X}/{:02X}", i, in.data[i], have[i]);
        }
        REXLOG_INFO("FWCTEST db: torneo di chi ospita, parte {}, {} (volta {}): {} byte erano diversi, {} restano miei{}",
                    part, taken ? "caricata" : "NON caricata", g_db_copies.load(), different[part], rest.size(), where);
        if (ok && taken && rest.size() <= 64) {
          loaded[part].own = std::move(rest);
          loaded[part].data = std::move(in.data);
          loaded[part].hash = in.hash;
        } else {
          loaded[part].data.clear();
          REXLOG_INFO("FWCTEST db: NON ALLINEATO: dopo il caricamento la parte {} non e' quella di chi ospita", part);
        }
      }
    } else {
      for (int part = 0; part < kDbParts; ++part) {
        if (!arrived[part].has) continue;
        loaded[part].data = std::move(arrived[part].data);
        loaded[part].hash = arrived[part].hash;
        REXLOG_INFO("FWCTEST db: la parte {} del torneo di chi ospita e' gia' la mia", part);
      }
    }
  }
  ctx = saved;
  inside = false;
  if (!ok) return;
  uint64_t hash[kDbParts];
  for (int part = 0; part < kDbParts; ++part) {
    hash[part] = Fnv64(base + state.buffer + begin(part), length(part));
    if (!host && loaded[part].data.size() == length(part) && differing(part, loaded[part].data, &loaded[part].own) == 0) {
      hash[part] = loaded[part].hash;
    }
    g_db_mine_part[part].store(hash[part]);
  }
  const uint64_t both = DbCombine(hash[0], hash[1]);
  const int64_t took = MpNowMs() - now;
  if (g_db_mine.exchange(both) != both) {
    g_db_mine_ms.store(now);
    static std::atomic<uint32_t> logs{0};
    if (logs.fetch_add(1) < 600) {
      REXLOG_INFO("FWCTEST db: impronte del torneo {:016X} {:016X} (di la' {:016X} {:016X}), {} ms", hash[0], hash[1],
                  g_db_theirs_part[0].load(), g_db_theirs_part[1].load(), took);
    }
  }
  Wire wire{};
  wire.kind = 22;
  wire.hash = hash[0];
  wire.key = hash[1];
  Send(net, wire);
  if (!host) return;
  // The host sends the parts changed since last time, and those the guest says are different.
  const int fd = net.fd.load();
  for (int part = 0; part < kDbParts; ++part) {
    const uint64_t there = g_db_theirs_part[part].load();
    const bool resend = apart && there != 0 && there != hash[part] && now - g_db_sent_ms.load() > 5000;
    if (hash[part] == g_db_sent_part[part].load() && !resend) continue;
    g_db_sent_part[part].store(hash[part]);
    const uint8_t* from = base + state.buffer + begin(part);
    std::vector<uint8_t> data(from, from + length(part));
    if (fd >= 0) std::thread(SendDbState, fd, part, std::move(data), hash[part]).detach();
  }
  g_db_sent_ms.store(now);
}

void Receive(Net& net, int fd) {
  Wire wire;
  for (;;) {
    char* data = reinterpret_cast<char*>(&wire);
    for (size_t got = 0; got < sizeof(wire);) {
      const ssize_t n = ::recv(fd, data + got, sizeof(wire) - got, 0);
      if (n <= 0) {
        REXLOG_INFO("FWCTEST rete: collegamento chiuso");
        net.fd.store(-1);
        net.arrived.notify_all();
        return;
      }
      got += static_cast<size_t>(n);
    }
    const uint32_t stamp = wire.kind >> 16;
    wire.kind &= 0xFFFF;
    const bool stale = MatchKind(wire.kind) && stamp != g_match_index.load();
    if (stale && wire.kind != 4) continue;  // from another match (4 has trailing bytes)
    if (wire.kind >= 15 && wire.kind <= 17) {
      // It writes to disk: outside the mutex, which the pad reads need.
      if (!ReceiveProfile(net, fd, wire)) {
        REXLOG_INFO("FWCTEST rete: collegamento chiuso durante il profilo");
        net.fd.store(-1);
        net.arrived.notify_all();
        return;
      }
      continue;
    }
    // The tournament state: the other machine's fingerprint (22), the host's state (24 + bytes).
    // These too outside the mutex.
    if (wire.kind == 22) {
      // (For the guest the host's fingerprint counts even if it arrives before the state.)
      g_db_theirs_part[0].store(wire.hash);
      g_db_theirs_part[1].store(wire.key);
      const uint64_t both = DbCombine(wire.hash, wire.key);
      if (g_db_theirs.exchange(both) != both) g_db_theirs_ms.store(MpNowMs());
      continue;
    }
    if (wire.kind == 24) {
      if (!ReceiveDbState(fd, wire)) {
        REXLOG_INFO("FWCTEST rete: collegamento chiuso durante le basi dati");
        net.fd.store(-1);
        net.arrived.notify_all();
        return;
      }
      continue;
    }
    std::lock_guard lock(net.mutex);
    if (wire.kind == 1 || wire.kind == 9) {
      PadRead read{};
      read.result = static_cast<uint8_t>(wire.result);
      read.key = wire.key;
      std::memcpy(read.state, wire.state, sizeof(read.state));
      if (wire.kind == 9) {
        // A per-step state read before the last resume after a long pause is no longer
        // valid (see NetPadRead): if it arrives now it is discarded, as was done with the others.
        SetSampledAt(read, static_cast<uint32_t>(wire.hash));
        if (wire.hash < net.resume_frame && wire.key >= net.resume_step) continue;
      }
      (wire.kind == 1 ? net.remote : net.remote_step)[wire.key] = read;
      net.arrived.notify_all();
    } else if (wire.kind == 2) {
      net.remote_hash[wire.key] = wire.hash;
      CompareHashes(net);
    } else if (wire.kind == 12) {
      net.remote_view[wire.key] = static_cast<uint32_t>(wire.hash);
      CompareViews(net);
    } else if (wire.kind == 10) {
      Ball ball{};
      ball.v[0] = wire.result;
      ball.v[1] = static_cast<uint32_t>(wire.hash >> 32);
      ball.v[2] = static_cast<uint32_t>(wire.hash);
      std::memcpy(&ball.v[3], wire.state, 16);
      net.remote_sum[wire.key] = ball;
      CompareSums(net);
    } else if (wire.kind == 11) {
      net.remote_left = true;
      REXLOG_INFO("FWCTEST rete: l'altra macchina e' uscita dalla partita");
      net.arrived.notify_all();
    } else if (wire.kind == 3) {
      net.remote_loaded[wire.result] = static_cast<uint32_t>(wire.key);
    } else if (wire.kind == 8) {
      uint32_t ui = 0;
      std::memcpy(&ui, wire.state, 4);
      net.remote_ui[static_cast<uint32_t>(wire.key)] = ui;
      net.remote_want[static_cast<uint32_t>(wire.key)] = (wire.hash << 20) | (wire.result & 0xFFFFF);
      net.remote_started = true;
      net.arrived.notify_all();
    } else if (wire.kind == 6) {
      net.remote_pause[wire.result] = static_cast<uint32_t>(wire.key);
    } else if (wire.kind == 7) {
      net.remote_ready[wire.result] = wire.key != 0;
    } else if (wire.kind == 5) {
      net.freeze_remote = static_cast<uint32_t>(wire.key);
      net.freeze_remote_hash = wire.hash;
      net.freeze_remote_new = true;
    } else if (wire.kind == 13) {
      std::memcpy(net.sides, wire.state, sizeof(net.sides));
      net.sides_ready = true;
      CheckSides(net);
      net.arrived.notify_all();
    } else if (wire.kind == 14) {
      // The real pad of the other instance during the menu exchange; result 0 = exchange over.
      const bool was_on = net.menu_remote_on;
      net.menu_remote_on = wire.result != 0;
      net.menu_remote_status = wire.hash;
      net.menu_remote_result = static_cast<uint32_t>(wire.key);
      std::memcpy(net.menu_remote, wire.state, sizeof(net.menu_remote));
      if (was_on != net.menu_remote_on) {
        REXLOG_INFO("FWCTEST lati: scambio dei pad dell'altra istanza {}", net.menu_remote_on ? "cominciato" : "finito");
      }
    } else if (wire.kind == 4) {
      // <key> bytes follow: the host's match block.
      std::string blob(static_cast<size_t>(wire.key), '\0');
      for (size_t got = 0; got < blob.size();) {
        const ssize_t n = ::recv(fd, blob.data() + got, blob.size() - got, 0);
        if (n <= 0) return;
        got += static_cast<size_t>(n);
      }
      if (stale) continue;
      net.blob = std::move(blob);
      net.blob_ready = true;
      if (wire.result == 1) {
        // The host's seed arrives with the block: from here on that one applies.
        HaveSeed();
        REXLOG_INFO("FWCTEST seme di chi ospita {:08X} (il mio era {:08X})",
                    static_cast<uint32_t>(wire.hash), g_session_seed.load());
        g_session_seed.store(static_cast<uint32_t>(wire.hash));
        g_have_seed.store(true);
      }
      net.arrived.notify_all();
    }
  }
}

// End of a lobby session (link lost, or lobby closed by the host before anyone joins): the
// game goes back to being the usual one, with its own pads, and whoever was waiting for the
// other machine stops waiting.
std::atomic<int> g_server{-1};  // the host's listening socket
void EndSession(Net& net, const char* why) {
  if (!g_lobby.load()) return;
  REXLOG_INFO("FWCTEST lobby: sessione finita ({})", why);
  net.enabled = false;
  g_mirror.store(false);
  g_sides_open.store(false);
  net.arrived.notify_all();
}

void Link(Net& net, std::string spec) {
  int fd = -1;
  const int one = 1;
  if (spec.rfind("listen:", 0) == 0) {
    const int server = ::socket(AF_INET, SOCK_STREAM, 0);
    ::setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_ANY);
    address.sin_port = htons(static_cast<uint16_t>(std::atoi(spec.c_str() + 7)));
    if (::bind(server, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0 ||
        ::listen(server, 1) != 0) {
      REXLOG_INFO("FWCTEST rete: non riesco ad ascoltare ({})", spec);
      g_link.store(5);
      return;
    }
    // The host keeps listening: if the other instance is restarted, it reconnects.
    g_link.store(1);
    g_server.store(server);
    for (;;) {
      fd = ::accept(server, nullptr, nullptr);
      if (fd < 0) {  // lobby closed (MpSessionCancel)
        ::close(server);
        return;
      }
      ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      // The greeting: packet 20 with the version, the password fingerprint and the name of
      // whoever joins; reply 21 with 1 (in) or 2 (wrong password) and the lobby name.
      timeval wait{5, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
      Wire hello{};
      if (!RecvAll(fd, &hello, sizeof(hello)) || hello.kind != 20 || hello.result != kProtocol) {
        REXLOG_INFO("FWCTEST rete: saluto non valido, chiudo");
        ::close(fd);
        continue;
      }
      Wire reply{};
      reply.kind = 21;
      reply.result = hello.key == g_password.load() ? 1 : 2;
      // The session seed goes with the reply: whoever joins uses it right away, so that also
      // what the menus decide at random before the first match (a new tournament) is identical.
      reply.key = g_session_seed.load();
      reply.hash = g_have_seed.load() ? 1 : 0;
      {
        std::lock_guard names(g_names_mutex);
        std::memcpy(reply.state, g_my_name, sizeof(reply.state));
        if (reply.result == 1) std::memcpy(g_peer_name, hello.state, sizeof(hello.state));
      }
      if (!SendAll(fd, &reply, sizeof(reply)) || reply.result != 1) {
        REXLOG_INFO("FWCTEST rete: ingresso rifiutato (password sbagliata)");
        ::close(fd);
        continue;
      }
      wait = timeval{0, 0};
      ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
      {
        std::lock_guard lock(net.mutex);
        net.remote.clear();
        net.remote_hash.clear();
      }
      if (net.me == 0) SendProfile(fd);  // before the channel is used for the pads
      net.fd.store(fd);
      g_link.store(3);
      REXLOG_INFO("FWCTEST rete: collegato ({}), io sono il giocatore {}", spec, net.me);
      Receive(net, fd);
      ::close(fd);
      g_link.store(6);
      if (g_lobby.load()) {
        // A lobby session ends here: it is not resumed midway.
        EndSession(net, "collegamento perso");
        if (g_server.exchange(-1) >= 0) ::close(server);
        return;
      }
    }
  }
  const bool join = g_join_pending.exchange(false);
  if (spec.rfind("connect:", 0) == 0) {
    const size_t colon = spec.rfind(':');
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(static_cast<uint16_t>(std::atoi(spec.c_str() + colon + 1)));
    ::inet_pton(AF_INET, spec.substr(8, colon - 8).c_str(), &address.sin_addr);
    g_link.store(2);
    for (int attempt = 0; attempt < (join ? 6 : 1200) && fd < 0; ++attempt) {
      fd = ::socket(AF_INET, SOCK_STREAM, 0);
      if (::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
        ::close(fd);
        fd = -1;
        std::this_thread::sleep_for(std::chrono::milliseconds(500));
      }
    }
  }
  if (fd < 0) {
    REXLOG_INFO("FWCTEST rete: nessun collegamento ({})", spec);
    g_link.store(5);
    return;
  }
  ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  // The greeting (see above, from the host's side).
  Wire hello{}, reply{};
  hello.kind = 20;
  hello.result = kProtocol;
  hello.key = g_password.load();
  {
    std::lock_guard names(g_names_mutex);
    std::memcpy(hello.state, g_my_name, sizeof(hello.state));
  }
  timeval wait{5, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
  if (!SendAll(fd, &hello, sizeof(hello)) || !RecvAll(fd, &reply, sizeof(reply)) || reply.kind != 21 ||
      reply.result != 1) {
    const bool refused = reply.kind == 21 && reply.result == 2;
    REXLOG_INFO("FWCTEST rete: ingresso non riuscito ({})", refused ? "password sbagliata" : "nessuna risposta");
    ::close(fd);
    g_link.store(refused ? 4 : 5);
    return;
  }
  wait = timeval{0, 0};
  ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &wait, sizeof(wait));
  {
    std::lock_guard names(g_names_mutex);
    std::memcpy(g_peer_name, reply.state, sizeof(reply.state));
  }
  if (join) {
    EnterGuestMode();  // guest user data, before the profile arrives
    if (reply.hash == 1) {
      g_session_seed.store(static_cast<uint32_t>(reply.key));
      g_have_seed.store(true);
      REXLOG_INFO("FWCTEST lobby: seme della sessione di chi ospita {:08X}", static_cast<uint32_t>(reply.key));
    }
  }
  net.enabled = true;
  net.fd.store(fd);
  g_link.store(3);
  REXLOG_INFO("FWCTEST rete: collegato ({}), io sono il giocatore {}", spec, net.me);
  Receive(net, fd);
  g_link.store(6);
  EndSession(net, "collegamento perso");
}

Net& TheNet() {
  static Net net;
  static std::once_flag once;
  std::call_once(once, [] {
    const char* spec = std::getenv("FWC_NET");
    if (!spec) return;
    if (const char* me = std::getenv("FWC_NET_ME")) net.me = std::atoi(me) ? 1 : 0;
    if (const char* delay = std::getenv("FWC_NET_DELAY")) net.delay = std::atoi(delay);
    net.enabled = true;
    std::thread(Link, std::ref(net), std::string(spec)).detach();
  });
  return net;
}

// Pad reads in the networked match. The key is the update number (g_frame), which advances
// in lockstep on the two instances: every update, in play or with the simulation stopped,
// sees the same states on both.
uint32_t NetPadRead(Net& net, uint8_t* base, uint32_t user, uint32_t state, uint32_t result) {
  const uint64_t key = g_frame.load();
  std::unique_lock lock(net.mutex);
  // The real pad of this machine is the one the game reads as player 0: once per update it
  // is set aside for <delay> updates later and sent over. The same state is stored twice:
  // for the update (key + delay), used while the match is stopped (halftime menu), and for
  // the simulation step (messages + delay), used while the match advances. After a pause the
  // simulation engine restarts one update earlier on one machine than on the other, and the
  // one that is behind catches up the missing step one update later: with inputs tied to the
  // step, every step sees the same state on both even if they run it in different updates.
  const uint64_t syncs = g_syncs.load();
  if (user == 0 && net.sampled != key) {
    net.sampled = key;
    PadRead local{};
    local.result = static_cast<uint8_t>(result);
    local.key = key + net.delay;
    std::memcpy(local.state, base + state, sizeof(local.state));
    net.own[local.key] = local;
    Wire wire{};
    wire.kind = 1;
    wire.key = local.key;
    wire.result = local.result;
    std::memcpy(wire.state, local.state, sizeof(wire.state));
    Send(net, wire);
    // Per step: the first state read while the game counter was at this value (it goes up
    // by two, so the delay in updates counts double).
    local.key = syncs + 2 * net.delay;
    SetSampledAt(local, static_cast<uint32_t>(key));
    if (net.own_step.emplace(local.key, local).second) {
      wire.kind = 9;
      wire.key = local.key;
      wire.hash = key;  // the update in which it was read
      Send(net, wire);
    }
    while (net.own.size() > 900) net.own.erase(net.own.begin());
    while (net.remote.size() > 900) net.remote.erase(net.remote.begin());
    while (net.own_step.size() > 900) net.own_step.erase(net.own_step.begin());
    while (net.remote_step.size() > 900) net.remote_step.erase(net.remote_step.begin());
  }
  if (user > 1) return result;
  const bool mine = user == net.me;
  if (g_step_frame.load(std::memory_order_relaxed)) {
    // The first step after a long stop (pause, halftime, substitution: more than ten updates
    // without steps). The per-step states read before the stop and not yet used hold the
    // keys of that time: the START that opened the pause would reopen it right away (seen on
    // 10/12/2026). They are discarded, and the per-update state of the present applies in
    // their place, until the ones read from here on arrive. The rule depends only on numbers
    // that are equal on the two machines (update, step, read-update of each state), so it
    // gives the same result on both.
    if (net.step_frame != key) {
      const uint64_t previous = net.step_frame;
      net.step_frame = key;
      if (key - previous > 10) {
        net.resume_frame = key;
        net.resume_step = syncs;
        for (auto* table : {&net.own_step, &net.remote_step}) {
          for (auto it = table->upper_bound(syncs); it != table->end();) {
            it = SampledAt(it->second) < key ? table->erase(it) : std::next(it);
          }
        }
        const auto bridge = [&](std::map<uint64_t, PadRead>& steps, const std::map<uint64_t, PadRead>& updates) {
          PadRead now{};
          if (const auto found = updates.find(key); found != updates.end()) now = found->second;
          now.key = syncs;
          SetSampledAt(now, static_cast<uint32_t>(key));
          steps[syncs] = now;
        };
        bridge(net.own_step, net.own);
        bridge(net.remote_step, net.remote);
        static uint32_t logs = 0;
        if (++logs <= 40) {
          REXLOG_INFO("FWCTEST ripresa dopo una sosta: aggiornamento {} passo {} (l'ultimo passo era all'aggiornamento {})",
                      key, syncs, previous);
        }
      }
    }
    // (In the passes where the simulation is in internal pause the counter does not move:
    // there the per-update key applies, otherwise the pause menu would receive nothing.)
    // This update advances the simulation: the latest state for a step <= the current one
    // applies. The other instance has already sent one for a step >= this one when its
    // messages reached (this - delay): if it is not there yet, it is in flight.
    if (!mine) {
      const auto ready = [&] {
        return !net.remote_step.empty() && net.remote_step.rbegin()->first >= syncs;
      };
      if (!ready()) {
        const bool ok = net.arrived.wait_for(lock, std::chrono::seconds(5),
                                             [&] { return ready() || Gone(net); });
        ++net.waits;
        if (!ok && ++net.timeouts <= 3) {
          REXLOG_INFO("FWCTEST rete: stato dell'altro giocatore mai arrivato per il passo {}", syncs);
        }
      }
    }
    const PadRead* read = Latest(mine ? net.own_step : net.remote_step, syncs);
    uint32_t given_result = 0;
    if (!read) {
      std::memset(base + state, 0, 16);
    } else {
      std::memcpy(base + state, read->state, sizeof(read->state));
      given_result = read->result;
    }
    Net::Given& given = net.given[syncs << 24 | 1];
    if (!((given.seen >> user) & 1)) {
      std::memcpy(given.state[user], base + state, 16);
      given.result[user] = static_cast<uint8_t>(given_result);
      given.seen |= static_cast<uint8_t>(1u << user);
    }
    while (net.given.size() > 1200) net.given.erase(net.given.begin());
    return given_result;
  }
  if (!mine && key > net.delay && !net.remote.count(key)) {
    // The other instance is already at this update (we waited for it in sub_8265EFF8) and
    // it sent the state for this key <delay> updates ago: if it is missing, it is in flight.
    const auto begin = std::chrono::steady_clock::now();
    const bool ok = net.arrived.wait_for(lock, std::chrono::seconds(5),
                                         [&] { return net.remote.count(key) != 0 || Gone(net); });
    const uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
        std::chrono::steady_clock::now() - begin).count();
    ++net.waits;
    net.waited_us += us;
    if (us > net.worst_us) net.worst_us = us;
    if (!ok && ++net.timeouts <= 3) {
      REXLOG_INFO("FWCTEST rete: stato dell'altro giocatore mai arrivato per l'aggiornamento {}", key);
    }
  }
  const auto& table = mine ? net.own : net.remote;
  const auto found = table.find(key);
  const PadRead* read = found == table.end() ? nullptr : &found->second;
  uint32_t given_result = 0;
  if (!read) {
    std::memset(base + state, 0, 16);  // the first updates, before the delay takes effect
  } else {
    std::memcpy(base + state, read->state, sizeof(read->state));
    given_result = read->result;
  }
  // In a menu inside the match (pause, half time, team management) the screens of the two
  // machines get the same pad at the same update, but a screen in the middle of a transition
  // drops what reaches it, and not at the same moment on both: one machine would take a key
  // and the other lose it (seen on 21/12/2026: after a half time walked through with random
  // keys the two matches were no longer the same). So there a key passes only if it begins
  // with the gate open (both screens ready, at the same point: see the update hook), lasts
  // at least three updates and at most eight; one that begins with the gate closed counts for
  // nobody until it is released. Pad states and gate are the same on both machines at every
  // update, so the filter gives the same result on both.
  // It applies on a machine only once its own menu is open: the menu is opened by the screens'
  // thread, which reads the pad on its own and not at the same update on the two machines,
  // and until then it must see the START that opens it (with the filter on as soon as the
  // other machine was in the menu, one opened the pause and the other never did: 21/12/2026).
  const bool in_menu = g_match_menu.load(std::memory_order_relaxed);
  if (!in_menu) {
    net.key_filter[user] = Net::KeyFilter{};
    net.key_filter[user].pressing = true;  // a key held while the menu opens counts for nobody
  } else {
    Net::KeyFilter& filter = net.key_filter[user];
    if (filter.key != key) {
      filter.key = key;
      const uint8_t* pad = base + state;
      const auto stick = [&](int at) { return static_cast<int16_t>(pad[at] << 8 | pad[at + 1]); };
      const bool active = (pad[4] | pad[5]) != 0 || std::abs(stick(8)) > 16000 || std::abs(stick(10)) > 16000;
      if (active && !filter.pressing) {
        filter.pressing = true;
        filter.pass = net.match_gate;
        filter.start = key;
        std::memcpy(filter.held, pad + 4, 12);
        static uint32_t logs = 0;
        if (++logs <= 600) {
          REXLOG_INFO("FWCTEST menu in partita: tasto {:02X}{:02X} del giocatore {} {} all'aggiornamento {}", pad[4],
                      pad[5], user + 1, filter.pass ? "passato" : "TRATTENUTO", key);
        }
      }
      const uint64_t age = key - filter.start;
      const bool hold = filter.pressing && filter.pass && (active ? age < 8 : age < 3);
      if (!active && !hold) filter.pressing = false;
      if (hold) {
        std::memcpy(filter.out, filter.held, 12);
      } else {
        std::memset(filter.out, 0, 12);
      }
    }
    std::memcpy(base + state + 4, filter.out, 12);
  }
  Net::Given& given = net.given[key];
  if (!((given.seen >> user) & 1)) {
    std::memcpy(given.state[user], base + state, 16);
    given.result[user] = static_cast<uint8_t>(given_result);
    given.seen |= static_cast<uint8_t>(1u << user);
  }
  while (net.given.size() > 1200) net.given.erase(net.given.begin());
  return given_result;
}

void NetHash(uint32_t seeding, uint32_t syncs, uint64_t hash) {
  Net& net = TheNet();
  if (!net.enabled || seeding != TheTape().game || syncs < kNeutralSyncs) return;
  Wire wire{};
  wire.kind = 2;
  wire.key = syncs;
  wire.hash = hash;
  std::lock_guard lock(net.mutex);
  net.own_hash[syncs] = hash;
  Send(net, wire);
  CompareHashes(net);
}

void NetSum(uint32_t seeding, uint32_t syncs, const Ball& ball) {
  Net& net = TheNet();
  if (!net.enabled || seeding != TheTape().game || syncs < kNeutralSyncs) return;
  Wire wire{};
  wire.kind = 10;
  wire.key = syncs;
  wire.result = ball.v[0];
  wire.hash = uint64_t(ball.v[1]) << 32 | ball.v[2];
  std::memcpy(wire.state, &ball.v[3], 16);
  std::lock_guard lock(net.mutex);
  net.own_sum[syncs] = ball;
  Send(net, wire);
  CompareSums(net);
}

// Is the current match the tape-and-network one? It depends only on the seeding number,
// which changes at the same point on every machine.
bool InSyncedGame() {
  Tape& tape = TheTape();
  return tape.game && g_seedings.load() == tape.game &&
         (tape.record || tape.playing || TheNet().enabled);
}

uint64_t PasswordHash(const char* text) {
  uint64_t hash = 0xCBF29CE484222325ull;
  for (; *text; ++text) hash = (hash ^ static_cast<uint8_t>(*text)) * 0x100000001B3ull;
  return hash;
}

void RandomSessionSeed() {
  HaveSeed();
  std::random_device device;
  g_session_seed.store((device() & 0x7FFFFFFF) | 1);
  g_have_seed.store(true);
}

void SetMyName(const char* name) {
  std::lock_guard names(g_names_mutex);
  std::memset(g_my_name, 0, sizeof(g_my_name));
  std::strncpy(g_my_name, name, 16);
}

// The guest who joined from a lobby, as soon as the host has accepted them: from here on the
// game's saves live in a guest folder inside the user data (their own are left untouched),
// where the host's profile and tournaments will arrive.
void EnterGuestMode() {
  namespace fs = std::filesystem;
  const fs::path dir = fs::path(MpLobbyDataRoot()) / "ospite";
  std::error_code ec;
  fs::create_directories(dir, ec);
  std::ofstream(dir / ".ospite").put('\n');
  g_profile_dir = dir.string();
  MpLobbyUseDataRoot(g_profile_dir);
  RandomSessionSeed();
  g_lobby.store(true);
  REXLOG_INFO("FWCTEST lobby: entrato come ospite, dati utente in {}", g_profile_dir);
}

}  // namespace

// For the lobby (mp_lobby.cpp).
bool MpSessionHost(const char* name, const char* password, int port) {
  Net& net = TheNet();
  if (net.enabled || g_lobby.exchange(true)) return false;
  SetMyName(name);
  g_password.store(PasswordHash(password));
  g_profile_dir = MpLobbyDataRoot();
  RandomSessionSeed();
  net.me = 0;
  net.enabled = true;
  REXLOG_INFO("FWCTEST lobby: ospito «{}» sulla porta {}{}", name, port, *password ? ", con password" : "");
  std::thread(Link, std::ref(net), "listen:" + std::to_string(port)).detach();
  return true;
}

bool MpSessionJoin(const char* address, int port, const char* name, const char* password) {
  Net& net = TheNet();
  if (net.enabled || g_link.load() == 2) return false;
  SetMyName(name);
  g_password.store(PasswordHash(password));
  net.me = 1;
  g_join_pending.store(true);
  g_link.store(2);
  REXLOG_INFO("FWCTEST lobby: entro in {}:{}", address, port);
  std::thread(Link, std::ref(net), std::string("connect:") + address + ":" + std::to_string(port)).detach();
  return true;
}

// The host closes the lobby before anyone has joined.
bool MpSessionCancel() {
  Net& net = TheNet();
  if (!g_lobby.load() || net.me != 0 || g_link.load() == 3) return false;
  EndSession(net, "lobby chiusa da chi ospita");
  const int server = g_server.exchange(-1);
  if (server >= 0) ::shutdown(server, SHUT_RDWR);  // accept returns and the thread closes the socket
  g_lobby.store(false);
  g_link.store(0);
  return true;
}

int MpSessionLink() { return g_link.load(); }
// Inside a tournament, with the state fingerprints of both machines known and different.
bool MpSessionAligning() {
  const uint64_t mine = g_db_mine.load(), theirs = g_db_theirs.load();
  return g_in_tournament.load() && g_link.load() == 3 && mine != 0 && theirs != 0 && mine != theirs;
}
bool MpSessionActive() { return TheNet().enabled; }
bool MpSessionGuest() { return TheNet().me != 0; }

void MpSessionPeer(char* out17) {
  std::lock_guard names(g_names_mutex);
  std::memcpy(out17, g_peer_name, 17);
  out17[16] = 0;
}

// Where the session stands: 0 before the menus, 1 in the menus waiting for the other machine,
// 2 in the menus together (the host drives), 3 side-selection screen, 4 arena, 5 match,
// 6 after the match.
int MpSessionPhase() {
  Net& net = TheNet();
  const uint32_t game = TheTape().game, seeding = g_seedings.load();
  if (g_own_polls.load() || (game && seeding == game)) return 5;
  if (game && seeding + 1 == game) return 4;
  if (game && seeding > game) return 6;
  if (g_sides_open.load()) return 3;
  if (g_mirror.load()) {
    std::lock_guard lock(net.mutex);
    return net.menu_remote_on ? 2 : 1;
  }
  return 0;
}

// From the XInputGetState(user, state) hook in skip_cutscenes.cpp, after the real read.
// Returns the code to give back to the game.
// The pad exchange in the menus, from the side-selection screen to the arena
// (FWC_SIDES_TOGETHER): no agreed steps, the latest state received applies. The real pad of
// this machine is the one the game reads as player 0: it is sent to the other machine and
// given to the game as player <me>; the other player receives the pad of the other machine.
// Until the other machine is on its side-selection screen both stay still, so that nobody
// confirms alone.
// With FWC_MENU_MIRROR the exchange starts already at the main menu and the guest is a
// spectator: their game receives the host's pad as player 0 and goes through the same
// screens; the guest's pad does not count (the second pad also moves the menus) until the
// side-selection screen opens on their machine, and outside that it is not even sent to the
// host.
// The menu gate. The two machines do not finish a load or a screen change at the same
// instant, and the Flash screens lose keys that arrive during a transition: a host key
// pressed at that moment counts on one machine and is lost on the other, and from then on the
// menus no longer match (it happened on 10/12/2026 after "Continue", with a longer load than
// usual). Each machine tells the other, in packets 14, how long its screens have been still
// and whether it is showing the wait indicator; the host's keys go through (to both) only if
// neither is loading and both have been still for more than 0.6 s. A key pressed while the
// gate is closed counts for nobody: press it again.
std::atomic<int64_t> g_fe_activity_ms{0};  // last non-periodic call to the screens
std::atomic<int64_t> g_fe_busy_ms{0};      // since when the wait indicator is up (0 = not up)
// Time alone is not enough (seen at 22:27: the host was still loading the tournament hub,
// with calls to the screens more than 0.6 s apart, and the guest had almost finished it): how
// far along each machine is matters too. The fingerprint of the name of the last non-periodic
// call must be the same on both; while one is behind, the gate stays closed. If they stay
// different for more than eight seconds (two calls that arrived in a different order) that
// pair is accepted, until one of the two changes.
std::atomic<uint32_t> g_fe_last{0};
// (Version of 14/12/2026.) What really decides comes from the native functions that the
// screens call in the game, as seen from sub_82F5DF90:
//  - DisableInput(true/false): the screen itself says when it does not accept keys. After
//    "Continue" the tournament hub rebuilds itself with keys disabled, and one machine can
//    finish even two seconds before the other: in that window an A counted on only one (this
//    is how the menus drifted apart after a whole match).
//  - the "Notify..." natives announce every state change of the screens, in the same order
//    on the two machines: their count says how far along each one is, and also acts as a
//    brake: the next key goes through only when the guest has made the same step.
std::atomic<uint32_t> g_fe_count{0};       // "Notify..." announcements made by the screens
std::atomic<bool> g_input_disabled{false};
std::atomic<bool> g_popup_open{false};     // there is a popup on screen (NotifyPopup)
std::atomic<uint32_t> g_popup_name{0};     // fingerprint of its name
std::atomic<int64_t> g_popup_ms{0};        // since when
std::atomic<bool> g_gate_rebase{true};     // menus (re)start together: counts to realign
int64_t MpNowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
uint64_t FeStatus() {
  const int64_t now = MpNowMs(), busy_since = g_fe_busy_ms.load();
  // (A wait indicator that is never removed must not close the gate forever.)
  // (A guest who is receiving the host's saves again also counts as waiting.)
  const bool busy = (busy_since != 0 && now - busy_since < 20000) || g_profile_wait.load();
  const int64_t quiet = std::clamp<int64_t>(now - g_fe_activity_ms.load(), 0, 30000);
  // bit 0 waiting, 1-15 for how many ms it has been still, 16 a popup is open (NotifyPopup),
  // 17 keys disabled by the screen (DisableInput), 18-31 how many "Notify..." announcements
  // it has made, 32-63 with a popup open the fingerprint of its name, otherwise that of the
  // last call.
  const bool popup = g_popup_open.load();
  return static_cast<uint64_t>(popup ? g_popup_name.load() : g_fe_last.load()) << 32 |
         static_cast<uint64_t>(g_fe_count.load() & 0x3FFF) << 18 | (g_input_disabled.load() ? 1ull << 17 : 0) |
         (popup ? 1ull << 16 : 0) | static_cast<uint64_t>(quiet) << 1 | (busy ? 1 : 0);
}

// The native functions that the Flash screens call in the game (SetControllerSide and the
// others). They are registered by name: sub_82F6AC48(function) creates the object (the
// function sits at +32), sub_82F72D60(vm, name, object) registers it. They are all called by
// sub_82F5DF90(vm, this, object, number of arguments, ...), when the object is of type 9:
// from there one can see what each screen does, even when the game calls nothing toward
// Flash (the animated calendar after "Continue"). A native called continuously (every frame,
// like GetControllerSide on the side-selection screen) says nothing: it only counts when it
// arrives after a pause.
std::mutex g_natives_mutex;
std::atomic<uint32_t> g_last_native_seen{0};    // the last native called by a script
std::map<uint32_t, uint32_t> g_native_objects;  // object -> function
struct Native {
  std::string name;
  int64_t last_ms = 0;
  uint32_t streak = 0, calls = 0;
};
std::map<uint32_t, Native> g_natives;  // function -> name and call rhythm
REX_EXTERN(__imp__sub_82F6AC48);
REX_HOOK_RAW(sub_82F6AC48) {
  const uint32_t function = ctx.r3.u32;
  __imp__sub_82F6AC48(ctx, base);
  if (ctx.r3.u32) {
    std::lock_guard lock(g_natives_mutex);
    g_native_objects[ctx.r3.u32] = function;
  }
}
REX_EXTERN(__imp__sub_82F72D60);
REX_HOOK_RAW(sub_82F72D60) {
  const uint32_t name = ctx.r4.u32, object = ctx.r5.u32;
  if (name >= 0x82000000 && name < 0x84000000) {
    std::lock_guard lock(g_natives_mutex);
    const auto found = g_native_objects.find(object);
    if (found != g_native_objects.end()) {
      g_natives[found->second].name = reinterpret_cast<const char*>(base + name);
    }
  }
  __imp__sub_82F72D60(ctx, base);
}
REX_EXTERN(__imp__sub_82F5DF90);
REX_HOOK_RAW(sub_82F5DF90) {
  DbTick(ctx, base);  // the tournament state, on the screens thread
  const uint32_t callee = ctx.r5.u32;
  if (callee) {
    const uint32_t bits = Load(base, callee + 4);
    if ((bits & 0x7F) == 9 && (bits & 0x08000000)) {  // type 9 with the "native" bit, as in sub_82F5DF90
      const uint32_t function = Load(base, callee + 32);
      const int64_t now = MpNowMs();
      g_last_native_seen.store(function, std::memory_order_relaxed);
      std::lock_guard lock(g_natives_mutex);
      Native& native = g_natives[function];
      native.streak = now - native.last_ms < 400 ? native.streak + 1 : 0;
      native.last_ms = now;
      ++native.calls;
      // The screens' announcements, for the menu gate. A selection move counts as a step but
      // not as "screen in motion": it brakes by itself, through the count.
      // (Popups do not: they can appear on one machine only, and have their own rules.)
      if (native.name.rfind("Notify", 0) == 0 && native.name != "NotifyPopup") {
        g_fe_count.fetch_add(1);
        if (native.name != "NotifyMenuSelectionChange") g_fe_activity_ms.store(now);
      }
      // In the log only the ones with a name that says something: not the reads (Get...,
      // Is...), the texts and the animation curves, which come by the hundreds.
      static uint32_t logs = 0;
      const std::string& n = native.name;
      const bool chatty = n.empty() || n.rfind("Get", 0) == 0 || n.rfind("Is", 0) == 0 || n.rfind("Has", 0) == 0 ||
                          n.rfind("Quadratic", 0) == 0 || n == "LocalizeString" || n == "ToUpperCase" ||
                          n == "DisableInput";  // (DisableInput has its own line, with the value)
      if (!chatty && native.streak < 3 && ++logs <= 20000) {
        REXLOG_INFO("FWCTEST nativa: {} ({:08X}, chiamata {})", n, function, native.calls);
      }
      // For the tournament state (DbTick): the screens did something; a simulation (the
      // matchday after "Continue", the tournament creation) starts with StartSimulation and
      // ends with the save that follows it.
      if (!chatty) g_db_dirty.store(true);
      if (n == "StartSimulation") {
        g_db_sim_ms.store(now);
        g_db_epoch.fetch_add(1);
      }
      if (n == "ProgressSaveFlow" || n == "UserSaveFlow") g_db_sim_ms.store(0);
    }
  }
  __imp__sub_82F5DF90(ctx, base);
}

// The DisableInput(true/false) native, sub_8295A7E0: the screen tells the game not to give it
// keys (during an animation or a screen change) or to give them back. The argument is read the
// way it does: sub_82F56DD8(0) then sub_82F57B48.
std::atomic<int64_t> g_input_disabled_ms{0};  // since when
REX_EXTERN(__imp__sub_8295A7E0);
REX_EXTERN(__imp__sub_82F57B48);
REX_EXTERN(__imp__sub_82F56DD8);
REX_HOOK_RAW(sub_8295A7E0) {
  const auto saved = ctx;
  ctx.r3.u64 = 0;
  __imp__sub_82F56DD8(ctx, base);
  __imp__sub_82F57B48(ctx, base);
  const bool disable = (ctx.r3.u32 & 0xFF) != 0;
  ctx = saved;
  if (g_input_disabled.exchange(disable) != disable) {
    g_input_disabled_ms.store(MpNowMs());
    g_fe_activity_ms.store(MpNowMs());  // just re-enabled, the keys still wait a moment
    static std::atomic<uint32_t> logs{0};
    if (logs.fetch_add(1) < 4000) REXLOG_INFO("FWCTEST nativa: DisableInput({})", disable ? 1 : 0);
  }
  __imp__sub_8295A7E0(ctx, base);
}

// The two NotifyPopup(open, name) natives: sub_82953010 (reads open/closed from argument 0,
// like DisableInput) and sub_836CD058 (stores the name, argument 1, at 0x83982E84). From here
// we know whether there is a popup on screen and which one: the name is used to tell whether
// the two machines have the same popup (see the gate in MenuPadRead).
REX_EXTERN(__imp__sub_82953010);
REX_EXTERN(__imp__sub_836CD058);
REX_HOOK_RAW(sub_82953010) {
  const auto saved = ctx;
  ctx.r3.u64 = 0;
  __imp__sub_82F56DD8(ctx, base);
  __imp__sub_82F57B48(ctx, base);
  const bool open = (ctx.r3.u32 & 0xFF) != 0;
  ctx = saved;
  __imp__sub_82953010(ctx, base);
  if (g_popup_open.exchange(open) != open) {
    g_popup_ms.store(MpNowMs());
    g_fe_activity_ms.store(MpNowMs());
    static std::atomic<uint32_t> logs{0};
    if (logs.fetch_add(1) < 2000) REXLOG_INFO("FWCTEST stato avviso: {}", open ? "APERTO" : "chiuso");
  }
}
REX_HOOK_RAW(sub_836CD058) {
  // The popup name is argument 1, a script value: sub_82F56DD8(1) gives its address. Where
  // the text lives inside a string-type value is not known yet: the plausible places are
  // tried (word 0, and the first words of what it points to) and the first one that is
  // readable text is taken.
  const auto saved = ctx;
  ctx.r3.u64 = 1;
  __imp__sub_82F56DD8(ctx, base);
  const uint32_t value = ctx.r3.u32;
  ctx = saved;
  __imp__sub_836CD058(ctx, base);
  const auto guest = [](uint32_t a) { return a >= 0x40000000 && a < 0xC0000000; };
  const auto text_at = [&](uint32_t at) {
    std::string text;
    if (!guest(at)) return text;
    for (uint32_t i = 0; i < 47; ++i) {
      const char c = static_cast<char>(base[at + i]);
      if (c == 0) break;
      if (c < 0x20 || c > 0x7E) return std::string();
      text.push_back(c);
    }
    return text.size() >= 3 ? text : std::string();
  };
  // (Seen on 14/12/2026: word 0 of the value is 0x8248C270 and word 1 is the type bits,
  // 0x8C00C013; the text is not there. The following words are searched: a pointer to the
  // text, or to a node whose first word points to the text.)
  std::string name;
  uint32_t words[6] = {};
  if (guest(value)) {
    for (uint32_t i = 0; i < 6; ++i) words[i] = Load(base, value + 4 * i);
    for (uint32_t i = 2; name.empty() && i < 6; ++i) {
      name = text_at(words[i]);
      if (name.empty() && guest(words[i])) name = text_at(Load(base, words[i]));
      if (name.empty() && guest(words[i])) name = text_at(Load(base, words[i] + 4));
    }
  }
  uint32_t hash = 0x811C9DC5u;
  for (const char c : name) hash = (hash ^ static_cast<uint8_t>(c)) * 0x01000193u;
  g_popup_name.store(hash);
  static std::atomic<uint32_t> logs{0};
  if (logs.fetch_add(1) < 600) {
    REXLOG_INFO("FWCTEST avviso {}: «{}» ({:08X}; valore {:08X}: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X})",
                g_popup_open.load() ? "aperto" : "chiuso", name, hash, value, words[0], words[1], words[2], words[3],
                words[4], words[5]);
  }
}

// The menus inside the match (pause, half time, team management): the game tells the screens
// "StopGamePlay" when one opens and "StartGamePlay" when play resumes (see the sub_82958638
// hook). What this machine's screens are doing there, for the other one: bit 0 in such a
// menu, bit 1 ready for a key (no wait indicator, keys not disabled, still for 0.6 s),
// bits 2-15 announcements made since the menu opened.
uint32_t MatchMenuStatus() {
  if (!g_match_menu.load(std::memory_order_relaxed)) return 0;
  const uint64_t fe = FeStatus();
  const bool ready = (fe & 1) == 0 && (fe >> 17 & 1) == 0 && (static_cast<uint32_t>(fe >> 1) & 0x7FFF) >= 600;
  return 1 | (ready ? 2 : 0) | ((g_fe_count.load() - g_match_menu_count.load()) & 0x3FFF) << 2;
}

uint32_t MenuPadRead(Net& net, uint8_t* base, uint32_t user, uint32_t state, uint32_t result) {
  std::lock_guard lock(net.mutex);
  const bool sides = g_sides_open.load(std::memory_order_relaxed);
  bool host_only = false;  // the current key counts only for the host (a popup of theirs)
  if (user == 0) {
    std::memcpy(net.menu_local, base + state, sizeof(net.menu_local));
    net.menu_local_result = result;
    if (net.me == 0 && g_lobby.load(std::memory_order_relaxed)) {
      // The state of the screens of the two machines (see FeStatus).
      const uint64_t mine = FeStatus(), theirs = net.menu_remote_status;
      const uint32_t my_quiet = static_cast<uint32_t>(mine >> 1) & 0x7FFF, their_quiet = static_cast<uint32_t>(theirs >> 1) & 0x7FFF;
      const bool busy = (mine & 1) != 0 || (theirs & 1) != 0;
      const bool moving = my_quiet < 600 || their_quiet < 600;
      const uint32_t difference = (static_cast<uint32_t>(mine >> 18) - static_cast<uint32_t>(theirs >> 18)) & 0x3FFF;
      const int64_t now = MpNowMs();
      // A screen that declares itself keyless for more than half a minute is no longer believed.
      bool disabled = (mine >> 17 & 1) != 0 || (theirs >> 17 & 1) != 0;
      if (!disabled) {
        net.menu_disabled_since = 0;
      } else {
        if (!net.menu_disabled_since) net.menu_disabled_since = now;
        if (now - net.menu_disabled_since > 30000) disabled = false;
      }
      // The two counts start from zero when the game starts and are equal on the two machines
      // when they are at the same point (tested: difference 0 at the main menu, including a
      // guest who joined from the lobby). (Realigning them on their own "the first time both
      // look still" was wrong: the guest looks still even halfway through the main menu, with
      // 67 announcements still to come; the host's first key was held back and the mirrored
      // menus ended up on a different entry. Tested on 14/12/2026.)
      // Popups (NotifyPopup). After a match the tournaments of the two machines are no longer
      // the same until the host's save is reloaded, and a popup (an injured player, a
      // suspension) can appear on only one: the key that closes it, sent to the other machine
      // too, would pick a menu entry there. So:
      //  - same popup on both (same name: the "Quit" confirmation, "Proceed"):
      //    the keys count for both, as always;
      //  - popup only on the host (or different from the guest's): the host's keys count only
      //    here and do not reach the guest;
      //  - popup only on the guest: the guest closes it by itself (see below), and meanwhile
      //    the host's keys wait.
      // What the screens announce while there is a popup that the other machine does not have
      // does not count as a step: the difference between the counts is realigned.
      const bool popup_here = (mine >> 16 & 1) != 0, popup_there = (theirs >> 16 & 1) != 0;
      const bool same_popup = popup_here && popup_there && (mine >> 32) == (theirs >> 32);
      // The other machine's state arrives a few tens of milliseconds late, and the same popup
      // opens and closes on the two a few tenths of a second apart: a "one-sided" popup is
      // believed to be such only when it has been for a second and a half; until then the
      // keys wait.
      const bool uneven = (popup_here || popup_there) && !same_popup;
      if (!uneven) net.menu_uneven_since = 0;
      else if (!net.menu_uneven_since) net.menu_uneven_since = now;
      const bool lone_popup = uneven && now - net.menu_uneven_since > 1500;
      if (lone_popup) net.menu_lone_ms = now;
      const bool absorbing = lone_popup || now - net.menu_lone_ms < 800;
      if (absorbing) net.menu_gate_offset = difference;
      const bool local_only = lone_popup && popup_here;  // the key counts only for the host
      const bool apart = !absorbing && difference != net.menu_gate_offset;
      const bool here_ready = (mine & 1) == 0 && (mine >> 17 & 1) == 0 && my_quiet >= 600;
      const bool settled = !busy && !disabled && !moving;
      // The host has left the tournament for the main menu: when both machines are still
      // there, it sends its saves to the guest again (including the automatic one made by
      // "Continue"), so that "Load World Cup" loads the same tournament on both.
      // Until then, and for a moment after, its keys wait.
      if (g_resend_at.load() != 0 && now - g_resend_at.load() > 2000 && settled && !lone_popup) {
        g_resend_at.store(0);
        net.menu_resend_until = now + 1500;
        const int fd = net.fd.load();
        if (fd >= 0) std::thread([fd] { SendProfile(fd); }).detach();
        REXLOG_INFO("FWCTEST lobby: al menu principale dopo il torneo, rimando i salvataggi all'ospite");
      }
      // The guest's in-memory tournament is not (yet) the host's: the guest is about to
      // receive it or is loading it (see DbTick). The keys wait, but no longer than twenty-five
      // seconds: if it cannot be done we go on as before, and log it.
      const uint64_t db_mine = g_db_mine.load(), db_theirs = g_db_theirs.load();
      const bool db_differs = db_mine != 0 && db_theirs != 0 && db_mine != db_theirs;
      if (!db_differs) {
        net.menu_db_since = 0;
      } else if (!net.menu_db_since) {
        net.menu_db_since = now;
      } else if (now - net.menu_db_since > 25000 && !net.menu_db_gave_up) {
        net.menu_db_gave_up = true;
        REXLOG_INFO("FWCTEST db: TORNEI DIVERSI da venticinque secondi ({:016X} qui, {:016X} di la'): non aspetto piu'",
                    db_mine, db_theirs);
      }
      if (!db_differs) net.menu_db_gave_up = false;
      const bool db_apart = db_differs && !net.menu_db_gave_up;
      const bool resending = g_resend_at.load() != 0 || now < net.menu_resend_until || db_apart;
      bool closed = local_only ? !here_ready
                               : busy || disabled || moving || apart || resending || uneven;
      if (!closed) {
        net.menu_gate_since = 0;
      } else {
        if (!net.menu_gate_since) net.menu_gate_since = now;
        // Closed for five seconds only because the screens "are moving": it is a screen that
        // calls by itself at intervals, not a transition.
        if (!busy && !disabled && !apart && !resending && !uneven && now - net.menu_gate_since > 5000) closed = false;
      }
      // Different counts for eight seconds IN A ROW with both machines still and keys
      // enabled: one made an extra announcement, or the menus really drifted apart.
      // It is logged and the difference is taken as good, otherwise the host would stay stuck.
      if (apart && settled) {
        if (!net.menu_apart_since) net.menu_apart_since = now;
        if (now - net.menu_apart_since > 8000) {
          REXLOG_INFO("FWCTEST menu: CONTEGGI DIVERSI da otto secondi a macchine ferme (differenza {}, era {}): accetto",
                      difference, net.menu_gate_offset);
          net.menu_gate_offset = difference;
          net.menu_apart_since = 0;
          closed = false;
        }
      } else {
        net.menu_apart_since = 0;
      }
      // The key. A key starts when the pad leaves rest: if the gate is open at that moment it
      // goes through, and stays as it is until released, whatever the gate does afterwards
      // (shortening it to a single read pass, as the 10/12 version did, made the guest lose
      // it, since the guest reads the pad on its own). It goes through for at least 100 ms and
      // for no more than 250: held down, the menus would scroll by themselves, and not the
      // same number of times on the two machines. If the gate is closed the key counts for
      // nobody until it is released.
      const auto stick = [&](int at) { return static_cast<int16_t>(net.menu_local[at] << 8 | net.menu_local[at + 1]); };
      const bool active = (net.menu_local[4] | net.menu_local[5]) != 0 || std::abs(stick(8)) > 16000 ||
                          std::abs(stick(10)) > 16000;
      if (active && !net.menu_press) {
        net.menu_press = true;
        net.menu_press_pass = !closed;
        net.menu_press_local = local_only;
        net.menu_press_ms = now;
        static uint32_t key_logs = 0;
        if (++key_logs <= 4000) {
          REXLOG_INFO("FWCTEST menu: tasto {:02X}{:02X} {}{} (fermo qui {} ms, di la' {} ms{}{}{}{})", net.menu_local[4],
                      net.menu_local[5], closed ? "TRATTENUTO" : "passato", local_only ? " solo qui (avviso)" : "",
                      my_quiet, their_quiet, busy ? ", attesa" : "", disabled ? ", tasti disabilitati" : "",
                      apart ? fmt::format(", punti diversi ({})", difference) : std::string(),
                      uneven && !local_only ? ", avviso su una sola" : db_apart ? ", tornei diversi" : "");
        }
      }
      if (active && net.menu_press_pass && now - net.menu_press_ms <= 250) {
        std::memcpy(net.menu_held, net.menu_local, sizeof(net.menu_held));
      }
      const bool hold = net.menu_press && net.menu_press_pass &&
                        (active ? now - net.menu_press_ms <= 250 : now - net.menu_press_ms < 100);
      if (!active && !hold) net.menu_press = false;
      if (hold) {
        std::memcpy(net.menu_local + 4, net.menu_held + 4, 12);
      } else {
        std::memset(net.menu_local + 4, 0, 12);
      }
      std::memcpy(base + state + 4, net.menu_local + 4, 12);
      host_only = hold && net.menu_press_local;
    }
    Wire wire{};
    wire.kind = 14;
    wire.result = 1;
    wire.key = result;
    wire.hash = FeStatus();
    std::memcpy(wire.state, net.menu_local, sizeof(wire.state));
    if ((net.me != 0 && !sides) || host_only) std::memset(wire.state + 4, 0, 12);
    Send(net, wire);
    // The guest with a popup that the host does not have (or has a different one): closes it
    // by itself, with an A given only to its own game, when the popup has been there for a
    // second and accepts keys; if that is not enough it retries every two seconds.
    if (net.me != 0 && g_lobby.load(std::memory_order_relaxed)) {
      const uint64_t mine = FeStatus(), theirs = net.menu_remote_status;
      const bool popup_here = (mine >> 16 & 1) != 0;
      const bool same_popup = popup_here && (theirs >> 16 & 1) != 0 && (mine >> 32) == (theirs >> 32);
      const int64_t now = MpNowMs();
      // (Its own alone for two seconds in a row: the same popup opens and closes on the two
      // machines a few tenths of a second apart, and closing it here while the host's key
      // also arrives would count twice. Tested on 14/12/2026.)
      const bool lone = popup_here && !same_popup;
      if (!lone) net.menu_uneven_since = 0;
      else if (!net.menu_uneven_since) net.menu_uneven_since = now;
      if (lone && now - net.menu_uneven_since > 2000 && (mine & 1) == 0 && (mine >> 17 & 1) == 0 &&
          now - net.menu_auto_ms > 2000) {
        net.menu_auto_ms = now;
        REXLOG_INFO("FWCTEST menu: avviso solo sull'ospite ({:08X}), lo chiudo", static_cast<uint32_t>(mine >> 32));
      }
    }
  }
  if (user > 1) return result;
  const bool mine = user == net.me;
  if (!net.menu_remote_on || (user == 1 && !sides)) {
    std::memset(base + state + 4, 0, 12);  // the packet number stays, the keys do not
    return 0;
  }
  if (mine) {
    std::memcpy(base + state, net.menu_local, sizeof(net.menu_local));
    return net.menu_local_result;
  }
  std::memcpy(base + state, net.menu_remote, sizeof(net.menu_remote));
  if (user == 0 && net.me != 0 && MpNowMs() - net.menu_auto_ms < 150) {
    std::memset(base + state + 4, 0, 12);
    base[state + 4] = 0x10;  // A, to close a popup that exists only here
  }
  return net.menu_remote_result;
}

// The game's event dispatcher, sub_8268F6C8(?, list, a, b, c, d, e, f): it calls method +4
// of every listener in the list [list+4, list+8). The match update reaches the match objects
// through three of these loops, nested one inside the other.
// In network play the hooks flush the command queue right after the update, i.e. inside
// those loops; if the command is "set up a match" (sub_82A461C8: it destroys the current one
// and creates another: exit, forfeit, end of match), once back outside the loops would carry
// on over the listeners of the destroyed match (seen on 10/12/2026: "INVALID INDIRECT CALL"
// with LR 8268F72C on both machines). Here the loop is redone identically, with this
// addition: when the match is replaced that way, the loops that were already open stop
// there. What remains of the old match's update is no longer of use to anyone.
// An event goes through sub_826915F0(queue, event, ...), which opens up to three of those
// loops; a listener can in turn forward it with another sub_826915F0. The update reaches the
// match with three sub_826915F0 nested inside one another, and the hooks flush the queue from
// inside them (a fourth, for the command). When the command replaces the match, the events
// that were in progress outside (the first three) no longer dispatch anything: neither the
// loop left open, nor those that the same sub_826915F0 would open later (stopping only the
// open loop is not enough, tested: the crash moves to the following loop). Once those are
// finished, everything is as before.
//
// (This whole comment describes two remedies tried on 10/12/2026 and REMOVED because they
// were not enough: redoing the dispatcher by stopping the open loops, then by dropping all
// the events in progress. The crash remained, on the same thread, 120 ms later. The remedy
// that works is a different one: three seconds before replacing the match the game sets the
// flow state to 0 (exit, forfeit) or to 17 (final whistle), and from that moment the hooks no
// longer flush the queue early: the command leaves the queue when the game flushes it, as
// usual.)
//
// sub_82A461C8(listener, ?, ?, message): the handler of "set up a match". Here only the line
// that says whether it happened inside the early flush (it must no longer happen).
REX_EXTERN(__imp__sub_82A461C8);
REX_HOOK_RAW(sub_82A461C8) {
  if (t_flushing) {
    REXLOG_INFO("FWCTEST partita sostituita mentre i ganci svuotano la coda dei comandi: NON DOVEVA");
  }
  __imp__sub_82A461C8(ctx, base);
}

// XInputGetCapabilities(user, flags, caps) = sub_8319BEB8: the other way the game knows
// whether a pad is connected. With the session linked, the second player has the first's
// capabilities.
REX_EXTERN(__imp__sub_8319BEB8);
REX_HOOK_RAW(sub_8319BEB8) {
  const auto saved = ctx;
  __imp__sub_8319BEB8(ctx, base);
  static std::atomic<uint32_t> logs{0};
  if (saved.r3.u32 <= 1 && logs.fetch_add(1) < 12) {
    REXLOG_INFO("FWCTEST pad: capacita' del giocatore {} -> {:08X} (chiamata da {:08X})", saved.r3.u32,
                ctx.r3.u32, static_cast<uint32_t>(saved.lr));
  }
  if (saved.r3.u32 == 1 && ctx.r3.u32 != 0 && g_link.load(std::memory_order_relaxed) == 3) {
    ctx = saved;
    ctx.r3.u64 = 0;
    __imp__sub_8319BEB8(ctx, base);
  }
}

// In the arena, over the network: the host starts the match. On the guest the START of its
// own pad does not count, and when the host has entered the match (its sync packets arrive)
// the hook "presses" START, for 300 ms. Applies with FWC_AUTO_START.
std::atomic<uint32_t> g_enter_game{0};  // calls to the Flash function "EnterGame"
void ArenaStart(Net& net, uint8_t* base, uint32_t state) {
  bool host_started;
  {
    std::lock_guard lock(net.mutex);
    host_started = net.remote_started;
  }
  // If START is accepted the game immediately calls the Flash function "EnterGame" (counted
  // by the sub_82958638 hook): until it is seen, retry every three seconds; once seen, stop
  // pressing (another START after loading has begun does damage). In the first network test
  // (10/12/2026) the first START was lost and the second, 40 s later, was not.
  static std::chrono::steady_clock::time_point begun{};
  static uint32_t packet = 0x7F000000;
  static uint32_t entered_at_first = ~0u, for_match = 0;
  if (for_match != g_match_index.load()) {  // another match of the same session: start over
    for_match = g_match_index.load();
    entered_at_first = ~0u;
    begun = {};
  }
  const auto now = std::chrono::steady_clock::now();
  bool press = false;
  if (host_started) {
    const uint32_t entered = g_enter_game.load();
    if (entered_at_first == ~0u) entered_at_first = entered;
    const bool accepted = entered != entered_at_first;
    if (!accepted &&
        (begun == std::chrono::steady_clock::time_point{} || now - begun > std::chrono::seconds(3))) {
      begun = now;
      REXLOG_INFO("FWCTEST arena: chi ospita ha avviato la partita, premo START");
    }
    press = !accepted && now - begun < std::chrono::milliseconds(300);
  }
  if (press) {
    const uint32_t be = __builtin_bswap32(++packet);
    std::memcpy(base + state, &be, 4);
    base[state + 5] |= 0x10;   // START
  } else {
    base[state + 5] &= static_cast<uint8_t>(~0x10);
  }
}

uint32_t MpPadRead(uint8_t* base, uint32_t user, uint32_t state, uint32_t lr, uint32_t result) {
  Tape& tape = TheTape();
  // The lobby (mp_lobby.cpp): with its panel open the keys are its own and the game does not
  // see them.
  if (state && user <= 3 && !g_own_polls.load(std::memory_order_relaxed) &&
      MpLobbyPad(base, user, state, result)) {
    std::memset(base + state + 4, 0, 12);
    return result;
  }
  if (state && user == 0 && !g_own_polls.load(std::memory_order_relaxed)) {
    if (const uint16_t mask = MpLobbyMask()) {  // keys that the lobby keeps for itself with the panel closed
      base[state + 4] &= static_cast<uint8_t>(~(mask >> 8));
      base[state + 5] &= static_cast<uint8_t>(~(mask & 0xFF));
    }
  }
  // With the session linked, the second player is the other machine's pad: to the game it
  // must always appear connected (at rest when it is not its turn), even if there is only one
  // pad here. Without that, at the start of the match the game reopens the side-selection
  // screen by itself and stays paused.
  if (state && user == 1 && result != 0 && g_link.load(std::memory_order_relaxed) == 3) {
    std::memset(base + state, 0, 16);
    result = 0;
  }
  // The guest waiting for the host's profile and saves: pad at rest, so that "Premi Start"
  // does not go through and the game does not read the settings before they have arrived.
  if (state && user <= 3 && ProfileDir()) {
    if (Net& net = TheNet(); net.enabled && net.me != 0 && !net.profile_ready.load()) {
      static std::atomic<uint32_t> reads{0};
      if (reads.fetch_add(1) == 0) REXLOG_INFO("FWCTEST profilo: aspetto quello di chi ospita, pad fermo");
      std::memset(base + state + 4, 0, 12);
      return result;
    }
  }
  if (!g_own_polls.load(std::memory_order_relaxed) && g_mirror.load(std::memory_order_relaxed) &&
      state && user <= 3) {
    return MenuPadRead(TheNet(), base, user, state, result);
  }
  static const bool auto_start_env = std::getenv("FWC_AUTO_START") != nullptr;
  const bool auto_start = auto_start_env || g_lobby.load(std::memory_order_relaxed);
  if (auto_start && !g_own_polls.load(std::memory_order_relaxed) && state && user == 0 && tape.game &&
      g_seedings.load() + 1 == tape.game) {
    if (Net& net = TheNet(); net.enabled && net.me != 0) ArenaStart(net, base, state);
    return result;
  }
  if (!g_own_polls.load(std::memory_order_relaxed) || !state || user > 3) {
    return result;
  }
  if (Net& net = TheNet(); net.enabled) {
    return NetPadRead(net, base, user, state, result);
  }
  const uint64_t key = g_key.load();
  std::lock_guard lock(tape.mutex);
  if (tape.playing) {
    const auto& keys = tape.keys[user];
    const auto found = keys.find(key);
    if (found != keys.end()) {
      std::memcpy(base + state, found->second.state, sizeof(found->second.state));
      ++tape.replaced;
      return found->second.result;
    }
    // With the simulation stopped the updates are not counted the same way every time: the
    // last state recorded before this key applies. After the end of the tape, the real pad.
    if (++tape.missing <= 3 || tape.missing % 2000 == 0) {
      REXLOG_INFO("FWCTEST nastro: nessuno stato per giocatore {} alla chiave {}.{} (chiamante "
                  "{:08X}, {} mancanti, {} trovati)",
                  user, key >> 24, key & 0xFFFFFF, lr, tape.missing, tape.replaced);
    }
    if (keys.empty() || key > keys.rbegin()->first) return result;
    const PadRead* last = Latest(keys, key);
    if (!last) return result;
    std::memcpy(base + state, last->state, sizeof(last->state));
    return last->result;
  }
  // One state per (player, key): the first one read in that update.
  if (tape.record && tape.last_key[user] != key) {
    tape.last_key[user] = key;
    PadRead read{};
    read.seeding = static_cast<uint8_t>(g_seedings.load());
    read.user = static_cast<uint8_t>(user);
    read.result = static_cast<uint8_t>(result);
    read.key = key;
    std::memcpy(read.state, base + state, sizeof(read.state));
    std::fwrite(&read, sizeof(read), 1, tape.record);
    if ((++tape.recorded & 0xFF) == 0) std::fflush(tape.record);
  }
  return result;
}

// sub_82A46A00(block): called by sub_82A4F560 (at 0x82A4F6A0) on the "Game DataBase" of the
// match about to begin, before the generator is seeded. With FWC_DB_SEND, in the network
// match, the host sends its whole block here and the guest puts it in place of its own: so
// the match is the host's even if the guest had prepared another one (other settings, other
// lineup).
REX_EXTERN(__imp__sub_82A46A00);
REX_HOOK_RAW(sub_82A46A00) {
  constexpr uint32_t kSize = 0x26360;
  const uint32_t db = ctx.r3.u32;
  const bool from_setup = static_cast<uint32_t>(ctx.lr) == 0x82A4F6A4;
  __imp__sub_82A46A00(ctx, base);
  Net& net = TheNet();
  Tape& tape = TheTape();
  // OFF (FWC_DB_EARLY turns it back on): at this point the block is not yet filled, the real
  // exchange is done at the simulation seeding (sub_82E7ABB0 hook).
  if (!from_setup || !net.enabled || !std::getenv("FWC_DB_EARLY") ||
      g_seedings.load() + 1 != tape.game) {
    return;
  }
  uint64_t hash = 1469598103934665603ull;
  for (uint32_t i = 0; i < kSize; ++i) hash = (hash ^ base[db + i]) * 1099511628211ull;
  std::unique_lock lock(net.mutex);
  if (net.me == 0) {
    Wire wire{};
    wire.kind = 4;
    wire.key = kSize;
    wire.result = HaveSeed() ? 1 : 0;
    wire.hash = SessionSeed();
    Send(net, wire);
    const int fd = net.fd.load();
    for (size_t sent = 0; fd >= 0 && sent < kSize;) {
      const ssize_t n = ::send(fd, base + db + sent, kSize - sent, MSG_NOSIGNAL);
      if (n <= 0) break;
      sent += static_cast<size_t>(n);
    }
    REXLOG_INFO("FWCTEST blocco mandato all'ospite, impronta {:016X}", hash);
    return;
  }
  const bool ok = net.arrived.wait_for(lock, std::chrono::seconds(120), [&] { return net.blob_ready; });
  if (!ok || net.blob.size() != kSize) {
    REXLOG_INFO("FWCTEST blocco di chi ospita non arrivato: resta il mio ({:016X})", hash);
    return;
  }
  uint32_t different = 0;
  for (uint32_t i = 0; i < kSize; ++i) different += base[db + i] != static_cast<uint8_t>(net.blob[i]);
  std::memcpy(base + db, net.blob.data(), kSize);
  net.blob_ready = false;
  REXLOG_INFO("FWCTEST blocco di chi ospita messo al posto del mio ({:016X}): {} byte diversi", hash,
              different);
}

// The end of loading of the new lineup in a substitution, sub_829D6838(nis) (handler of
// TeamManagement::SubstitutionLoadEnd): only logged. With the scenes off the match stays
// paused while it loads, and the pause is agreed (see sub_829A06B0).
// Over the network it is not run right away: one machine can finish loading even a second
// before the other, and from then on the two would do the paused passes at different moments
// of the scene (then the first set piece waits forever). It stays pending until the other
// machine has loaded too, and the update runs it on both at the end of the same pass.
REX_HOOK_RAW(sub_829D6838) {
  if (InSyncedGame()) {
    REXLOG_INFO("FWCTEST sostituzione: formazione caricata al messaggio {}", g_syncs.load());
    // (It arrives inside the update, from the message queue, but when the disk has finished.)
    if (TheNet().enabled && PauseSync()) {
      g_load_obj.store(ctx.r3.u32);
      g_load_pending.fetch_add(1);
      return;
    }
  }
  __imp__sub_829D6838(ctx, base);
}

// An event to log with the sync message it arrives at and the thread: it serves to see which
// game transitions fall on the same message on the two instances (decided by the simulation)
// and which do not (decided by loads or by other threads).
void MpEvent(const char* name, uint32_t value) {
  if (!InSyncedGame()) return;
  // A step of the in-match scenes' process (sub_829D77B8, from skip_cutscenes.cpp): the scenes
  // are off in a session, but their steps still run, at the same simulation step on both
  // machines, and from the first one to step 11 (back to play) the title shows a camera of
  // the scene, not the same on the two. The camera hook keeps the view still meanwhile.
  // (Step 0 is the process at rest, when the match is set up.)
  if (std::strcmp(name, "scene-step") == 0) g_scene_active.store(value != 11 && value != 0);
  uint32_t index = 0;
  {
    const auto me = std::this_thread::get_id();
    std::lock_guard lock(g_draw_mutex);
    while (index < g_draw_threads.size() && g_draw_threads[index] != me) ++index;
    if (index == g_draw_threads.size()) g_draw_threads.push_back(me);
  }
  REXLOG_INFO("FWCTEST evento {} {} al messaggio {} (thread {})", name, value, g_syncs.load(), index);
}

// The match flow state change, sub_82D14158(flow, state): the state is at +2600.
// 8 = substitution load, 9 = the same, waiting for the other console (online),
// 12 = before the match, 15 = in play, 16/18 = halftime, 17 = after the match.
REX_EXTERN(__imp__sub_82D14158);
REX_HOOK_RAW(sub_82D14158) {
  const uint32_t old_state = REX_LOAD_U32(ctx.r3.u32 + 2600);
  if (old_state != ctx.r4.u32) MpEvent("stato", old_state * 100 + ctx.r4.u32);
  // (Back in play: whatever scene was running is over. The one of the half-time whistle never
  // reports its end, and the camera would stay still for the first seconds of the second half.)
  if (ctx.r4.u32 == 15 && old_state != 15) g_scene_active.store(false);
  // "Leaving the match": from a play state (14, 15) to another. It does not count before the
  // match begins: to reach state 15 the game needs a few updates. State 13 (waiting for an
  // injury scene) counts as match: with the scenes off the game leaves it only if the
  // simulation keeps running (test of 3/12/2026, seed 2026: stopping the passes left the match
  // stuck there forever, the same on both instances).
  const auto in_match = [](uint32_t state) { return state == 13 || state == 14 || state == 15; };
  const bool was_playing = in_match(old_state);
  const bool playing = in_match(ctx.r4.u32);
  if (playing) {
    g_left_match.store(false, std::memory_order_relaxed);
  } else if (was_playing) {
    g_left_match.store(true, std::memory_order_relaxed);
  }
  g_substate.store(ctx.r4.u32, std::memory_order_relaxed);
  if (ctx.r4.u32 != 0) g_flow_seen.store(true);  // from here on a state 0 means "match over"
  __imp__sub_82D14158(ctx, base);
}

// "Is the match paused?", sub_829A06B0(): the update calls it twice (from 0x8265F04C and
// 0x8265F1A8). Only logged: this answer is not what stops the simulation (with "yes" forced
// the match advanced anyway). What stops it is the update's flag, agreed in sub_8265EFF8.
REX_EXTERN(__imp__sub_829A06B0);
REX_HOOK_RAW(sub_829A06B0) {
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  __imp__sub_829A06B0(ctx, base);
  if ((lr != 0x8265F050 && lr != 0x8265F1AC) || !g_own_polls.load(std::memory_order_relaxed)) return;
  Net& net = TheNet();
  if (!net.enabled) return;
  static bool was_real = false;
  const bool real = (ctx.r3.u32 & 0xFF) != 0;
  if (lr == 0x8265F050 && real != was_real) {
    was_real = real;
    MpEvent("in-pausa", real ? 1 : 0);
  }
}

// sub_82652F30(this, message): the sync message, one per update while the match runs, with
// the game's step counter at +24. Here they are counted and the generator is watched.
REX_HOOK_RAW(sub_82652F30) {
  const uint32_t counter = REX_LOAD_U32(ctx.r4.u32 + 24);
  static uint32_t previous_counter = 0, raw = 0, last_change = 0, idle = 0, logged_seeding = 0;
  static uint64_t previous_hash = 0;
  static bool stopped = true;
  const uint32_t seeding = g_seedings.load();
  if (seeding != logged_seeding || counter < previous_counter) {
    REXLOG_INFO("FWCTEST passi: semina {} riparte da {} (era {}, {} messaggi)", seeding, counter,
                previous_counter, raw);
    logged_seeding = seeding;
    raw = 0;
    last_change = 0;
    idle = 0;
    stopped = true;
    previous_hash = 0;
  }
  ++raw;
  // The counter normally goes up by two: every different jump is logged.
  if (raw > 1 && counter != previous_counter + 2 && InSyncedGame()) {
    static uint32_t jumps = 0;
    if (++jumps <= 300) {
      REXLOG_INFO("FWCTEST contatore da {} a {} all'aggiornamento {}", previous_counter, counter,
                  g_frame.load(std::memory_order_relaxed));
    }
  }
  previous_counter = counter;
  // Once per match: where the message comes from (chain of return addresses on the guest
  // stack), to find the update call that advances the simulation.
  if (raw == 5 && InSyncedGame()) {
    std::string chain;
    uint32_t stack = ctx.r1.u32;
    char text[16];
    std::snprintf(text, sizeof(text), "%08X", static_cast<uint32_t>(ctx.lr));
    chain = text;
    for (int depth = 0; depth < 20; ++depth) {
      const uint32_t previous = Load(base, stack);
      if (previous <= stack || previous - stack > 0x10000) break;
      std::snprintf(text, sizeof(text), " %08X", Load(base, previous - 8));
      chain += text;
      stack = previous;
    }
    REXLOG_INFO("FWCTEST catena del messaggio di sincronia: {}", chain);
  }
  // For keys and comparisons the game's step counter is used, not the message's sequence
  // number: on resuming from a substitution one machine can receive an extra message without
  // the simulation having advanced, and the counter does not move.
  const uint32_t syncs = counter;
  g_syncs.store(syncs, std::memory_order_relaxed);
  g_last_counter.store(counter, std::memory_order_relaxed);
  // The last ball record given to the sync sum is that of this step: it is compared with the
  // other instance.
  {
    Ball ball{};
    {
      std::lock_guard lock(g_draw_mutex);
      ball = g_ball;
    }
    NetSum(seeding, syncs, ball);
  }

  if (const uint32_t rand = g_rand.load()) {
    uint32_t s[6];
    for (int i = 0; i < 6; ++i) s[i] = Load(base, rand + 4 + 4 * i);
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t word : s) hash = (hash ^ word) * 1099511628211ull;
    g_last_hash.store(hash, std::memory_order_relaxed);
    NetHash(seeding, syncs, hash);
    if (hash != previous_hash) {
      if (stopped) {
        REXLOG_INFO("FWCTEST rand riparte semina={} messaggio={} contatore={}", seeding, syncs,
                    counter);
        stopped = false;
      }
      previous_hash = hash;
      last_change = syncs;
      idle = 0;
    } else if (++idle == 90 && !stopped) {  // still for three seconds of play
      stopped = true;
      REXLOG_INFO("FWCTEST rand fermo semina={} dal messaggio={} stato={:08X} {:08X} {:08X} {:08X} "
                  "{:08X} {:08X}",
                  seeding, last_change, s[0], s[1], s[2], s[3], s[4], s[5]);
    }
  }
  __imp__sub_82652F30(ctx, base);
}

// The game's main update, sub_8265EFF8(game, ...). With tape or network, in the chosen match:
// it computes the key of this update's reads, clears the byte at +792 (so the pads are read
// by the update itself, once and always at the same point) and keeps the 30-per-second pace
// that InputThread normally provides.
REX_HOOK_RAW(sub_8265EFF8) {
  const uint32_t game = ctx.r3.u32;
  static uint32_t last_syncs = ~0u, idle = 0, was_seeding = 0, frames = 0;
  static bool was_own = false;
  static std::chrono::steady_clock::time_point next{};
  const uint32_t seeding = g_seedings.load();
  Tape& tape = TheTape();
  Net& net = TheNet();
  const bool own = tape.game && seeding == tape.game && (tape.record || tape.playing || net.enabled);
  if (own != was_own || seeding != was_seeding) {
    if (was_own) {
      REXLOG_INFO("FWCTEST partita {} finita: {} aggiornamenti, {} messaggi di sincronia", was_seeding,
                  frames, last_syncs);
      // The other machine may still be inside for an update or two: it must not wait.
      if (net.enabled) {
        Wire left{};
        left.kind = 11;
        std::lock_guard lock(net.mutex);
        Send(net, left);
      }
    }
    was_own = own;
    was_seeding = seeding;
    g_match_menu.store(false);
    g_scene_active.store(false);
    g_fe_inline.store(false);
    net.match_menu = net.match_gate = false;
    g_sim.store(0);
    g_resume_pending.store(0);
    g_resume_obj.store(0);
    g_load_pending.store(0);
    g_load_obj.store(0);
    g_lineup_pending.store(0);
    g_lineup_obj.store(0);
    last_syncs = ~0u;
    idle = 0;
    frames = 0;
    next = {};
  }
  g_own_polls.store(own, std::memory_order_relaxed);
  if (!own) {
    // Outside the network match (menus, arena): if the host's sides have arrived and differ
    // from mine, I write them here, with the game's whole method (sub_82DCDF40, which also
    // notifies the flow): at match setup it is already too late.
    // Applies only in the arena before the network match (the last match set up is the one
    // immediately before): the host sends its sides every time they change, the guest checks
    // twice a second that its own are the same.
    // (It does NOT work, tested on 3/12/2026: on entering the arena the game clears the pads'
    // sides, having already passed them to the match. They must be the same at the
    // confirmation on the screen.)
    // The pad exchange that began on the side-selection screen ends here, when this machine
    // has set up the arena: from there each one plays with its own pad until the match
    // starts.
    // With FWC_MENU_MIRROR the exchange starts already from the main menu (the first match set
    // up is the menu background), only once.
    static const bool menu_mirror_env = std::getenv("FWC_MENU_MIRROR") != nullptr;
    const bool lobby = g_lobby.load(std::memory_order_relaxed);
    const bool menu_mirror = menu_mirror_env || lobby;
    static bool mirror_done = false;
    // With the lobby the network match number is only known from the side-selection screen
    // onwards. And after a match we go back to the menus together (the host drives), until
    // the next one.
    const bool after_match = lobby && tape.game && seeding > tape.game;
    const bool before_arena = lobby ? !tape.game || seeding + 1 < tape.game || after_match
                                    : tape.game && seeding + 1 < tape.game;
    if (menu_mirror && net.enabled && (!mirror_done || after_match) && !g_mirror.load() && seeding >= 1 &&
        before_arena) {
      g_mirror.store(true);
      g_gate_rebase.store(true);  // the gate realigns the counts of the two machines
      REXLOG_INFO("FWCTEST menu: {}, i pad si scambiano (l'ospite e' spettatore)",
                  after_match ? "di nuovo nei menu dopo la partita" : "al menu principale");
    }
    if (g_mirror.load() && net.enabled && tape.game && seeding + 1 == tape.game) {
      mirror_done = true;
      g_mirror.store(false);
      Wire wire{};
      wire.kind = 14;  // neutral state and "exchange finished"
      std::lock_guard lock(net.mutex);
      Send(net, wire);
      REXLOG_INFO("FWCTEST lati: arrivato all'arena, lo scambio dei pad nei menu finisce");
      // The sides this machine left the screen with (from the game's writes): they go to the
      // other instance, and when both are there we see whether they match.
      Wire sides{};
      sides.kind = 13;
      std::memcpy(sides.state, net.my_sides, sizeof(net.my_sides));
      Send(net, sides);
      net.my_sides_ready = true;
      g_sides_open.store(false);
      CheckSides(net);
    }
    __imp__sub_8265EFF8(ctx, base);
    return;
  }
  uint32_t syncs = g_syncs.load();
  // Five seconds without sync messages: the match is stopped (halftime, end, pause).
  if (syncs != last_syncs && idle >= 150) {
    REXLOG_INFO("FWCTEST gioco riparte semina={} messaggio={}", seeding, syncs);
  }
  idle = syncs != last_syncs ? 0 : idle + 1;
  if (idle == 150) {
    REXLOG_INFO("FWCTEST gioco fermo semina={} al messaggio={} contatore={} impronta={:016X}",
                seeding, syncs, g_last_counter.load(), g_last_hash.load());
  }
  last_syncs = syncs;
  ++frames;
  g_frame.store(frames, std::memory_order_relaxed);
  g_key.store(Key(syncs, idle), std::memory_order_relaxed);  // for the tape only

  // Over the network the two instances proceed one update at a time, together. The game tells
  // the update whether to advance the simulation (the byte in r4; sub_82655D00 advances it on
  // [game+12]) and decides it on its own: a load that starts, a screen that arrives, and one
  // machine stops two or three updates before the other. So each one tells the other, for
  // every update, whether its own would like to advance, and the simulation advances only when
  // both want it: that way they make the same steps.
  // In addition: the match flow state changes at the same message on the two machines (the
  // simulation decides it: whistle, substitution), but the game takes one or two updates to
  // really stop advancing, not the same everywhere. So the simulation advances only in play
  // (states 14 and 15); and if the message counts turn out different anyway, the one that is
  // behind catches up the missing steps by itself.
  // The pacing is done before the exchange: that way between reading the pause state and the
  // simulation step only the wait for the other instance passes (one or two milliseconds).
  {
    const auto now = std::chrono::steady_clock::now();
    if (next > now) std::this_thread::sleep_until(next);
    next = std::max(now, next) + std::chrono::microseconds(33333);
  }
  bool apply_resume = false, apply_load = false, apply_lineup = false;
  if (net.enabled) {
    const bool can = Load(base, game + 12) != 0;
    const bool want = (ctx.r4.u32 & 0xFF) != 0 && can && !g_left_match.load(std::memory_order_relaxed);
    bool agreed = want, forced = false;
    // The internal pause as it is now on this machine.
    bool paused = false;
    uint32_t pause_bits = 0, play_state = 0, phase = 0;
    const bool pause_sync = PauseSync();
    const bool pending = g_resume_pending.load() != 0;
    static uint32_t pending_for = 0, loaded_for = 0;
    pending_for = pending ? pending_for + 1 : 0;
    const bool loaded = g_load_pending.load() != 0;
    loaded_for = loaded ? loaded_for + 1 : 0;
    static uint32_t lineup_for = 0;
    const bool lineup = g_lineup_pending.load() != 0;
    lineup_for = lineup ? lineup_for + 1 : 0;
    if (const uint32_t sim = g_sim.load(std::memory_order_relaxed)) {
      // Game state and command (+608 and +604), for the trace only.
      const uint32_t holder = Load(base, Load(base, sim + 16) + 1040);
      const uint32_t object = holder ? Load(base, holder + 4) : 0;
      if (object) play_state = (Load(base, object + 608) & 0xFF) << 8 | (Load(base, object + 604) & 0xFF);
      // The phase: everything that other threads change whenever it happens and that the
      // simulation looks at (game state, command, saved-aside state, match flow state).
      if (object) {
        phase = (Load(base, object + 608) & 15) | (Load(base, object + 604) & 3) << 4 |
                (Load(base, object + 620) & 15) << 6;
      }
      phase |= (g_substate.load(std::memory_order_relaxed) & 31) << 10;
      const auto saved = ctx;
      ctx.r3.u64 = sim;
      __imp__sub_82A3F9F0(ctx, base);
      // Where the pause comes from: 1 the function, 2 the byte at +3732, 4 [+4820]+145, 8 +3734.
      const uint32_t other = Load(base, sim + 4820);
      pause_bits = ((ctx.r3.u32 & 0xFF) != 0 ? 1 : 0) | (base[sim + 3732] ? 2 : 0) |
                   (other && base[other + 145] ? 4 : 0) | (base[sim + 3734] ? 8 : 0);
      paused = (pause_bits & 9) != 0;
      ctx = saved;
    }
    int pause_agreed = -1;
    {
      std::unique_lock lock(net.mutex);
      Wire wire{};
      wire.kind = 8;
      wire.key = frames;
      wire.result = (want ? 1 : 0) | (paused ? 2 : 0) | (pending ? 4 : 0) | phase << 3 |
                    (loaded ? 1u << 18 : 0) | (lineup ? 1u << 19 : 0);
      wire.hash = syncs;
      const uint32_t ui = MatchMenuStatus();  // the screens here, for the gate of the menus in the match
      std::memcpy(wire.state, &ui, 4);
      Send(net, wire);
      const auto ready = [&] { return net.remote_want.count(frames) != 0; };
      if (!ready()) {
        const auto begin = std::chrono::steady_clock::now();
        // Until the other instance has entered the match we simply wait; after that, twenty
        // seconds without news are a fault.
        bool ok = true;
        // (If the link drops we stop waiting: the session is over.)
        const auto gone = [&] { return Gone(net); };
        if (!net.remote_started) net.arrived.wait(lock, [&] { return net.remote_started || gone(); });
        if (!ready() && !gone()) {
          ok = net.arrived.wait_for(lock, std::chrono::seconds(20), [&] { return ready() || gone(); });
        }
        const uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - begin).count();
        ++net.waits;
        net.waited_us += us;
        if (us > net.worst_us) net.worst_us = us;
        if (!ok && ++net.timeouts <= 3) {
          REXLOG_INFO("FWCTEST rete: l'altra istanza non arriva all'aggiornamento {}", frames);
        }
      }
      const auto theirs = net.remote_want.find(frames);
      if (net.dump_at && !net.dumped && MpNowMs() - net.dump_ms > 12000) DumpRing(net, net.dump_at - 500);
      // The gate of the menus inside the match, for the pad reads of this update: open when
      // both machines are in such a menu, both screens are ready for a key and both have made
      // the same number of announcements since the menu opened. Everything it depends on is
      // known to both for this same update, so both decide the same. (If the counts stay
      // different for five seconds with both ready, the difference is taken as the new
      // normal: otherwise nobody could ever leave the menu.)
      bool menu_same = true;  // both in a menu of the match, or neither
      {
        static uint32_t accepted = 0, seen = 0, since = 0;
        static bool was_menu = false, was_gate = false;
        const auto found = net.remote_ui.find(frames);
        const bool known = found != net.remote_ui.end();
        const uint32_t their_ui = known ? found->second : 0;
        menu_same = !known || ((ui ^ their_ui) & 1) == 0;
        if (known) net.remote_ui.erase(net.remote_ui.begin(), std::next(found));
        const bool menu = ((ui | their_ui) & 1) != 0;
        const bool both_ready = known && (ui & 3) == 3 && (their_ui & 3) == 3;
        // (The difference as the host sees it, so that the two compute the same number.)
        const uint32_t difference = ((net.me == 0 ? ui : their_ui) >> 2) - ((net.me == 0 ? their_ui : ui) >> 2);
        if (menu && !was_menu) accepted = seen = 0, since = frames;
        if (both_ready && difference != accepted) {
          if (difference != seen) {
            seen = difference;
            since = frames;
          } else if (frames - since >= 150) {
            REXLOG_INFO("FWCTEST menu in partita: annunci diversi da cinque secondi a schermate ferme "
                        "(differenza {}, era {}): accetto",
                        static_cast<int32_t>(difference), static_cast<int32_t>(accepted));
            accepted = difference;
          }
        } else {
          seen = difference;
          since = frames;
        }
        net.match_menu = menu;
        net.match_gate = both_ready && difference == accepted;
        if (menu != was_menu || (menu && net.match_gate != was_gate)) {
          static uint32_t logs = 0;
          if (++logs <= 400) {
            REXLOG_INFO("FWCTEST menu in partita: {} all'aggiornamento {} (qui {:X}, di la' {:X})",
                        !menu ? "finito" : net.match_gate ? "cancello aperto" : "cancello chiuso", frames, ui, their_ui);
          }
        }
        was_menu = menu;
        was_gate = net.match_gate;
      }
      if (theirs != net.remote_want.end()) {
        const bool their_want = (theirs->second & 1) != 0;
        const bool their_paused = (theirs->second & 2) != 0;
        const bool their_pending = (theirs->second & 4) != 0;
        const uint32_t their_phase = static_cast<uint32_t>(theirs->second >> 3) & 0x7FFF;
        // The end of the substitution load: when both have loaded (twenty seconds waiting for
        // the other are a fault).
        const bool their_loaded = ((theirs->second >> 18) & 1) != 0;
        // The same for the in-play lineup change (ten seconds at most).
        const bool their_lineup = ((theirs->second >> 19) & 1) != 0;
        apply_lineup = lineup && (their_lineup || lineup_for >= 300);
        if (lineup && !their_lineup && lineup_for == 300) {
          REXLOG_INFO("FWCTEST cambio di formazione in sospeso da 300 aggiornamenti senza l'altra "
                      "istanza: eseguito lo stesso");
        }
        apply_load = loaded && (their_loaded || loaded_for == 600);
        if (loaded && !their_loaded && loaded_for == 600) {
          REXLOG_INFO("FWCTEST sostituzione caricata da 600 aggiornamenti senza l'altra istanza: "
                      "eseguita lo stesso");
        }
        const uint32_t their_syncs = static_cast<uint32_t>(theirs->second >> 20);
        // The pending resume is applied further down, when both have it and have done three
        // paused passes together. Ten seconds waiting for the other are a fault: it is applied
        // and logged.
        if (pending && !their_pending && pending_for == 300) {
          REXLOG_INFO("FWCTEST ripresa in sospeso da 300 aggiornamenti senza quella dell'altra "
                      "istanza: applicata lo stesso");
          apply_resume = true;
        }
        // For the duration of the step the internal pause stays the one read above, even if
        // another thread changes it in the meantime.
        if (pause_sync) pause_agreed = paused ? 1 : 0;
        if (their_syncs == syncs) {
          if (net.apart || net.apart_waiting) {
            REXLOG_INFO("FWCTEST di nuovo pari al messaggio {} ({} aggiornamenti di recupero)", syncs,
                        net.apart);
          }
          net.apart = 0;
          net.apart_waiting = false;
          // We run only if both want it and are in the same phase (internal pause, game state,
          // pending resume): that way they make the same steps and the same paused passes at
          // the same point (those count too: one more, or done before the scene has finished
          // instead of after, and the match is no longer the same), without either one faking
          // a state it does not have. Ten seconds in different phases are a fault: it is let
          // through and logged.
          const bool same = paused == their_paused && pending == their_pending && phase == their_phase;
          agreed = want && their_want && (!pause_sync || same);
          // A menu of the match open on one machine only: no real step until both have it or
          // neither has. From the moment its screens take over (StopGamePlay) the game no
          // longer plays the same way on that machine, well before the pause byte stops the
          // simulation (seen on 21/12/2026 with random pads: the generator differed at the
          // very step the first machine opened the pause). The paused rounds go on: the
          // machine that is behind needs them to open or close its own menu (held back too,
          // the two sat still for ten seconds until the valve below let them go).
          // (Ten seconds like that are a fault: it is let through and logged.)
          static uint32_t menu_apart = 0;
          if (!(pause_sync && !menu_same && !paused && agreed)) {
            menu_apart = 0;
          } else if (++menu_apart <= 300) {
            agreed = false;
          } else if (menu_apart == 301) {
            REXLOG_INFO("FWCTEST menu in partita aperto su una sola da 300 aggiornamenti: si lascia correre");
          }
          if (!pause_sync || same || !(want && their_want)) {
            net.phase_apart = 0;
          } else if (++net.phase_apart > 300) {
            if (net.phase_apart == 301) {
              REXLOG_INFO("FWCTEST fasi diverse da 300 aggiornamenti (qui {:04X}, di la' {:04X}): si "
                          "lascia correre",
                          phase, their_phase);
            }
            agreed = true;
          }
          if (pending && their_pending) {
            ++net.resume_wait;
            if (agreed && paused) ++net.resume_ticks;
            if (net.resume_ticks >= 3 || net.resume_wait >= 90) apply_resume = true;
          }
        } else if (!(syncs < their_syncs ? want && !paused : their_want && !their_paused)) {
          // The one that is behind is not in play yet (it is loading the substitution, say):
          // it may be that it makes the step it is missing by itself when it resumes. Both stay
          // still until it is ready.
          agreed = false;
          if (!net.apart_waiting) {
            net.apart_waiting = true;
            REXLOG_INFO("FWCTEST conteggi diversi all'aggiornamento {}: qui {}, di la' {}; si aspetta "
                        "che chi e' indietro sia in gioco",
                        frames, syncs, their_syncs);
          }
        } else if (++net.apart <= 10) {
          // The one that is behind advances alone, the other waits.
          agreed = forced = syncs < their_syncs;
          if (net.apart == 1) {
            REXLOG_INFO("FWCTEST conteggi diversi all'aggiornamento {}: qui {}, di la' {}; chi e' "
                        "indietro recupera",
                        frames, syncs, their_syncs);
          }
        } else {
          if (net.apart == 11) {
            REXLOG_INFO("FWCTEST recupero fallito: qui {}, di la' {}", syncs, their_syncs);
          }
          agreed = want && their_want;
        }
        if (want && !agreed) ++net.held;
        if (!want && their_want) ++net.held_there;
        // Trace: one line every time something changes (who wants to advance, who is paused,
        // what was decided).
        const uint32_t trace = (want ? 1 : 0) | (their_want ? 2 : 0) | (paused ? 4 : 0) |
                               (their_paused ? 8 : 0) | (agreed ? 16 : 0) | (forced ? 32 : 0) |
                               (their_syncs != syncs ? 64 : 0) | (pending ? 128 : 0) |
                               (their_pending ? 256 : 0) | pause_bits << 9 | phase << 13 |
                               (menu_same ? 0u : 1u << 28);
        static uint32_t was_trace = ~0u, was_their_phase = ~0u;
        if ((trace != was_trace || their_phase != was_their_phase) && ++net.pause_logs <= 4000) {
          REXLOG_INFO("FWCTEST giro {} passo {} (di la' {}): vuole {}/{} pausa {}/{} (da {}, stato {} "
                      "comando {}) ripresa {}/{} fase {:04X}/{:04X}{} -> {}",
                      frames, syncs, their_syncs, want ? 1 : 0, their_want ? 1 : 0, paused ? 1 : 0,
                      their_paused ? 1 : 0, pause_bits, play_state >> 8, play_state & 0xFF,
                      pending ? 1 : 0, their_pending ? 1 : 0, phase, their_phase,
                      menu_same ? "" : " menu su una sola",
                      forced ? "recupero" : agreed ? (paused ? "giro in pausa" : "passo") : "fermo");
        }
        was_trace = trace;
        was_their_phase = their_phase;
        net.remote_want.erase(net.remote_want.begin(), std::next(theirs));
      }
      if (frames % 1800 == 0) {
        REXLOG_INFO("FWCTEST aggiornamento {}: {} messaggi di sincronia, simulazione trattenuta {} "
                    "volte qui e {} di la', {} attese ({} ms, peggiore {} ms)",
                    frames, syncs, net.held, net.held_there, net.waits, net.waited_us / 1000,
                    net.worst_us / 1000);
      }
    }
    if (forced) {
      ctx.r4.u64 = (ctx.r4.u64 & ~0xFFull) | 1;
    } else if (!agreed) {
      ctx.r4.u64 = ctx.r4.u64 & ~0xFFull;
    }
    g_tick_frame.store(agreed, std::memory_order_relaxed);
    g_pause_agreed.store(agreed && !forced ? pause_agreed : -1, std::memory_order_relaxed);
    g_step_frame.store(agreed && (forced || !paused || !pause_sync), std::memory_order_relaxed);
  } else {
    g_pause_agreed.store(-1, std::memory_order_relaxed);
  }

  // In the updates that advance the simulation the "FE" update too (screens, match flow,
  // pause menu: sub_8265E810) is made by the update itself, once and at a fixed point,
  // instead of by the FE thread whenever it happens: the game allows for it, the byte at +312
  // just has to be zero (like +792 for the pads). Meanwhile the FE thread skips its own (see
  // the sub_8265E810 hook). Left to its thread, the pause menu opened at a different step on
  // the two machines, and from the moment its screens take over the game no longer plays the
  // same way: with random pads the matches separated at one pause in three (21/12/2026).
  // In the updates that do not advance (pause, half time, loads) it stays on its thread:
  // there it can wait for the main loop, and made from here every update took half a second.
  const bool fe_inline = net.enabled && g_step_frame.load(std::memory_order_relaxed);
  if (fe_inline != g_fe_inline.load(std::memory_order_relaxed)) {
    g_fe_inline.store(fe_inline);
    // The FE thread may be in the middle of one: it is given a moment to finish.
    if (fe_inline && g_fe_mutex.try_lock_for(std::chrono::milliseconds(100))) g_fe_mutex.unlock();
  }
  const uint8_t input_thread = base[game + 792];
  const uint8_t fe_thread = base[game + 312];
  base[game + 792] = 0;
  if (fe_inline) base[game + 312] = 0;
  t_in_update = true;
  __imp__sub_8265EFF8(ctx, base);
  t_in_update = false;
  base[game + 792] = input_thread;
  if (fe_inline) base[game + 312] = fe_thread;

  // The dispatch of the in-play lineup change, agreed (see the sub_82A5E038 hook): it goes
  // before the queue flush below, so that its handler runs in this same update on both
  // machines.
  if (apply_lineup) {
    if (const uint32_t teams = g_lineup_obj.load()) {
      const auto saved = ctx;
      ctx.r3.u64 = teams;
      t_lineup_apply = true;
      __imp__sub_82A5E038(ctx, base);
      t_lineup_apply = false;
      ctx = saved;
      g_lineup_pending.store(0);
      REXLOG_INFO("FWCTEST cambio di formazione in gioco mandato dopo l'aggiornamento {} al passo {}",
                  frames, g_syncs.load());
    }
  }

  // The game has three deferred-event queues, which the main loop flushes one after the other
  // on every pass (sub_8265B0C0: [0x839C7D80], [0x839C7D78], [0x839C7D98], method at +16 of
  // the vtable). The commands that originate from the pads come out of the third, and their
  // handlers touch the simulation (sub_83321730 restarts the positioning of all the players).
  // Updates come out of another queue: if there are two in a row, the command born from the
  // first arrives after the second instead of before, and not the same on two machines. Over
  // the network the third queue is flushed here, right after each update. If flushing it
  // starts an update (then it is the wrong queue) we stop and log it.
  // Not after the final whistle (flow state 17): there the command that tears down the match
  // comes out of the queue, and tearing it down from in here, while the game is still
  // distributing this update to the match objects, sends it onto an already destroyed object
  // (seen on 10/12/2026: "INVALID INDIRECT CALL" in sub_8268F6C8 on both machines, right
  // after "Advance"). With the match over there is nothing left to keep aligned to the step.
  // The same applies to leaving the pause menu (forfeit): the state goes to 0 three seconds
  // before the match is torn down (seen: 15 -> 0 at 19:39:10, teardown at 19:39:13).
  const uint32_t flow = g_substate.load(std::memory_order_relaxed);
  if (net.enabled && PauseSync() && !g_no_flush.load() && flow != 17 && !(flow == 0 && g_flow_seen.load())) {
    if (t_flushing) {
      g_no_flush.store(true);
      REXLOG_INFO("FWCTEST aggiornamento partito dentro lo svuotamento della coda dei comandi: non "
                  "la svuoto piu'");
    } else if (const uint32_t queue = Load(base, 0x839C7D98)) {
      const auto saved = ctx;
      ctx.r3.u64 = queue;
      t_flushing = true;
      __imp__sub_8268F008(ctx, base);
      t_flushing = false;
      ctx = saved;
    }
  }

  // The end of the substitution load, agreed.
  if (apply_load) {
    if (const uint32_t nis = g_load_obj.load()) {
      const auto saved = ctx;
      ctx.r3.u64 = nis;
      __imp__sub_829D6838(ctx, base);
      ctx = saved;
      g_load_pending.fetch_sub(1);
      REXLOG_INFO("FWCTEST sostituzione: fine caricamento eseguita dopo l'aggiornamento {} al passo {}",
                  frames, g_syncs.load());
    }
  }

  // The agreed resume: the game state goes back to the saved-aside one, here and there at the
  // end of the same update, so the next one is a real step for both.
  if (apply_resume) {
    if (const uint32_t owner = g_resume_obj.load()) {
      const auto saved = ctx;
      ctx.r3.u64 = owner;
      __imp__sub_833DCF68(ctx, base);
      ctx = saved;
      g_resume_pending.fetch_sub(1);
      net.resume_ticks = net.resume_wait = 0;
      static uint32_t logs = 0;
      if (++logs <= 400) {
        REXLOG_INFO("FWCTEST ripresa applicata dopo l'aggiornamento {} al passo {} (stato {})", frames,
                    g_syncs.load(), Load(base, Load(base, owner + 1992) + 608));
      }
    }
  }
}

// The resume, sub_833DCF68(x): the game state ([x+1992]+608) goes back to the one set aside at
// +620. The game requests it when the (switched-off) scene has finished, not at the same
// update on the two machines. In a network match it is not executed right away: it stays
// pending until the other instance has it too, and the update (sub_8265EFF8) executes it on
// both at the end of the same round.
REX_HOOK_RAW(sub_833DCF68) {
  // When the simulation itself requests it, inside the update (from sub_833DCFF0, at every
  // step until it takes effect), it falls at the same step everywhere and must be executed
  // immediately. (It is recognized by the return address, not by the thread: with
  // the screens updated by the main update, the request coming from the finished scene also
  // arrives inside the update.)
  if (static_cast<uint32_t>(ctx.lr) == 0x833DD038 || !InSyncedGame() || !TheNet().enabled ||
      !PauseSync()) {
    __imp__sub_833DCF68(ctx, base);
    return;
  }
  const uint32_t owner = ctx.r3.u32;
  const uint32_t object = Load(base, owner + 1992);
  g_resume_obj.store(owner);
  const uint32_t pending = g_resume_pending.fetch_add(1) + 1;
  static uint32_t logs = 0;
  if (++logs <= 400) {
    REXLOG_INFO("FWCTEST ripresa chiesta al passo {} aggiornamento {} ({}, chiamata da {:08X}): stato {}, "
                "da parte {}, in sospeso {}",
                g_syncs.load(), g_frame.load(), t_in_update ? "dentro l'aggiornamento" : "da fuori",
                static_cast<uint32_t>(ctx.lr), Load(base, object + 608), Load(base, object + 620),
                pending);
  }
}

// The dispatch of Gameplay::InPlayLineupChange, sub_82A5E038(team management): it builds the
// message with the two lineups (2672 bytes) and puts it in the command queue; its handler
// (sub_83324150 -> sub_83321730) restarts the positioning of all the players. It is called by
// a periodic check (sub_82A60390) when, after a substitution, the game has restarted and
// one of the bytes at +1507/+1510/+1511 is set: not at the same step on two machines, and a
// one-update difference is enough to split the matches. On the network the dispatch stays
// pending (the check calls again as long as the bytes stay set: it counts only once) until
// the other instance has it too; then the update does it on both at the end of the same
// round, with the lineups as they were at that moment.
REX_HOOK_RAW(sub_82A5E038) {
  if (t_lineup_apply || !InSyncedGame() || !TheNet().enabled || !PauseSync()) {
    __imp__sub_82A5E038(ctx, base);
    return;
  }
  g_lineup_obj.store(ctx.r3.u32);
  if (g_lineup_pending.exchange(1) == 0) {
    REXLOG_INFO("FWCTEST cambio di formazione in gioco in sospeso al passo {} aggiornamento {} ({})",
                g_syncs.load(), g_frame.load(), t_in_update ? "dentro" : "da fuori");
  }
}

// The "Select Sides" screen talks to the game through two functions called by its script:
// SetControllerSide(pad, side) = sub_836CEC78 and GetControllerSide(pad) = sub_836CECE0.
// They read the arguments from the script (sub_82F56DD8(index) then sub_82F53970) and call
// methods 9 and 10 (vtable +36 and +40) of the object in [0x83AE97A8]. Here we log: the first
// time the addresses of the two methods, then every write with pad and side.
REX_EXTERN(__imp__sub_836CEC78);
REX_EXTERN(__imp__sub_836CECE0);
REX_EXTERN(__imp__sub_82F56DD8);
REX_EXTERN(__imp__sub_82F53970);
std::atomic<uint64_t> g_side_reads{0};  // side reads: the side-selection screen is open
REX_HOOK_RAW(sub_836CEC78) {
  const auto saved = ctx;
  uint32_t args[2];
  for (uint32_t i = 0; i < 2; ++i) {
    ctx.r3.u64 = i;
    __imp__sub_82F56DD8(ctx, base);
    __imp__sub_82F53970(ctx, base);
    args[i] = ctx.r3.u32;
    ctx = saved;
  }
  REXLOG_INFO("FWCTEST lato: pad {} messo sul lato {}", args[0], static_cast<int32_t>(args[1]));
  {
    // Once: where a native screen function is called from (to find the single point all of
    // them go through), with the registers that might tell which one.
    static std::atomic<bool> once{false};
    if (!once.exchange(true)) {
      std::string chain;
      char text[16];
      std::snprintf(text, sizeof(text), "%08X", static_cast<uint32_t>(saved.lr));
      chain = text;
      uint32_t stack = saved.r1.u32;
      for (int depth = 0; depth < 6; ++depth) {
        const uint32_t previous = Load(base, stack);
        if (previous <= stack || previous - stack > 0x10000) break;
        std::snprintf(text, sizeof(text), " %08X", Load(base, previous - 8));
        chain += text;
        stack = previous;
      }
      REXLOG_INFO("FWCTEST nativa chiamata da: {} (r3 {:08X} r4 {:08X} r11 {:08X} ctr {:08X} r31 {:08X} r30 {:08X})",
                  chain, saved.r3.u32, saved.r4.u32, saved.r11.u32, saved.ctr.u32, saved.r31.u32, saved.r30.u32);
    }
  }
  if (args[0] < 4) {
    Net& net = TheNet();
    std::lock_guard lock(net.mutex);
    net.my_sides[args[0]] = static_cast<int32_t>(args[1]);
  }
  // When it opens, the screen puts the four pads in the center (-1) and then the first one on
  // its team: the last of the four says it is open. With FWC_SIDES_TOGETHER from here on the
  // pads are exchanged between the two instances (see MenuPadRead) until each one reaches
  // the arena. With the lobby the network match is the second one set up from here: first the
  // arena, then the match.
  if (args[0] == 3 && args[1] == 0xFFFFFFFF) {
    const uint32_t index = g_match_index.fetch_add(1) + 1;
    DumpTwisters(index - 1);  // the tournament's Mersenne Twister so far, to be compared
    if (g_lobby.load()) {
      Tape& tape = TheTape();
      const uint32_t game = g_seedings.load() + 2;
      REXLOG_INFO("FWCTEST lobby: partita {} della sessione, sara' la numero {} allestita", index, game);
      tape.game = game;
      Net& net = TheNet();
      std::lock_guard lock(net.mutex);
      ResetNetMatch(net);
    }
  }
  if (args[0] == 3 && args[1] == 0xFFFFFFFF && !g_sides_open.exchange(true)) {
    static const bool together_env = std::getenv("FWC_SIDES_TOGETHER") != nullptr;
    const bool together = together_env || g_lobby.load();
    if (together && TheNet().enabled) g_mirror.store(true);
    REXLOG_INFO("FWCTEST lati: schermata aperta{}", g_mirror.load() ? ", i pad si scambiano" : "");
  }
  __imp__sub_836CEC78(ctx, base);
}
REX_HOOK_RAW(sub_836CECE0) {
  if (g_side_reads.fetch_add(1) % 300 == 0) {
    REXLOG_INFO("FWCTEST lato: lettura numero {} (schermata dei lati aperta)", g_side_reads.load());
  }
  __imp__sub_836CECE0(ctx, base);
}

// The two real methods of the object in [0x83AE97A8] are sub_82DCDF40(object, pad, side) and
// sub_82DCDF88(object, pad): -1 center, 0 the home team (on the left), 1 the away team. The
// write is sub_82D96220(object, pad, side) plus a command (118) to the flow.
// (Writing the host's sides into the guest's game at match setup, from sub_82A4F560, or while
// it waits in the arena, is NOT enough: tried on 3/12/2026, the matches diverge anyway from
// the first step. And sub_82DCDF40 called from the setup does not return.)

// A screen transition requested by the game flow, sub_82958638(?, 0, name, 0): the name is a
// string ("TransitionFromSideSelect" when the side-selection screen is confirmed). Every name
// is logged; when the sides are confirmed the sides of the four pads are read, as they were at
// that moment, to compare them with those of the other instance.
REX_EXTERN(__imp__sub_82958638);
REX_HOOK_RAW(sub_82958638) {
  DbTick(ctx, base);  // the tournament state, on the screens thread
  const uint32_t pointer = ctx.r5.u32;
  if (pointer >= 0x82000000 && pointer < 0x84000000) {
    const char* name = reinterpret_cast<const char*>(base + pointer);
    // The tournament hub ("the FIFA.com page") and the exit to the main menu: between the
    // two there is a tournament in memory, and its state is kept identical on both machines.
    if (std::strcmp(name, "EnterFifaWebPage") == 0 && !g_in_tournament.exchange(true)) {
      g_db_dirty.store(true);
      REXLOG_INFO("FWCTEST db: dentro un torneo");
    }
    if (std::strncmp(name, "QuitTournamentToMainMenu", 24) == 0 && g_in_tournament.exchange(false)) {
      g_db_mine.store(0);
      g_db_theirs.store(0);
      for (int part = 0; part < kDbParts; ++part) {
        g_db_mine_part[part].store(0);
        g_db_theirs_part[part].store(0);
        g_db_sent_part[part].store(0);
      }
      REXLOG_INFO("FWCTEST db: fuori dal torneo");
    }
    // (In the World Cup path the side confirmation does not go through here: the confirmed
    // sides are followed from the SetControllerSide writes and compared on arrival in the
    // arena.) One line per name, skipping the one that arrives every second and consecutive
    // repetitions.
    if (std::strcmp(name, "EnterGame") == 0) g_enter_game.fetch_add(1);
    // For the menu gate (MenuPadRead): when the screens last moved (excluding the calls that
    // arrive on their own at intervals) and whether the busy indicator is showing.
    if (std::strcmp(name, "updateTimeCount") != 0 && std::strcmp(name, "ChyronUpdate") != 0 &&
        std::strcmp(name, "UpdateCurrentlyPlaying") != 0) {
      g_fe_activity_ms.store(MpNowMs());
      uint32_t hash = 0x811C9DC5u;  // the last call: tells where this machine is
      for (const char* c = name; *c; ++c) hash = (hash ^ static_cast<uint8_t>(*c)) * 0x01000193u;
      g_fe_last.store(hash);
    }
    // The host leaves the tournament for the main menu: its saves must be sent again to the
    // guest (the menu gate does it when both machines are idle).
    if (std::strncmp(name, "QuitTournamentToMainMenu", 24) == 0 && g_lobby.load() && TheNet().me == 0 &&
        g_link.load() == 3) {
      g_resend_at.store(MpNowMs());
    }
    // A menu inside the network match opens and closes (MatchMenuStatus).
    if (std::strcmp(name, "StopGamePlay") == 0 && InSyncedGame() && !g_match_menu.exchange(true)) {
      g_match_menu_count.store(g_fe_count.load());
    }
    if (std::strcmp(name, "StartGamePlay") == 0) g_match_menu.store(false);
    if (std::strcmp(name, "ShowBusyIndicator") == 0) g_fe_busy_ms.store(MpNowMs());
    if (std::strcmp(name, "HideBusyIndicator") == 0) g_fe_busy_ms.store(0);
    MpLobbyFlash(name);
    static std::mutex last_mutex;
    static std::string last;
    static uint32_t logs = 0;
    std::lock_guard lock(last_mutex);
    if (last != name && std::strcmp(name, "updateTimeCount") != 0 && ++logs <= 1500) {
      last = name;
      REXLOG_INFO("FWCTEST schermata: {:.40}", name);
    }
  }
  __imp__sub_82958638(ctx, base);
}

// A simulation handler whose caller and timing we want to know: step, update, whether inside
// the update and in what kind of round, and the chain of callers. sub_83321730 is the one
// that, on a referee decision, restarts the positioning of all the players (25 draws): in the
// test of 2/12 with seed 4242 the guest executed it one step after the host, mid-game.
#define FWC_CHAIN_LOG(address)                                                                  \
  REX_EXTERN(__imp__sub_##address);                                                             \
  REX_HOOK_RAW(sub_##address) {                                                                 \
    static std::atomic<uint32_t> logs{0};                                                       \
    if (InSyncedGame() && TheNet().enabled && logs.fetch_add(1) < 1500) {                       \
      std::string chain;                                                                        \
      char text[16];                                                                            \
      std::snprintf(text, sizeof(text), "%08X", static_cast<uint32_t>(ctx.lr));                 \
      chain = text;                                                                             \
      uint32_t stack = ctx.r1.u32;                                                              \
      for (int depth = 0; depth < 14; ++depth) {                                                \
        const uint32_t previous = Load(base, stack);                                            \
        if (previous <= stack || previous - stack > 0x10000) break;                             \
        std::snprintf(text, sizeof(text), " %08X", Load(base, previous - 8));                   \
        chain += text;                                                                          \
        stack = previous;                                                                       \
      }                                                                                         \
      REXLOG_INFO("FWCTEST gestore " #address " al passo {} aggiornamento {} ({}, {}): {}",      \
                  g_syncs.load(), g_frame.load(), t_in_update ? "dentro" : "da fuori",          \
                  g_step_frame.load() ? "passo" : g_tick_frame.load() ? "giro in pausa" : "fermo", \
                  chain);                                                                       \
    }                                                                                           \
    __imp__sub_##address(ctx, base);                                                            \
  }
FWC_CHAIN_LOG(83321730)

// The other game-state commands, only logged: who issues them and when.
#define FWC_STATE_COMMAND(address)                                                              \
  REX_EXTERN(__imp__sub_##address);                                                             \
  REX_HOOK_RAW(sub_##address) {                                                                 \
    const uint32_t object = Load(base, ctx.r3.u32 + 56);                                        \
    const uint32_t state = Load(base, object + 608), command = Load(base, object + 604);        \
    __imp__sub_##address(ctx, base);                                                            \
    static uint32_t logs = 0;                                                                   \
    if (InSyncedGame() && TheNet().enabled && ++logs <= 300) {                                  \
      REXLOG_INFO("FWCTEST comando di stato " #address " al passo {} aggiornamento {} ({}): stato {} "  \
                  "-> {}, comando {} -> {}",                                                    \
                  g_syncs.load(), g_frame.load(), t_in_update ? "dentro" : "da fuori", state,   \
                  Load(base, object + 608), command, Load(base, object + 604));                 \
    }                                                                                           \
  }
FWC_STATE_COMMAND(833D4A30)
FWC_STATE_COMMAND(833D4A80)
FWC_STATE_COMMAND(833D4AA0)
FWC_STATE_COMMAND(833D4AD8)
FWC_STATE_COMMAND(833D4B08)

// The simulation step, sub_82A47BB0(simulation), called by the update through sub_82655D00.
// It asks "paused?" twice (sub_82A3F9F0, plus the byte at +3734): the first decides whether
// the match advances, the second whether the sync message goes out. On the network, for the
// duration of the step, the answer is the one agreed with the other instance.
REX_EXTERN(__imp__sub_82A47BB0);
REX_HOOK_RAW(sub_82A47BB0) {
  if (!InSyncedGame() || !TheNet().enabled) {
    __imp__sub_82A47BB0(ctx, base);
    return;
  }
  const uint32_t sim = ctx.r3.u32;
  g_sim.store(sim, std::memory_order_relaxed);
  const int agreed = g_pause_agreed.load(std::memory_order_relaxed);
  const uint32_t writes = g_pause_writes.load();
  const uint8_t flag = base[sim + 3734];
  if (agreed == 0 && flag) base[sim + 3734] = 0;
  t_in_tick = agreed >= 0;
  __imp__sub_82A47BB0(ctx, base);
  t_in_tick = false;
  // The byte cleared for the step goes back as it was, if nobody rewrote it in the meantime.
  if (agreed == 0 && flag && g_pause_writes.load() == writes) base[sim + 3734] = flag;
}

REX_HOOK_RAW(sub_82A3F9F0) {
  __imp__sub_82A3F9F0(ctx, base);
  if (t_in_tick) {
    const int agreed = g_pause_agreed.load(std::memory_order_relaxed);
    if (agreed >= 0) ctx.r3.u64 = agreed;
  }
}

// The handlers that set and clear the pause byte at +3734 (from other threads).
REX_EXTERN(__imp__sub_82A2EF18);
REX_HOOK_RAW(sub_82A2EF18) {
  g_pause_writes.fetch_add(1);
  __imp__sub_82A2EF18(ctx, base);
}
REX_EXTERN(__imp__sub_82A2EF38);
REX_HOOK_RAW(sub_82A2EF38) {
  g_pause_writes.fetch_add(1);
  __imp__sub_82A2EF38(ctx, base);
}
// The camera after a menu of the match. sub_82E74940(driver) updates the camera once per
// update, on the main thread, with a fixed time step, also in the paused rounds. The driver
// keeps the current view at driver+16 (three blocks of 96 bytes up to +304) and the active
// camera at driver+352: in play the gameplay camera, which moves the view a little at every
// update starting from where it is. As long as the match just runs the view is the same on
// the two machines bit for bit. When the pause menu opens the game switches to a pause
// camera, one of a handful of presets; when the menu closes the gameplay camera (a new object
// every time) starts again from that view and eases back for seconds. If the two machines
// did not have the same view there, until it has arrived the cameras differ in the sixth
// digit, and the sticks are relative to the camera: the first player who moves does it in a
// slightly different direction, and the matches separate (found on 21/12/2026 with random
// pads: one pause in three; the ball differed some ten steps after the pads started moving
// again). The presets are now picked the same on both (see the rand() hook, sub_8319CFB0);
// on top of that, while a menu of the match is up and until the first step after it, the
// driver is not updated: the view stays the one of the last step, the pause camera is never
// mixed into it, and behind the menu one sees the frozen match instead of the pause camera's
// angle. As a last guard, before the first step after the menu the view is put back as it was
// after the latest step on which the two machines had the same one.
REX_EXTERN(__imp__sub_82E74940);
REX_HOOK_RAW(sub_82E74940) {
  const uint32_t driver = ctx.r3.u32;
  const bool step = g_step_frame.load(std::memory_order_relaxed);
  constexpr uint32_t kView = 16, kViewSize = 288;
  // The views after the last steps: after a menu the one put back is the latest on which the
  // two machines agreed (their fingerprints are exchanged, packet 12), not simply the last.
  struct Saved {
    uint64_t step = 0;
    uint8_t bytes[kViewSize];
  };
  static Saved ring[48];
  static uint32_t ring_next = 0, ring_count = 0, saved_driver = 0;
  static bool menu_since = false;
  Net& net = TheNet();
  if (!InSyncedGame() || !net.enabled) {
    saved_driver = 0;
    ring_count = 0;
    menu_since = false;
    __imp__sub_82E74940(ctx, base);
    return;
  }
  // (From the moment the menu opens, also in the step or two the simulation still makes
  // before it stops: the pause camera is already up there. The same while the process of an
  // in-match scene runs, a whistle or a substitution: its camera is not the same on the two
  // machines either. If a scene never reports its end, four seconds of play release it.)
  static uint32_t scene_steps = 0;
  bool scene = g_scene_active.load(std::memory_order_relaxed);
  if (!scene) {
    scene_steps = 0;
  } else if (step && ++scene_steps > 120) {
    g_scene_active.store(false);
    scene = false;
    REXLOG_INFO("FWCTEST telecamera: scena senza fine dopo 120 passi, la lascio andare (passo {})", g_syncs.load());
  }
  const bool menu = g_match_menu.load(std::memory_order_relaxed) || scene;
  if (menu) menu_since = true;
  if (step && !menu && menu_since) {
    menu_since = false;
    uint64_t agreed = 0;
    {
      std::lock_guard lock(net.mutex);
      agreed = net.view_equal;
    }
    const Saved* best = nullptr;
    const Saved* last = nullptr;
    for (uint32_t i = 0; i < ring_count; ++i) {
      const Saved& saved = ring[i];
      if (!last || saved.step > last->step) last = &saved;
      if (saved.step <= agreed && (!best || saved.step > best->step)) best = &saved;
    }
    const bool usable = saved_driver == driver && best != nullptr;
    const bool changed = usable && std::memcmp(base + driver + kView, best->bytes, kViewSize) != 0;
    if (usable) std::memcpy(base + driver + kView, best->bytes, kViewSize);
    static uint32_t logs = 0;
    if (++logs <= 200) {
      REXLOG_INFO("FWCTEST telecamera dopo il menu: vista {} (aggiornamento {} passo {}; del passo {}, ultimo {}, "
                  "concordato {})",
                  !usable ? "NON rimessa: nessuna concordata da parte" : changed ? "rimessa com'era" : "rimasta com'era",
                  g_frame.load(), g_syncs.load(), best ? best->step : 0, last ? last->step : 0, agreed);
    }
  }
  if (!(menu_since && saved_driver == driver)) __imp__sub_82E74940(ctx, base);  // frozen behind the menu
  if (step) {
    // (After a step: the view the simulation's next step will read the sticks against. Its
    // fingerprint goes to the other machine, which compares it with its own.)
    if (saved_driver != driver) ring_count = ring_next = 0;
    saved_driver = driver;
    Saved& saved = ring[ring_next];
    ring_next = (ring_next + 1) % 48;
    if (ring_count < 48) ++ring_count;
    saved.step = g_syncs.load(std::memory_order_relaxed);
    std::memcpy(saved.bytes, base + driver + kView, kViewSize);
    uint32_t hash = 2166136261u;
    for (uint32_t at = 0; at < kViewSize; at += 4) hash = (hash ^ Load(base, driver + kView + at)) * 16777619u;
    Wire wire{};
    wire.kind = 12;
    wire.key = saved.step;
    wire.hash = hash;
    std::lock_guard lock(net.mutex);
    net.own_view[wire.key] = hash;
    Send(net, wire);
    CompareViews(net);
  }
}

// The match clock, sub_8299E340(clock, step, paused): the update calls it (at 0x8265F1A0) at
// every round and adds the step to the total time and, if not paused, to the game time, from
// which the step counter comes. It does so even when the simulation does not advance: on the
// next round the game catches up with a double step. On the network the game time advances
// only in the updates in which the simulation advances, so every step always counts as one
// and the counters of the two machines stay equal even when one is held back and the other
// is not.
REX_EXTERN(__imp__sub_8299E340);
REX_HOOK_RAW(sub_8299E340) {
  if (static_cast<uint32_t>(ctx.lr) == 0x8265F1A4 && g_own_polls.load(std::memory_order_relaxed) &&
      TheNet().enabled) {
    // Not in the rounds either in which the simulation runs but is in internal pause:
    // otherwise the time accumulates and on resume the counter jumps, not necessarily the
    // same on the two machines.
    ctx.r5.u64 = g_step_frame.load(std::memory_order_relaxed) ? 0 : 1;
  }
  __imp__sub_8299E340(ctx, base);
}

// The InputThread round timer (call at 0x8265ACFC): it waits as usual, but with the reads
// delegated to the update it answers "not yet".
// The "FE" update, sub_8265E810(game+240): it is called by the main update (at 0x8265F1E0, if
// the byte at game+312 is zero) or by the FE thread from its loop (sub_8265F5F0, at
// 0x8265F660). In the network match, while the main update makes it itself (g_fe_inline), the
// FE thread's call is skipped (with a short wait, so it does not spin idly); the two never
// make one at the same time.
REX_EXTERN(__imp__sub_8265E810);
REX_HOOK_RAW(sub_8265E810) {
  if (!g_own_polls.load(std::memory_order_relaxed) || !TheNet().enabled) {
    __imp__sub_8265E810(ctx, base);
    return;
  }
  if (static_cast<uint32_t>(ctx.lr) == 0x8265F664) {  // the FE thread's own
    if (!g_fe_inline.load(std::memory_order_relaxed)) {
      std::unique_lock lock(g_fe_mutex);
      // (The main update may have taken it over while this one waited.)
      if (!g_fe_inline.load(std::memory_order_relaxed)) {
        __imp__sub_8265E810(ctx, base);
        return;
      }
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(3));
    return;
  }
  // From the main update. If the FE thread is still inside its last one (it can wait there
  // for the main loop), this one is skipped rather than waited for.
  std::unique_lock lock(g_fe_mutex, std::chrono::milliseconds(100));
  if (!lock.owns_lock()) {
    static std::atomic<uint32_t> logs{0};
    if (logs.fetch_add(1) < 50) {
      REXLOG_INFO("FWCTEST aggiornamento FE in linea saltato all'aggiornamento {}: il thread FE e' ancora nel suo",
                  g_frame.load());
    }
    return;
  }
  __imp__sub_8265E810(ctx, base);
}

REX_HOOK_RAW(sub_82658E48) {
  const bool input_thread = static_cast<uint32_t>(ctx.lr) == 0x8265AD00;
  __imp__sub_82658E48(ctx, base);
  if (input_thread && g_own_polls.load(std::memory_order_relaxed)) ctx.r3.u64 = 0;
}

// A draw from the generator, sub_82E7AC20(generator): those of the network match are logged
// (last 400 messages) for DumpDraws.
REX_EXTERN(__imp__sub_82E7AC20);
REX_HOOK_RAW(sub_82E7AC20) {
  // In the menus of a lobby session (outside the network match) every generator of this
  // class, at the first draw after each "Notify..." announcement from the screens, restarts
  // from a seed that depends only on the session seed, the match, the announcement number
  // and the generator. Without this: those seeded with the clock at startup (before the
  // lobby) stay different on the two machines until the first network match, and the new
  // tournament created from the mirrored menus is born different (in the saves: per-team
  // statistics with 5, 6 or 7 picked at random, different on the two; tested on 14/12/2026).
  if (g_lobby.load(std::memory_order_relaxed) && g_link.load(std::memory_order_relaxed) == 3 &&
      !g_own_polls.load(std::memory_order_relaxed)) {
    static std::mutex mutex;
    static std::map<uint32_t, uint64_t> seen;  // generator -> the point at which it was reseeded
    static uint32_t logs = 0;
    const uint32_t generator = ctx.r3.u32;
    const uint64_t point = (static_cast<uint64_t>(g_match_index.load()) << 32 | g_fe_count.load()) + 1;
    bool reseed = false;
    {
      std::lock_guard lock(mutex);
      uint64_t& at = seen[generator];
      reseed = at != point;
      at = point;
      if (reseed && ++logs <= 60) {
        REXLOG_INFO("FWCTEST generatore {:08X} riseminato nei menu al punto {} (chiamante {:08X})", generator,
                    static_cast<uint32_t>(point - 1), static_cast<uint32_t>(ctx.lr));
      }
    }
    if (reseed) {
      const auto saved = ctx;
      ctx.r4.u64 = (SessionSeed() * 2654435761u + static_cast<uint32_t>(point >> 32) * 0x7F4A7C15u +
                    static_cast<uint32_t>(point) * 0x27D4EB2Fu + generator * 0x9E3779B1u) & 0x7FFFFFFF;
      __imp__sub_82E7ABB0(ctx, base);
      ctx = saved;
    }
  }
  if (ctx.r3.u32 == g_rand.load(std::memory_order_relaxed) &&
      g_own_polls.load(std::memory_order_relaxed) && TheNet().enabled) {
    Draw draw{};
    draw.lr = static_cast<uint32_t>(ctx.lr);
    // The caller's caller: its return address is 8 bytes below the stack it had on entry, and
    // that stack is at the top of the current frame.
    const uint32_t entry_stack = Load(base, ctx.r1.u32);
    draw.caller = entry_stack > 0x1000 ? Load(base, entry_stack - 8) : 0;
    uint32_t frame = entry_stack;
    for (int depth = 0; depth < 4 && frame > 0x1000; ++depth) {
      const uint32_t previous = Load(base, frame);
      if (previous <= frame || previous - frame > 0x10000) break;
      draw.chain[depth] = Load(base, previous - 8);
      frame = previous;
    }
    const auto me = std::this_thread::get_id();
    std::lock_guard lock(g_draw_mutex);
    uint32_t index = 0;
    while (index < g_draw_threads.size() && g_draw_threads[index] != me) ++index;
    if (index == g_draw_threads.size()) g_draw_threads.push_back(me);
    draw.thread = index;
    g_draws[g_syncs.load(std::memory_order_relaxed)].push_back(draw);
    while (g_draws.size() > 400) g_draws.erase(g_draws.begin());
  }
  const uint32_t drawn_from = ctx.r3.u32, drawn_lr = static_cast<uint32_t>(ctx.lr);
  __imp__sub_82E7AC20(ctx, base);
  // In the menus after a lobby match: the first draws of each match, to see whether the
  // tournament (other matches of the matchday, injuries) draws the same numbers on both.
  if (g_lobby.load(std::memory_order_relaxed) && !g_own_polls.load(std::memory_order_relaxed)) {
    const uint32_t game = TheTape().game;
    if (game && g_seedings.load() > game) {
      static std::atomic<uint32_t> logs{0}, for_match{0};
      const uint32_t match = g_match_index.load();
      if (for_match.exchange(match) != match) logs.store(0);
      if (logs.fetch_add(1) < 400) {
        REXLOG_INFO("FWCTEST estrazione nei menu: generatore {:08X} da {:08X} -> {:08X}", drawn_from, drawn_lr,
                    ctx.r3.u32);
      }
    }
  }
}

// The rand() of the game's C library, sub_8319CFB0: the state is per thread, at +20 of the
// thread data (sub_8283E4F0). The game simulation does not use it, but after a whole match the
// tournament evolved differently on the two machines (one more player injured in training,
// a different standing) without the sub_82E7AC20 generators being involved (tested on
// 10/12/2026). In the menus after a lobby match: at the first use on each thread the state
// restarts from a number that depends only on the session seed and the match, and the first
// calls are logged to compare the two machines.
REX_EXTERN(__imp__sub_8319CFB0);
REX_EXTERN(__imp__sub_8283E4F0);
REX_HOOK_RAW(sub_8319CFB0) {
  const uint32_t lr = static_cast<uint32_t>(ctx.lr);
  // (Since 14/12/2026 it applies to the whole connected session outside the network match, not
  // only after the first match: a new tournament created from the mirrored menus was born
  // different on the two machines in what is not visible, and the simulated results diverged
  // from the second matchday. The session seed already reaches the guest with the greeting.)
  // (And it also applies INSIDE the network match: the game simulation does not use this
  // rand(), otherwise the ball fingerprints would already differ, but the tournament module
  // does: sub_82F12BA0, at every round, triggers its events with rand() % 20, and it is
  // during the match that it decides the results of the other matches of the matchday.)
  const bool menus = g_lobby.load(std::memory_order_relaxed) && g_link.load(std::memory_order_relaxed) == 3;
  const uint32_t match = g_match_index.load(std::memory_order_relaxed);
  if (!menus) {
    __imp__sub_8319CFB0(ctx, base);
    return;
  }
  // Resetting the thread state to a fixed number at first use (first version) made the
  // results of the other matches equal, but not the injuries in training: things tied to the
  // machine's timing also call rand() on the same thread, and they interleave with the
  // tournament differently. So here every call site has its own sequence: the key is who
  // calls rand() plus the two callers above (many go through a service function), the seed
  // depends on key, session seed and match. The thread's real state is not touched. The
  // tournament makes its calls in the same order on the two machines, so it receives the same
  // numbers whatever happens around it.
  uint32_t chain[2] = {0, 0};
  uint32_t frame = Load(base, ctx.r1.u32);
  for (int depth = 0; depth < 2 && frame > 0x1000; ++depth) {
    chain[depth] = Load(base, frame - 8);
    const uint32_t previous = Load(base, frame);
    if (previous <= frame || previous - frame > 0x10000) break;
    frame = previous;
  }
  struct Stream {
    uint32_t match = 0, step = 0, state = 0, calls = 0;
  };
  static std::mutex streams_mutex;
  static std::map<std::array<uint32_t, 3>, Stream> streams;
  static uint32_t logs = 0;
  std::lock_guard lock(streams_mutex);
  Stream& stream = streams[{lr, chain[0], chain[1]}];
  // The camera code (0x8297xxxx-0x8299xxxx) picks with rand() which of its presets to use:
  // the pause camera, the camera of a set piece. In the network match the two machines must
  // pick the same one: the view the gameplay camera starts from afterwards has to be the
  // same, because the sticks are relative to it (see the sub_82E74940 hook). These calls come
  // from another thread, several per second while such a camera is up, and not the same
  // number of times on the two machines: a sequence would drift apart. So in the network
  // match each of these call sites gets one number for the whole match (it depends on the
  // session, the match and the call site): the same framing every time, on both.
  const auto camera_code = [](uint32_t address) { return address >= 0x82970000u && address < 0x829A0000u; };
  if (InSyncedGame() && (camera_code(lr) || camera_code(chain[0]) || camera_code(chain[1]))) {
    const uint32_t state = (SessionSeed() * 2654435761u + 0x7F4A7C15u * match + lr * 0x9E3779B1u +
                            chain[0] * 0x85EBCA77u + chain[1] * 0xC2B2AE3Du) * 214013u + 2531011u;
    ctx.r3.u64 = (state >> 16) & 0x7FFF;
    static uint32_t camera_logs = 0;
    if (++camera_logs <= 12) {
      REXLOG_INFO("FWCTEST rand della telecamera: da {:08X} {:08X} {:08X} -> {:04X} (passo {})", lr, chain[0],
                  chain[1], ctx.r3.u32, g_syncs.load());
    }
    return;
  }
  // Every sequence also restarts at each "Notify..." announcement from the screens (same
  // number on the two machines at the same point): so what is decided right after a state
  // change does not depend on how much that call site had already drawn before.
  const uint32_t step = g_fe_count.load(std::memory_order_relaxed);
  if (stream.match == match + 1 && stream.step != step) {
    stream.step = step;
    stream.state = SessionSeed() * 2654435761u + 0x7F4A7C15u * match + step * 0x27D4EB2Fu + lr * 0x9E3779B1u +
                   chain[0] * 0x85EBCA77u + chain[1] * 0xC2B2AE3Du;
  }
  if (stream.match != match + 1) {  // (+1: before the first match the number is zero)
    // The summary of the previous match for this key: how many calls and the last state. If
    // the two machines have the same summaries, from here they got the same numbers.
    static uint32_t sums = 0;
    if (stream.calls && ++sums <= 3000) {
      REXLOG_INFO("FWCTEST rand riepilogo partita {} chiave {:08X} {:08X} {:08X} chiamate {} stato {:08X}",
                  stream.match - 1, lr, chain[0], chain[1], stream.calls, stream.state);
    }
    stream.match = match + 1;
    stream.step = step;
    stream.calls = 0;
    stream.state = SessionSeed() * 2654435761u + 0x7F4A7C15u * match + step * 0x27D4EB2Fu + lr * 0x9E3779B1u +
                   chain[0] * 0x85EBCA77u + chain[1] * 0xC2B2AE3Du;
  }
  stream.state = stream.state * 214013u + 2531011u;
  ctx.r3.u64 = (stream.state >> 16) & 0x7FFF;
  if (++stream.calls <= 4 && ++logs <= 600) {
    REXLOG_INFO("FWCTEST rand nei menu: da {:08X} {:08X} {:08X} chiamata {} -> {:04X}", lr, chain[0], chain[1],
                stream.calls, ctx.r3.u32);
  }
}

// The game engine's Mersenne Twister: sub_8267FE18(mt, seed) seeds it (sub_8267EF50: with
// seed -1 it uses the clock), sub_8267EFA8(mt) draws. It is seeded with the clock by
// sub_82F1CAE0, in the tournament module (which then draws from sub_82F1CB30, sub_82F1F100 and
// sub_82F1F140), and by sub_828B9C90: on two machines they start different, and that is where
// the results of the other tournament matches come from (found on 14/12/2026 with
// findrand.py: neither the sub_82E7AC20 generators nor rand() explained different standings
// given identical screens). In a lobby session: a "clock" seeding takes a seed that depends
// only on the session seed and on who seeds; a generator seeded with the clock BEFORE the
// session is reseeded the same way at its first draw once the session is connected. For each
// pair (who seeded, who draws) the draws are counted and a fingerprint is kept: at every
// side-selection screen the summary goes into the log, to be compared between the two
// machines.
REX_EXTERN(__imp__sub_8267FE18);
REX_EXTERN(__imp__sub_8267EFA8);
struct Twister {
  uint32_t lr = 0;       // who seeded it
  bool timed = false;    // with the clock
  bool settled = false;  // already seeded (or reseeded) with the session seed
};
struct TwisterUse {
  uint64_t draws = 0;
  uint32_t print = 0;
};
std::mutex g_twisters_mutex;
std::map<uint32_t, Twister> g_twisters;                          // by address
std::map<std::pair<uint32_t, uint32_t>, TwisterUse> g_twister_uses;  // (who seeded, who draws)
uint32_t TwisterSeed(uint32_t lr, uint32_t ordinal) {
  return (SessionSeed() * 2654435761u + lr * 0x9E3779B1u + ordinal * 0x85EBCA77u) | 1;
}
void DumpTwisters(uint32_t match) {
  std::lock_guard lock(g_twisters_mutex);
  uint32_t lines = 0;
  for (const auto& [key, use] : g_twister_uses) {
    if (++lines > 60) break;
    REXLOG_INFO("FWCTEST mt riepilogo partita {} seminato da {:08X} estrae {:08X} estrazioni {} impronta {:08X}", match,
                key.first, key.second, use.draws, use.print);
  }
}
REX_HOOK_RAW(sub_8267FE18) {
  const uint32_t mt = ctx.r3.u32, lr = static_cast<uint32_t>(ctx.lr), given = ctx.r4.u32;
  const bool timed = given == 0xFFFFFFFF;
  // (With the session CONNECTED: the host already has its seed from when it creates the lobby,
  // but the guest does not; a seeding done before the connection is fixed up at the first
  // draw, the same on both.)
  const bool session = g_lobby.load() && g_link.load() == 3 && HaveSeed();
  {
    std::lock_guard lock(g_twisters_mutex);
    static std::map<uint32_t, uint32_t> ordinal;
    if (timed && session) ctx.r4.u64 = TwisterSeed(lr, ordinal[lr]++);
    g_twisters[mt] = Twister{lr, timed, session};
    static uint32_t logs = 0;
    if (++logs <= 300) {
      REXLOG_INFO("FWCTEST mt: semina {:08X} da {:08X} con {:08X}{}", mt, lr, given,
                  timed ? (session ? " (orologio -> seme della sessione)" : " (orologio)") : "");
    }
  }
  __imp__sub_8267FE18(ctx, base);
}
REX_HOOK_RAW(sub_8267EFA8) {
  const uint32_t mt = ctx.r3.u32, lr = static_cast<uint32_t>(ctx.lr);
  uint32_t seeded_by = 0, reseed = 0;
  if (g_lobby.load(std::memory_order_relaxed) && g_link.load(std::memory_order_relaxed) == 3) {
    std::lock_guard lock(g_twisters_mutex);
    const auto found = g_twisters.find(mt);
    if (found != g_twisters.end()) {
      seeded_by = found->second.lr;
      if (found->second.timed && !found->second.settled) {
        found->second.settled = true;
        reseed = TwisterSeed(seeded_by, 0x4D54);
      }
    }
  }
  if (reseed) {
    const auto saved = ctx;
    ctx.r3.u64 = mt;
    ctx.r4.u64 = reseed;
    __imp__sub_8267FE18(ctx, base);
    ctx = saved;
    REXLOG_INFO("FWCTEST mt: {:08X} (seminato con l'orologio da {:08X}) riseminato per la sessione alla prima estrazione",
                mt, seeded_by);
  }
  __imp__sub_8267EFA8(ctx, base);
  if (seeded_by) {
    std::lock_guard lock(g_twisters_mutex);
    TwisterUse& use = g_twister_uses[{seeded_by, lr}];
    ++use.draws;
    use.print = use.print * 31 + ctx.r3.u32;
  }
}

// The random generator of the script machine (the one that runs the screen and tournament
// logic): a Mersenne Twister with the state at 0x83A5D4F8 and the index at 0x83930278, never
// seeded (it starts from 4357 at every launch), from which sub_82F5B190 draws (called by
// sub_82F5E928 and sub_82F62430). Each machine consumes a different amount of it, so the
// scripts of the two receive different numbers. Here, to understand who uses it: how many
// draws per second, and after which native function (the last one called by the script
// before drawing).
REX_EXTERN(__imp__sub_82F5B190);
REX_HOOK_RAW(sub_82F5B190) {
  // With the session connected, at the first draw after each "Notify..." announcement from
  // the screens the state restarts from a seed that depends only on the session seed, the
  // match and the announcement number: as the game does for its default seed (first value the
  // seed, then each one the previous times 69069), and with the index at zero the next draw
  // regenerates.
  if (g_lobby.load(std::memory_order_relaxed) && g_link.load(std::memory_order_relaxed) == 3) {
    static uint64_t was = ~0ull;
    const uint64_t now_at = static_cast<uint64_t>(g_match_index.load()) << 32 | g_fe_count.load();
    if (now_at != was) {
      was = now_at;
      uint32_t value = (SessionSeed() * 2654435761u + static_cast<uint32_t>(now_at >> 32) * 0x7F4A7C15u +
                        static_cast<uint32_t>(now_at) * 0x27D4EB2Fu) | 1;
      for (uint32_t i = 0; i < 624; ++i) {
        REX_STORE_U32(0x83A5D4F8 + 4 * i, value);
        value *= 69069u;
      }
      REX_STORE_U32(0x83930278, 0);
    }
  }
  __imp__sub_82F5B190(ctx, base);
  static std::mutex mutex;
  static std::map<uint32_t, uint32_t> after;  // last native -> draws in this second
  static int64_t second = 0;
  static uint32_t lines = 0;
  const int64_t now = MpNowMs() / 1000;
  const uint32_t native = g_last_native_seen.load(std::memory_order_relaxed);
  std::string line;
  uint32_t total = 0;
  {
    std::lock_guard lock(mutex);
    if (now != second && !after.empty()) {
      for (const auto& [function, count] : after) {
        total += count;
        std::string name = "?";
        {
          std::lock_guard natives(g_natives_mutex);
          const auto found = g_natives.find(function);
          if (found != g_natives.end() && !found->second.name.empty()) name = found->second.name;
        }
        if (line.size() < 150) line += fmt::format(" {} {}", name, count);
      }
      after.clear();
    }
    second = now;
    ++after[native];
  }
  if (total && ++lines <= 3000) REXLOG_INFO("FWCTEST script random: {} estrazioni in un secondo, dopo:{}", total, line);
}

// A contribution to the game's sync checksum, sub_82A67290(data, length): those of the
// network match are logged (last 400 steps) for DumpSums, with the resulting sum.
REX_EXTERN(__imp__sub_82A67290);
REX_HOOK_RAW(sub_82A67290) {
  const bool noted = g_own_polls.load(std::memory_order_relaxed) && TheNet().enabled;
  Sum sum{};
  if (noted) {
    sum.lr = static_cast<uint32_t>(ctx.lr);
    sum.length = ctx.r4.u32;
    sum.data = sum.length >= 4 ? Load(base, ctx.r3.u32) : base[ctx.r3.u32];
  }
  __imp__sub_82A67290(ctx, base);
  if (noted) {
    sum.after = ctx.r3.u32 & 0xFFFF;
    std::lock_guard lock(g_draw_mutex);
    g_sums[g_syncs.load(std::memory_order_relaxed)].push_back(sum);
    while (g_sums.size() > 700) g_sums.erase(g_sums.begin());
    // The seven calls of sub_82A67318, in the order it makes them (the eighth repeats x).
    static constexpr uint32_t kRecord[7] = {0x82A67438, 0x82A67444, 0x82A67450, 0x82A6745C,
                                            0x82A67468, 0x82A67474, 0x82A67480};
    for (int i = 0; i < 7; ++i) {
      if (sum.lr == kRecord[i]) g_ball.v[i] = sum.data;
    }
  }
}

// Reading of an integer option: sub_82664D90(config, name, default, r6).
REX_HOOK_RAW(sub_82664D90) {
  const bool forced = HaveSeed();
  const char* key = reinterpret_cast<const char*>(base + ctx.r4.u32);
  const bool is_seed = std::strcmp(key, "AI_RANDOMSEED") == 0;
  // The in-match scenes (lineups, substitutions, replays) last as long as their loads, which
  // are not the same on two machines: in the tape and network match they are switched off
  // with the game's own option, the same one that online sets with ONLINE/NO_NIS.
  const bool is_nis = std::strcmp(key, "DISABLE_NIS_PLAYBACK") == 0;
  // The same for the cameras that cut in on their own (the "choreographies" at a whistle or a
  // card, the "continuous play" camera): the title picks among them at random, not the same
  // on two machines, and the gameplay camera then starts again from wherever they looked.
  // The sticks are relative to the camera's view, so it has to be the same on both (see the
  // sub_82E74940 hook): in the network match they stay off.
  const bool is_scene_camera = std::strcmp(key, "ENABLE_CHOREOGRAPHIES_CAMERA") == 0 ||
                               std::strcmp(key, "CONTINUOUS_PLAY_CAMERA_ENABLED") == 0;
  const uint32_t fallback = ctx.r5.u32;
  __imp__sub_82664D90(ctx, base);
  if (is_nis && InSyncedGame()) {
    static std::atomic<uint32_t> times{0};
    if (times.fetch_add(1) == 0) REXLOG_INFO("FWCTEST scene in partita spente (era {})", ctx.r3.u32);
    ctx.r3.u64 = 1;
  }
  if (is_scene_camera && InSyncedGame()) {
    static std::atomic<uint32_t> times{0};
    if (times.fetch_add(1) < 2) REXLOG_INFO("FWCTEST telecamere di scena spente: {} (era {})", key, ctx.r3.u32);
    ctx.r3.u64 = 0;
  }
  // FWC_OPTIONS=1: logs every option read from the last seeding before the tape and network
  // match onward (once per name and value), to find those that change between two instances
  // prepared differently (for example the choice of sides).
  static const bool log_options = std::getenv("FWC_OPTIONS") != nullptr;
  if (log_options && TheTape().game && g_seedings.load() + 1 >= TheTape().game) {
    static std::mutex seen_mutex;
    static std::set<std::string> seen;
    const std::string entry = std::string(key) + "=" + std::to_string(ctx.r3.u32);
    std::lock_guard lock(seen_mutex);
    if (seen.size() < 3000 && seen.insert(entry).second) {
      REXLOG_INFO("FWCTEST opzione {} (predefinito {})", entry, fallback);
    }
  }
  if (is_seed) {
    const uint32_t read = ctx.r3.u32;
    if (forced) ctx.r3.u64 = SessionSeed();
    REXLOG_INFO("FWCTEST seme: predefinito {:08X}, letto {:08X}, usato {:08X}", fallback, read,
                ctx.r3.u32);
  }
}

// Seeding of a generator: sub_82E7ABB0(generator, seed).
REX_HOOK_RAW(sub_82E7ABB0) {
  const uint32_t rand = ctx.r3.u32;
  const bool sim = REX_LOAD_U32(rand) == kFifaSimRandVtable;
  // The game has other generators besides the simulation one, and it seeds them with the
  // clock (the one of sub_82A5D1C8 from a copy of the seed made before the hook changes it)
  // or with numbers taken during the menus: different values on each machine. With FWC_SEED
  // each one's seed depends only on who seeds it, and at the start of the tape and network
  // match those still alive are reseeded, because in the menus each machine consumed them in
  // its own way. With FWC_DB_SEND the guest, before seeding the network match, waits for the
  // host's block: the seed arrives with the block, and it is already needed here.
  static const bool db_send_env = std::getenv("FWC_DB_SEND") != nullptr;
  const bool db_send = db_send_env || g_lobby.load(std::memory_order_relaxed);
  const bool the_match = sim && g_seedings.load() + 1 == TheTape().game;
  if (the_match && db_send) {
    Net& net = TheNet();
    if (net.enabled && net.me != 0) {
      std::unique_lock lock(net.mutex);
      const bool ok = net.arrived.wait_for(lock, std::chrono::seconds(120), [&] { return net.blob_ready; });
      if (!ok) REXLOG_INFO("FWCTEST blocco di chi ospita non arrivato: resta il mio");
    }
  }
  const bool forced = HaveSeed();
  static std::mutex others_mutex;
  struct Other {
    uint32_t vtable, lr;
  };
  static std::map<uint32_t, Other> others;  // generator -> the vtable it had and who seeded it
  const uint32_t fixed = SessionSeed();
  if (forced && !sim) {
    ctx.r4.u64 = (fixed * 2654435761u + static_cast<uint32_t>(ctx.lr)) & 0x7FFFFFFF;
    std::lock_guard lock(others_mutex);
    others[rand] = Other{REX_LOAD_U32(rand), static_cast<uint32_t>(ctx.lr)};
  }
  // The simulation seed in the tape and network match is the session's even if the game had
  // read it before the host's one arrived.
  if (forced && sim && g_seedings.load() + 1 == TheTape().game) ctx.r4.u64 = fixed;
  const uint32_t seed = ctx.r4.u32;
  __imp__sub_82E7ABB0(ctx, base);
  if (forced && sim && g_seedings.load() + 1 == TheTape().game) {
    std::lock_guard lock(others_mutex);
    uint32_t reseeded = 0;
    // The new seed depends on who had seeded the generator and on its ordinal among those
    // seeded from the same point, not on the address: that can change from one machine to
    // the other (whoever reaches the match through another path in the menus).
    std::map<uint32_t, uint32_t> ordinal;
    for (const auto& [other, info] : others) {
      if (REX_LOAD_U32(other) != info.vtable) continue;  // it is gone
      ctx.r3.u64 = other;
      ctx.r4.u64 = (fixed * 2654435761u + info.lr + 0x9E37 * ordinal[info.lr]++) & 0x7FFFFFFF;
      __imp__sub_82E7ABB0(ctx, base);
      ++reseeded;
    }
    ctx.r3.u64 = rand;
    REXLOG_INFO("FWCTEST altri generatori riseminati: {} su {}", reseeded, others.size());
  }
  // With the lobby the same is redone at the first match set up after the network one (the
  // return to the tournament). During a long match the other generators are consumed
  // differently on the two machines (audio, crowd), and the tournament uses them right after
  // for the other matches of the matchday and for training injuries: on 10/12/2026, after a
  // whole match, the host had one more injured player and the group standings were different,
  // and from there the menus no longer matched. The seed changes at every match of the
  // session.
  if (forced && sim && g_lobby.load() && TheTape().game && g_seedings.load() == TheTape().game) {
    std::lock_guard lock(others_mutex);
    uint32_t reseeded = 0;
    const uint32_t salt = 0x51ED27u * g_match_index.load();
    std::map<uint32_t, uint32_t> ordinal;
    for (const auto& [other, info] : others) {
      if (REX_LOAD_U32(other) != info.vtable) continue;
      ctx.r3.u64 = other;
      ctx.r4.u64 = (fixed * 2654435761u + salt + info.lr + 0x9E37 * ordinal[info.lr]++) & 0x7FFFFFFF;
      __imp__sub_82E7ABB0(ctx, base);
      ++reseeded;
    }
    ctx.r3.u64 = rand;
    REXLOG_INFO("FWCTEST altri generatori riseminati dopo la partita: {} su {} (seme di sessione {:08X})", reseeded,
                others.size(), fixed);
  }
  if (sim) {
    g_rand.store(rand);
    g_left_match.store(false);
    g_flow_seen.store(false);
    g_syncs.store(0);  // the sync messages restart with the match
    g_seedings.fetch_add(1);
    g_db_epoch.fetch_add(1);  // a tournament state that arrived before this point is stale (DbTick)
    TheNet();          // the connection opens at the first match, the one from the menus
  }
  REXLOG_INFO("FWCTEST semina {} n={} gen {:08X} seme {:08X} chiamante {:08X}", sim ? "sim" : "altro",
              g_seedings.load(), rand, seed, static_cast<uint32_t>(ctx.lr));
  // A match set up while the hooks are flushing the command queue: it is the command that
  // tears down the current match (exit, forfeit). Where it comes from, so it can be deferred.
  if (sim && t_flushing) {
    std::string chain;
    char text[16];
    uint32_t stack = ctx.r1.u32;
    for (int depth = 0; depth < 40; ++depth) {
      const uint32_t previous = Load(base, stack);
      if (previous <= stack || previous - stack > 0x10000) break;
      std::snprintf(text, sizeof(text), " %08X", Load(base, previous - 8));
      chain += text;
      stack = previous;
    }
    REXLOG_INFO("FWCTEST partita allestita dentro lo svuotamento della coda:{}", chain);
  }
  // Called from sub_82A4F560: r31 is the match, at +3728 there is its "Game DataBase"
  // (0x26360 bytes, with the seed at +27060). FWC_DB_DUMP=<prefix> saves it for every match.
  if (sim && static_cast<uint32_t>(ctx.lr) == 0x82A4F74C) {
    constexpr uint32_t kSize = 0x26360;
    const uint32_t db = REX_LOAD_U32(ctx.r31.u32 + 3728);
    // Between two instances with the same match the block differs in 8 bytes, all in the
    // structure at +26896: three random numbers (+0, +4, +8), the seed taken from the clock
    // (+164) and a byte (+227) that depends on the instance. With FWC_SEED, in the tape and
    // network match, they are made equal: in a real version the host would send them.
    if (forced && g_seedings.load() == TheTape().game) {
      const uint32_t init = db + 26896;
      REXLOG_INFO("FWCTEST blocco: erano {:08X} {:08X} {:08X} seme {:08X} byte {}", Load(base, init),
                  Load(base, init + 4), Load(base, init + 8), Load(base, init + 164), base[init + 227]);
      const uint32_t words[3] = {fixed & 0xFF, (fixed >> 8) & 0xFF, (fixed * 7) & 0xFF};
      for (int i = 0; i < 3; ++i) {
        const uint32_t be = __builtin_bswap32(words[i]);
        std::memcpy(base + init + 4 * i, &be, 4);
      }
      const uint32_t seed_be = __builtin_bswap32(fixed);
      std::memcpy(base + init + 164, &seed_be, 4);
      base[init + 227] = 0;
    }
    // With FWC_DB_SEND, in the network match: the host sends its block here, complete and
    // already uniformed, with the seed; the guest puts it in place of its own. (At 0x82A4F6A0,
    // where this used to be done, the game has not filled it yet.)
    if (db_send && g_seedings.load() == TheTape().game) {
      Net& net = TheNet();
      if (net.enabled) {
        std::unique_lock lock(net.mutex);
        if (net.me == 0) {
          Wire wire{};
          wire.kind = 4;
          wire.key = kSize;
          wire.result = HaveSeed() ? 1 : 0;
          wire.hash = SessionSeed();
          Send(net, wire);
          const int fd = net.fd.load();
          for (size_t sent = 0; fd >= 0 && sent < kSize;) {
            const ssize_t n = ::send(fd, base + db + sent, kSize - sent, MSG_NOSIGNAL);
            if (n <= 0) break;
            sent += static_cast<size_t>(n);
          }
          REXLOG_INFO("FWCTEST blocco mandato all'ospite");
        } else if (net.blob_ready && net.blob.size() == kSize) {
          uint32_t different = 0;
          for (uint32_t i = 0; i < kSize; ++i) different += base[db + i] != static_cast<uint8_t>(net.blob[i]);
          std::memcpy(base + db, net.blob.data(), kSize);
          net.blob_ready = false;
          REXLOG_INFO("FWCTEST blocco di chi ospita messo al posto del mio: {} byte diversi", different);
        }
      }
    }
    uint64_t hash = 1469598103934665603ull;
    for (uint32_t i = 0; i < kSize; ++i) hash = (hash ^ base[db + i]) * 1099511628211ull;
    REXLOG_INFO("FWCTEST partita n={} blocco {:08X} impronta {:016X}", g_seedings.load(), db, hash);
    if (const char* prefix = std::getenv("FWC_DB_DUMP")) {
      const std::string path = std::string(prefix) + "-" + std::to_string(g_seedings.load()) + ".bin";
      if (std::FILE* f = std::fopen(path.c_str(), "wb")) {
        std::fwrite(base + db, 1, kSize, f);
        std::fclose(f);
      }
    }
  }
}
