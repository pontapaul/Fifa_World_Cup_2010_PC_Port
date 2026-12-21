// Local multiplayer lobby: the on-screen panel from which one hosts a match or joins the
// one of another machine on the network. It belongs to the experimental local multiplayer
// (see mp_test.cpp and section 5 of linux/README.md).
//
//  - On the title screen ("Press Start") "Y  LOCAL MULTIPLAYER" appears at the bottom left.
//    It opens only there: the game reads settings and saves right after START, and the guest
//    must already have received the host's.
//  - HOST: lobby name (letters are chosen with up and down), optional four-digit password,
//    CREATE THE LOBBY. Then the game goes on as usual and a small window with the lobby
//    status stays at the top right.
//  - JOIN: the list of lobbies found on the network (a UDP broadcast query, which the host
//    answers), plus an address typed by hand for networks that block broadcast.
//  - With the panel open the buttons are its own: the game sees the pad at rest.
//
// The actual exchange (connection, profile, menus, sides, match) is in mp_test.cpp.

#include <rex/logging.h>
#include <rex/runtime.h>
#include <rex/system/kernel_state.h>
#include <rex/system/xam/content_manager.h>
#include <rex/ui/guide_font.h>
#include <rex/ui/imgui_dialog.h>
#include <rex/ui/imgui_drawer.h>
#include <rex/ui/windowed_app_context.h>

#include <imgui.h>

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

// mp_test.cpp
bool MpSessionHost(const char* name, const char* password, int port);
bool MpSessionJoin(const char* address, int port, const char* name, const char* password);
int MpSessionLink();
int MpSessionPhase();
bool MpSessionAligning();  // the guest's tournament is not yet the host's
bool MpSessionActive();
bool MpSessionCancel();
bool MpSessionGuest();
void MpSessionPeer(char* out17);

namespace rex::kernel::xam {
uint32_t XGetLanguage_entry();
}

std::string MpLobbyDataRoot() {
  auto* state = REX_KERNEL_STATE();
  const rex::Runtime* runtime = state ? state->emulator() : nullptr;
  if (!runtime) return {};
  std::error_code ec;
  return std::filesystem::absolute(runtime->user_data_root(), ec).string();
}

void MpLobbyUseDataRoot(const std::string& dir) {
  auto* state = REX_KERNEL_STATE();
  if (state && state->content_manager()) state->content_manager()->set_root_path(dir);
}

namespace {

constexpr int kPort = 47810;  // TCP for the exchange, UDP for lobby discovery
constexpr size_t kNameCells = 12;
constexpr char kNameSet[] = " ABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-";
constexpr char kDigits[] = "0123456789";

// Discovery: the searcher sends kQuery, the host answers with an Answer.
constexpr char kQuery[8] = {'F', 'W', 'C', '1', '0', '?', 1, 0};
struct Answer {
  char magic[8] = {'F', 'W', 'C', '1', '0', '!', 1, 0};
  uint8_t locked = 0;
  char name[17] = {};
};

enum Button : uint16_t {
  kUp = 0x0001,
  kDown = 0x0002,
  kLeft = 0x0004,
  kRight = 0x0008,
  kStart = 0x0010,
  kA = 0x1000,
  kB = 0x2000,
  kX = 0x4000,
  kY = 0x8000,
};

enum class Screen { kClosed, kMain, kHost, kJoin, kPassword, kConnecting, kMessage };

struct Found {
  std::string address, name;
  bool locked = false;
  int64_t seen_ms = 0;
};

struct Lobby {
  std::mutex mutex;
  Screen screen = Screen::kClosed;
  Screen back = Screen::kJoin;  // where a message returns to
  bool title = false;           // the game is on the "Press Start" screen
  int64_t locked_until_ms = 0;  // START or A just went to the game: do not open
  bool swallow = false;         // panel just closed: mute until the buttons are released
  int row = 0;
  bool editing = false;
  int cursor = 0;
  char name[kNameCells + 1] = "            ";
  std::string password;       // of the lobby I host: empty or four digits
  std::string join_password;  // the one I type to join
  int octets[4] = {192, 168, 1, 1};
  bool manual = false;        // the hand-typed address has been confirmed at least once
  std::vector<Found> found;
  Found target;
  std::string message;
  uint16_t previous = 0, held = 0;
  int64_t held_since_ms = 0, repeated_ms = 0, b_since_ms = 0, lost_since_ms = 0;
  bool loaded = false, hosting = false, joined = false;
  std::atomic<bool> scanning{false};
};

Lobby g_lobby_ui;

int64_t NowMs() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

const char* T(const char* italian, const char* english) {
  return rex::kernel::xam::XGetLanguage_entry() == 6 ? italian : english;
}

std::string Trimmed(const char* cells) {
  std::string text(cells);
  while (!text.empty() && text.back() == ' ') text.pop_back();
  const size_t first = text.find_first_not_of(' ');
  return first == std::string::npos ? std::string() : text.substr(first);
}

void SetName(Lobby& lobby, const std::string& text) {
  std::memset(lobby.name, ' ', kNameCells);
  lobby.name[kNameCells] = 0;
  size_t cell = 0;
  for (char c : text) {
    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    if (cell < kNameCells && std::strchr(kNameSet, c) && c) lobby.name[cell++] = c;
  }
}

std::string Address(const Lobby& lobby) {
  char text[32];
  std::snprintf(text, sizeof(text), "%d.%d.%d.%d", lobby.octets[0], lobby.octets[1], lobby.octets[2],
                lobby.octets[3]);
  return text;
}

// The lobby settings (name, last hand-typed address) live in lobby.cfg in this machine's real
// user data.
std::string ConfigPath() {
  static const std::string path = [] {
    const std::string root = MpLobbyDataRoot();
    return root.empty() ? std::string() : root + "/lobby.cfg";
  }();
  return path;
}

void LoadConfig(Lobby& lobby) {
  if (lobby.loaded) return;
  lobby.loaded = true;
  // Name: the machine's. Address: this machine's network, last number 1.
  char host[64] = {};
  ::gethostname(host, sizeof(host) - 1);
  SetName(lobby, host);
  if (Trimmed(lobby.name).empty()) SetName(lobby, "FWC10");
  ifaddrs* list = nullptr;
  if (::getifaddrs(&list) == 0) {
    for (ifaddrs* it = list; it; it = it->ifa_next) {
      if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET || (it->ifa_flags & IFF_LOOPBACK)) continue;
      const uint32_t ip = ntohl(reinterpret_cast<sockaddr_in*>(it->ifa_addr)->sin_addr.s_addr);
      lobby.octets[0] = ip >> 24;
      lobby.octets[1] = (ip >> 16) & 0xFF;
      lobby.octets[2] = (ip >> 8) & 0xFF;
      lobby.octets[3] = 1;
      break;
    }
    ::freeifaddrs(list);
  }
  std::ifstream in(ConfigPath());
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("name=", 0) == 0) {
      SetName(lobby, line.substr(5));
    } else if (line.rfind("address=", 0) == 0) {
      int o[4];
      if (std::sscanf(line.c_str() + 8, "%d.%d.%d.%d", &o[0], &o[1], &o[2], &o[3]) == 4) {
        for (int i = 0; i < 4; ++i) lobby.octets[i] = std::clamp(o[i], 0, 255);
        lobby.manual = true;
      }
    }
  }
}

void SaveConfig(const Lobby& lobby) {
  if (ConfigPath().empty()) return;
  std::ofstream out(ConfigPath(), std::ios::trunc);
  out << "name=" << Trimmed(lobby.name) << "\n";
  if (lobby.manual) out << "address=" << Address(lobby) << "\n";
}

// The host: answers the queries of whoever is looking for a lobby.
std::atomic<uint32_t> g_responder{0};
void Responder(std::string name, bool locked) {
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(kPort);
  if (::bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) != 0) {
    REXLOG_INFO("FWCTEST lobby: non riesco a rispondere alle ricerche (porta UDP {} occupata)", kPort);
    ::close(fd);
    return;
  }
  Answer answer;
  answer.locked = locked ? 1 : 0;
  std::strncpy(answer.name, name.c_str(), 16);
  // As long as the session is the one it was started for (a lobby closed and reopened has
  // another).
  const uint32_t mine = g_responder.load();
  while (g_responder.load() == mine) {
    pollfd wait{fd, POLLIN, 0};
    if (::poll(&wait, 1, 300) <= 0) continue;
    char query[64];
    sockaddr_in from{};
    socklen_t length = sizeof(from);
    const ssize_t n = ::recvfrom(fd, query, sizeof(query), 0, reinterpret_cast<sockaddr*>(&from), &length);
    if (n < 0) break;
    if (n < static_cast<ssize_t>(sizeof(kQuery)) || std::memcmp(query, kQuery, sizeof(kQuery)) != 0) continue;
    // Once the guest is already in the lobby it is no longer shown.
    if (MpSessionLink() == 3) continue;
    ::sendto(fd, &answer, sizeof(answer), 0, reinterpret_cast<sockaddr*>(&from), length);
  }
  ::close(fd);
}

// The searcher: one query per second by broadcast, to this very machine (for tests with two
// copies of the game), to the hand-typed address and to those in FWC_LOBBY_HOSTS (separated
// by commas); the answers make up the list, and whoever has not answered for four seconds
// drops out of it.
void Scanner() {
  Lobby& lobby = g_lobby_ui;
  const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
  const int one = 1;
  ::setsockopt(fd, SOL_SOCKET, SO_BROADCAST, &one, sizeof(one));
  while (lobby.scanning.load()) {
    std::vector<uint32_t> targets = {INADDR_BROADCAST, INADDR_LOOPBACK};
    ifaddrs* list = nullptr;
    if (::getifaddrs(&list) == 0) {
      for (ifaddrs* it = list; it; it = it->ifa_next) {
        if (it->ifa_addr && it->ifa_addr->sa_family == AF_INET && (it->ifa_flags & IFF_BROADCAST) &&
            it->ifa_broadaddr) {
          targets.push_back(ntohl(reinterpret_cast<sockaddr_in*>(it->ifa_broadaddr)->sin_addr.s_addr));
        }
      }
      ::freeifaddrs(list);
    }
    std::string extra;
    if (const char* hosts = std::getenv("FWC_LOBBY_HOSTS")) extra = hosts;
    {
      std::lock_guard lock(lobby.mutex);
      if (lobby.manual) extra += (extra.empty() ? "" : ",") + Address(lobby);
    }
    std::stringstream stream(extra);
    for (std::string item; std::getline(stream, item, ',');) {
      in_addr parsed{};
      if (::inet_pton(AF_INET, item.c_str(), &parsed) == 1) targets.push_back(ntohl(parsed.s_addr));
    }
    for (uint32_t target : targets) {
      sockaddr_in to{};
      to.sin_family = AF_INET;
      to.sin_addr.s_addr = htonl(target);
      to.sin_port = htons(kPort);
      ::sendto(fd, kQuery, sizeof(kQuery), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
    }
    const int64_t until = NowMs() + 1000;
    while (NowMs() < until && lobby.scanning.load()) {
      pollfd wait{fd, POLLIN, 0};
      if (::poll(&wait, 1, 100) <= 0) continue;
      Answer answer;
      sockaddr_in from{};
      socklen_t length = sizeof(from);
      const ssize_t n = ::recvfrom(fd, &answer, sizeof(answer), 0, reinterpret_cast<sockaddr*>(&from), &length);
      const Answer expected;
      if (n < static_cast<ssize_t>(sizeof(answer)) ||
          std::memcmp(answer.magic, expected.magic, sizeof(answer.magic)) != 0) {
        continue;
      }
      answer.name[16] = 0;
      char text[32] = {};
      ::inet_ntop(AF_INET, &from.sin_addr, text, sizeof(text));
      std::lock_guard lock(lobby.mutex);
      // A lobby on this very machine answers twice (from 127.0.0.1 and from its network
      // address): the network one counts.
      const bool loopback = std::strcmp(text, "127.0.0.1") == 0;
      const auto same_name = [&](const Found& f) { return f.name == answer.name && f.address != text; };
      if (loopback && std::any_of(lobby.found.begin(), lobby.found.end(), same_name)) continue;
      if (!loopback) {
        lobby.found.erase(std::remove_if(lobby.found.begin(), lobby.found.end(),
                                         [&](const Found& f) {
                                           return f.address == "127.0.0.1" && f.name == answer.name;
                                         }),
                          lobby.found.end());
      }
      auto it = std::find_if(lobby.found.begin(), lobby.found.end(),
                             [&](const Found& f) { return f.address == text; });
      if (it == lobby.found.end()) {
        REXLOG_INFO("FWCTEST lobby: trovata «{}» a {}{}", answer.name, text, answer.locked ? " (con password)" : "");
        it = lobby.found.insert(lobby.found.end(), Found{});
      }
      it->address = text;
      it->name = answer.name;
      it->locked = answer.locked != 0;
      it->seen_ms = NowMs();
    }
    std::lock_guard lock(lobby.mutex);
    const int64_t now = NowMs();
    lobby.found.erase(std::remove_if(lobby.found.begin(), lobby.found.end(),
                                     [&](const Found& f) { return now - f.seen_ms > 4000; }),
                      lobby.found.end());
  }
  ::close(fd);
}

void StartScanner(Lobby& lobby) {
  if (!lobby.scanning.exchange(true)) std::thread(Scanner).detach();
}

void Cycle(char& c, const char* set, int step) {
  const int count = static_cast<int>(std::strlen(set));
  const char* at = std::strchr(set, c);
  const int index = at && c ? static_cast<int>(at - set) : 0;
  c = set[((index + step) % count + count) % count];
}

void Close(Lobby& lobby) {
  lobby.screen = Screen::kClosed;
  lobby.editing = false;
  lobby.swallow = true;
  lobby.scanning.store(false);
}

void Message(Lobby& lobby, const char* text, Screen back) {
  lobby.message = text;
  lobby.back = back;
  lobby.screen = Screen::kMessage;
}

void Connect(Lobby& lobby) {
  REXLOG_INFO("FWCTEST lobby: scelta «{}» a {}", lobby.target.name, lobby.target.address);
  if (MpSessionJoin(lobby.target.address.c_str(), kPort, Trimmed(lobby.name).c_str(),
                    lobby.target.locked ? lobby.join_password.c_str() : "")) {
    lobby.screen = Screen::kConnecting;
  } else {
    Message(lobby, T("COLLEGAMENTO NON RIUSCITO", "CONNECTION FAILED"), Screen::kJoin);
  }
}

// A button pressed (or repeated) with the panel open.
void Press(Lobby& lobby, uint16_t pressed) {
  const int vertical = (pressed & kDown ? 1 : 0) - (pressed & kUp ? 1 : 0);
  const int horizontal = (pressed & kRight ? 1 : 0) - (pressed & kLeft ? 1 : 0);
  switch (lobby.screen) {
    case Screen::kMain:
      lobby.row = std::clamp(lobby.row + vertical, 0, 1);
      if (pressed & kB) {
        Close(lobby);
      } else if (pressed & kA) {
        if (lobby.row == 0) {
          lobby.screen = Screen::kHost;
          lobby.row = 2;
        } else {
          lobby.screen = Screen::kJoin;
          lobby.row = 0;
          StartScanner(lobby);
        }
      }
      break;
    case Screen::kHost:
      if (lobby.editing) {
        if (lobby.row == 0) {
          if (vertical) Cycle(lobby.name[lobby.cursor], kNameSet, -vertical);
          lobby.cursor = std::clamp(lobby.cursor + horizontal, 0, static_cast<int>(kNameCells) - 1);
        } else {
          if (vertical) Cycle(lobby.password[lobby.cursor], kDigits, -vertical);
          lobby.cursor = std::clamp(lobby.cursor + horizontal, 0, 3);
          if (pressed & kX) {
            lobby.password.clear();
            lobby.editing = false;
          }
        }
        if (pressed & (kA | kB)) lobby.editing = false;
        break;
      }
      lobby.row = std::clamp(lobby.row + vertical, 0, 2);
      if (pressed & kB) {
        lobby.screen = Screen::kMain;
        lobby.row = 0;
      } else if (pressed & kA) {
        if (lobby.row == 2) {
          const std::string name = Trimmed(lobby.name);
          if (name.empty()) SetName(lobby, "FWC10");
          SaveConfig(lobby);
          if (MpSessionHost(Trimmed(lobby.name).c_str(), lobby.password.c_str(), kPort)) {
            lobby.hosting = true;
            ++g_responder;
            std::thread(Responder, Trimmed(lobby.name), !lobby.password.empty()).detach();
            Close(lobby);
          } else {
            Message(lobby, T("LOBBY NON CREATA", "LOBBY NOT CREATED"), Screen::kHost);
          }
        } else {
          lobby.editing = true;
          lobby.cursor = 0;
          if (lobby.row == 1 && lobby.password.size() != 4) lobby.password = "0000";
        }
      }
      break;
    case Screen::kJoin: {
      const int rows = static_cast<int>(lobby.found.size()) + 1;
      if (lobby.editing) {
        // The hand-typed address: four numbers, up and down by one (holding the button makes
        // it run).
        if (vertical) {
          lobby.octets[lobby.cursor] = ((lobby.octets[lobby.cursor] - vertical) % 256 + 256) % 256;
        }
        lobby.cursor = std::clamp(lobby.cursor + horizontal, 0, 3);
        if (pressed & (kA | kB)) {
          lobby.editing = false;
          lobby.manual = true;
          SaveConfig(lobby);
        }
        break;
      }
      lobby.row = std::clamp(lobby.row + vertical, 0, rows - 1);
      if (pressed & kB) {
        lobby.scanning.store(false);
        lobby.screen = Screen::kMain;
        lobby.row = 1;
      } else if (pressed & kA) {
        if (lobby.row < rows - 1) {
          lobby.target = lobby.found[lobby.row];
          if (lobby.target.locked) {
            lobby.join_password = "0000";
            lobby.cursor = 0;
            lobby.screen = Screen::kPassword;
          } else {
            Connect(lobby);
          }
        } else {
          lobby.editing = true;
          lobby.cursor = 3;
        }
      }
      break;
    }
    case Screen::kPassword:
      if (vertical) Cycle(lobby.join_password[lobby.cursor], kDigits, -vertical);
      lobby.cursor = std::clamp(lobby.cursor + horizontal, 0, 3);
      if (pressed & kB) {
        lobby.screen = Screen::kJoin;
      } else if (pressed & kA) {
        Connect(lobby);
      }
      break;
    case Screen::kMessage:
      if (pressed & (kA | kB)) lobby.screen = lobby.back;
      break;
    default:
      break;
  }
}

// ---------------------------------------------------------------------------------------------
// Drawing
// ---------------------------------------------------------------------------------------------

constexpr ImU32 kYellow = IM_COL32(244, 196, 12, 255);
constexpr ImU32 kWhite = IM_COL32(255, 255, 255, 255);
constexpr ImU32 kGrey = IM_COL32(170, 170, 170, 255);
constexpr ImU32 kDark = IM_COL32(12, 12, 14, 244);

struct Canvas {
  ImDrawList* dl;
  ImFont* font;
  float left, top, right, bottom, s;
  float Width(const char* text, float size) const {
    return font->CalcTextSizeA(size * s, 3.4e38f, 0.0f, text).x;
  }
  void Text(float x, float y, float size, ImU32 color, const char* text) const {
    dl->AddText(font, size * s, ImVec2(x, y), color, text);
  }
  // A pad button (circle with the letter) followed by its label; returns the x after it.
  float Hint(float x, float middle, const char* letter, const char* text) const {
    const float radius = 13.0f * s, size = 20.0f;
    dl->AddCircle(ImVec2(x + radius, middle), radius, kYellow, 24, 2.2f * s);
    Text(x + radius - Width(letter, 18.0f) * 0.5f, middle - 9.0f * s, 18.0f, kYellow, letter);
    Text(x + 2.0f * radius + 8.0f * s, middle - size * s * 0.5f, size, kWhite, text);
    return x + 2.0f * radius + 8.0f * s + Width(text, size) + 22.0f * s;
  }
  // A text in cells (name, digits) with the cursor cell highlighted.
  void Cells(float x, float y, float size, const char* text, int cursor) const {
    const float cell = Width("W", size) + 2.0f * s;
    for (int i = 0; text[i]; ++i) {
      const char one[2] = {text[i], 0};
      const bool here = i == cursor;
      if (here) {
        dl->AddRectFilled(ImVec2(x + i * cell - 1.0f * s, y - 2.0f * s),
                          ImVec2(x + (i + 1) * cell - 1.0f * s, y + (size + 4.0f) * s), kYellow, 3.0f * s);
      }
      Text(x + i * cell + (cell - Width(one, size)) * 0.5f, y, size, here ? IM_COL32(0, 0, 0, 255) : kWhite, one);
    }
  }
};

void DrawPanel(const Canvas& c, Lobby& lobby) {
  const float width = 620.0f * c.s, row_height = 44.0f * c.s;
  const float x = (c.left + c.right - width) * 0.5f;
  struct Row {
    std::string label, value;
    int cells = -1;  // >= 0: the value is drawn in cells, with this cursor (-2 = no cursor)
  };
  std::vector<Row> rows;
  const char* title = T("MULTIPLAYER LOCALE", "LOCAL MULTIPLAYER");
  std::string footer_a = T("SCEGLI", "SELECT"), footer_b = T("INDIETRO", "BACK"), footer_x;
  std::string note;
  int selected = lobby.row;
  switch (lobby.screen) {
    case Screen::kMain:
      rows.push_back({T("OSPITA UNA PARTITA", "HOST A GAME"), ""});
      rows.push_back({T("PARTECIPA", "JOIN A GAME"), ""});
      footer_b = T("CHIUDI", "CLOSE");
      note = T("Chi partecipa gioca con rose e salvataggi di chi ospita.",
               "The guest plays with the host's squads and saves.");
      break;
    case Screen::kHost: {
      title = T("OSPITA UNA PARTITA", "HOST A GAME");
      if (lobby.editing && lobby.row == 0) {
        rows.push_back({T("NOME", "NAME"), lobby.name, lobby.cursor});
      } else {
        rows.push_back({T("NOME", "NAME"), Trimmed(lobby.name)});
      }
      if (lobby.password.empty()) {
        rows.push_back({"PASSWORD", T("NESSUNA", "NONE")});
      } else if (lobby.editing && lobby.row == 1) {
        rows.push_back({"PASSWORD", lobby.password, lobby.cursor});
      } else {
        rows.push_back({"PASSWORD", lobby.password});
      }
      rows.push_back({T("CREA LA LOBBY", "CREATE THE LOBBY"), ""});
      if (lobby.editing) {
        footer_a = "OK";
        footer_b.clear();
        if (lobby.row == 1) footer_x = T("NESSUNA", "NONE");
        note = T("Su e giu' cambiano il carattere, sinistra e destra si spostano.",
                 "Up and down change the character, left and right move.");
      }
      break;
    }
    case Screen::kJoin: {
      title = T("PARTECIPA", "JOIN A GAME");
      for (const Found& found : lobby.found) {
        rows.push_back({found.name + (found.locked ? "  [PASSWORD]" : ""), found.address});
      }
      char text[32];
      std::snprintf(text, sizeof(text), "%03d.%03d.%03d.%03d", lobby.octets[0], lobby.octets[1],
                    lobby.octets[2], lobby.octets[3]);
      Row address{T("INDIRIZZO A MANO", "MANUAL ADDRESS"), text};
      if (lobby.editing) address.cells = lobby.cursor * 4 + 100;  // cursor on a whole number
      rows.push_back(address);
      selected = std::min(selected, static_cast<int>(rows.size()) - 1);
      note = lobby.found.empty() ? T("Cerco le lobby in rete...", "Looking for lobbies on the network...")
                                 : T("Scegli la lobby in cui entrare.", "Pick the lobby to join.");
      if (lobby.editing) {
        footer_a = "OK";
        footer_b.clear();
        note = T("L'indirizzo di chi ospita, se la rete non lo fa trovare da solo.",
                 "The host's address, when the network does not let it be found.");
      }
      break;
    }
    case Screen::kPassword:
      title = lobby.target.name.c_str();
      rows.push_back({"PASSWORD", lobby.join_password, lobby.cursor});
      selected = 0;
      footer_a = T("ENTRA", "JOIN");
      break;
    case Screen::kConnecting:
      title = lobby.target.name.c_str();
      note = T("Collegamento...", "Connecting...");
      footer_a.clear();
      footer_b.clear();
      break;
    case Screen::kMessage:
      note = lobby.message;
      footer_a = "OK";
      footer_b.clear();
      break;
    default:
      return;
  }
  const float height = (110.0f + (note.empty() ? 0.0f : 40.0f)) * c.s + rows.size() * row_height + 56.0f * c.s;
  const float y = (c.top + c.bottom - height) * 0.5f;
  c.dl->AddRectFilled(ImVec2(x, y), ImVec2(x + width, y + height), kDark, 10.0f * c.s);
  c.dl->AddRectFilled(ImVec2(x, y), ImVec2(x + width, y + 6.0f * c.s), kYellow, 3.0f * c.s);
  c.Text(x + 32.0f * c.s, y + 28.0f * c.s, 30.0f, kYellow, title);
  float line = y + 86.0f * c.s;
  for (size_t i = 0; i < rows.size(); ++i) {
    const bool here = static_cast<int>(i) == selected;
    if (here) {
      c.dl->AddRectFilled(ImVec2(x + 16.0f * c.s, line - 6.0f * c.s),
                          ImVec2(x + width - 16.0f * c.s, line + row_height - 10.0f * c.s),
                          IM_COL32(244, 196, 12, 48), 6.0f * c.s);
    }
    const ImU32 color = here ? kWhite : kGrey;
    c.Text(x + 32.0f * c.s, line, 24.0f, color, rows[i].label.c_str());
    const float value_x = x + width * 0.5f + 10.0f * c.s;
    if (rows[i].cells >= 100) {
      // The address: the number under the cursor is highlighted as a whole.
      const int octet = (rows[i].cells - 100) / 4;
      const float cell = c.Width("W", 24.0f) + 2.0f * c.s;
      c.dl->AddRectFilled(ImVec2(value_x + octet * 4 * cell - 1.0f * c.s, line - 2.0f * c.s),
                          ImVec2(value_x + (octet * 4 + 3) * cell - 1.0f * c.s, line + 28.0f * c.s),
                          IM_COL32(244, 196, 12, 110), 3.0f * c.s);
      c.Cells(value_x, line, 24.0f, rows[i].value.c_str(), -1);
    } else if (rows[i].cells != -1) {
      c.Cells(value_x, line, 24.0f, rows[i].value.c_str(), rows[i].cells);
    } else if (!rows[i].value.empty()) {
      c.Text(value_x, line, 24.0f, color, rows[i].value.c_str());
    }
    line += row_height;
  }
  if (!note.empty()) c.Text(x + 32.0f * c.s, line + 6.0f * c.s, 20.0f, kGrey, note.c_str());
  float cursor = x + 32.0f * c.s;
  const float middle = y + height - 30.0f * c.s;
  if (!footer_a.empty()) cursor = c.Hint(cursor, middle, "A", footer_a.c_str());
  if (!footer_b.empty()) cursor = c.Hint(cursor, middle, "B", footer_b.c_str());
  if (!footer_x.empty()) cursor = c.Hint(cursor, middle, "X", footer_x.c_str());
}

// The small lobby window, at the top right, when the panel is closed.
void DrawStatus(const Canvas& c, Lobby& lobby) {
  if (!lobby.hosting && !lobby.joined) return;
  const int link = MpSessionLink(), phase = MpSessionPhase();
  char peer[17] = {};
  MpSessionPeer(peer);
  const std::string other = *peer ? peer : T("L'OSPITE", "THE GUEST");
  std::string first = std::string("LOBBY ") + (lobby.hosting ? Trimmed(lobby.name) : std::string(peer));
  std::string second, third;
  if (link == 6) {
    // It stays for half a minute, then the game is back to normal.
    if (!lobby.lost_since_ms) lobby.lost_since_ms = NowMs();
    if (NowMs() - lobby.lost_since_ms > 30000) return;
    second = T("COLLEGAMENTO PERSO", "CONNECTION LOST");
  } else if (link == 5) {
    second = T("LA RETE NON RISPONDE", "THE NETWORK DOES NOT ANSWER");
  } else if (phase == 5) {
    return;  // during a match the screen belongs to the game
  } else if (lobby.hosting) {
    if (link != 3) {
      second = T("IN ATTESA DELL'OSPITE", "WAITING FOR THE GUEST");
      third = T("TIENI PREMUTO B PER CHIUDERE LA LOBBY", "HOLD B TO CLOSE THE LOBBY");
    } else if (phase == 0) {
      second = other + T(" E' ENTRATO", " HAS JOINED");
    } else if (phase == 1) {
      second = T("ASPETTO CHE L'OSPITE ARRIVI AL MENU", "WAITING FOR THE GUEST TO REACH THE MENU");
    } else if (phase == 3) {
      second = T("SCEGLIETE I LATI", "PICK YOUR SIDES");
    } else if (phase == 4) {
      second = T("START PER COMINCIARE LA PARTITA", "START TO BEGIN THE MATCH");
    } else if (MpSessionAligning()) {
      // The guest's tournament is not (yet) the host's: it is receiving it, and meanwhile
      // the host's buttons wait.
      second = T("UN MOMENTO: ALLINEO IL TORNEO DI ", "ONE MOMENT: SYNCING THE TOURNAMENT OF ") + other;
    } else {
      second = other + T(" TI SEGUE NEI MENU", " FOLLOWS YOU IN THE MENUS");
    }
  } else {
    if (phase == 0) {
      second = T("PREMI START", "PRESS START");
    } else if (phase == 1) {
      second = T("IN ATTESA DI CHI OSPITA", "WAITING FOR THE HOST");
    } else if (phase == 3) {
      second = T("SCEGLI IL TUO LATO", "PICK YOUR SIDE");
    } else if (phase == 4) {
      second = T("IN ATTESA CHE L'HOST AVVII LA PARTITA", "WAITING FOR THE HOST TO START THE MATCH");
    } else if (MpSessionAligning()) {
      second = T("RICEVO IL TORNEO DELL'HOST", "RECEIVING THE HOST'S TOURNAMENT");
    } else {
      second = T("SPETTATORE: GIOCHI DALLA SCELTA DEI LATI", "SPECTATOR: YOU PLAY FROM THE SIDE SELECTION");
    }
  }
  const float width = std::max({c.Width(first.c_str(), 20.0f), c.Width(second.c_str(), 18.0f),
                                c.Width(third.c_str(), 15.0f)}) + 36.0f * c.s;
  const float height = (third.empty() ? 66.0f : 90.0f) * c.s;
  const float x = c.right - 48.0f * c.s - width, y = c.top + 36.0f * c.s;
  c.dl->AddRectFilled(ImVec2(x, y), ImVec2(x + width, y + height), IM_COL32(12, 12, 14, 190), 8.0f * c.s);
  c.dl->AddRectFilled(ImVec2(x, y), ImVec2(x + 5.0f * c.s, y + height), kYellow, 2.0f * c.s);
  c.Text(x + 18.0f * c.s, y + 9.0f * c.s, 20.0f, kYellow, first.c_str());
  c.Text(x + 18.0f * c.s, y + 36.0f * c.s, 18.0f, kWhite, second.c_str());
  if (!third.empty()) c.Text(x + 18.0f * c.s, y + 62.0f * c.s, 15.0f, kGrey, third.c_str());
}

class LobbyDialog : public rex::ui::ImGuiDialog {
 public:
  explicit LobbyDialog(rex::ui::ImGuiDrawer* drawer) : rex::ui::ImGuiDialog(drawer) {}

 protected:
  void OnDraw(ImGuiIO& io) override {
    Lobby& lobby = g_lobby_ui;
    // The game is 16:9; on other screens (the Deck is 16:10) it has bars, and the lobby sits
    // inside the picture.
    const float width = std::min(io.DisplaySize.x, io.DisplaySize.y * 16.0f / 9.0f);
    const float height = width * 9.0f / 16.0f;
    Canvas c{};
    c.dl = ImGui::GetForegroundDrawList();
    c.font = rex::ui::g_guide_font ? rex::ui::g_guide_font : ImGui::GetFont();
    c.left = (io.DisplaySize.x - width) * 0.5f;
    c.top = (io.DisplaySize.y - height) * 0.5f;
    c.right = c.left + width;
    c.bottom = c.top + height;
    c.s = height / 720.0f;
    std::lock_guard lock(lobby.mutex);
    if (lobby.screen != Screen::kClosed) {
      DrawPanel(c, lobby);
      return;
    }
    DrawStatus(c, lobby);
    if (lobby.title && !lobby.hosting && !lobby.joined && !MpSessionActive() &&
        NowMs() >= lobby.locked_until_ms) {
      // The invitation on the title screen, at the bottom left.
      const char* text = T("MULTIPLAYER LOCALE", "LOCAL MULTIPLAYER");
      const float bar_width = c.Width(text, 22.0f) + 80.0f * c.s, bar_height = 44.0f * c.s;
      const float x = c.left + 64.0f * c.s, y = c.bottom - 48.0f * c.s - bar_height;
      c.dl->AddRectFilled(ImVec2(x, y), ImVec2(x + bar_width, y + bar_height), IM_COL32(12, 12, 14, 190),
                          6.0f * c.s);
      c.Hint(x + 16.0f * c.s, y + bar_height * 0.5f, "Y", text);
    }
  }
};

void EnsureDialog() {
  static std::atomic_bool created{false};
  if (created.load(std::memory_order_relaxed)) return;
  auto* state = REX_KERNEL_STATE();
  const rex::Runtime* runtime = state ? state->emulator() : nullptr;
  rex::ui::ImGuiDrawer* drawer = runtime ? runtime->imgui_drawer() : nullptr;
  rex::ui::WindowedAppContext* context = runtime ? runtime->app_context() : nullptr;
  if (!drawer || !context || created.exchange(true)) return;
  context->CallInUIThreadDeferred([drawer]() { new LobbyDialog(drawer); });
}

}  // namespace

// From the hook on the Flash screen calls: "ShowPressStart" is the title screen,
// "LiveDBRefreshLeagues" arrives as soon as the game leaves it.
void MpLobbyFlash(const char* name) {
  Lobby& lobby = g_lobby_ui;
  const bool enter = std::strcmp(name, "ShowPressStart") == 0;
  const bool leave = std::strcmp(name, "LiveDBRefreshLeagues") == 0;
  if (!enter && !leave) return;
  std::lock_guard lock(lobby.mutex);
  if (lobby.title != enter) REXLOG_INFO("FWCTEST lobby: schermata del titolo {}", enter ? "aperta" : "lasciata");
  lobby.title = enter;
}

// The buttons the game must not see even with the panel closed: B, while the host waits for
// the guest (held down it closes the lobby; to the game, on the title screen, it would
// restart the logos).
uint16_t MpLobbyMask() {
  Lobby& lobby = g_lobby_ui;
  std::lock_guard lock(lobby.mutex);
  return lobby.hosting && MpSessionActive() && MpSessionLink() != 3 ? kB : 0;
}

// From MpPadRead, for every pad read outside the network match. Returns true if the game
// must see the pad at rest (panel open, or just closed with the buttons still down).
bool MpLobbyPad(uint8_t* base, uint32_t user, uint32_t state, uint32_t result) {
  Lobby& lobby = g_lobby_ui;
  EnsureDialog();
  std::lock_guard lock(lobby.mutex);
  if (user != 0) return lobby.screen != Screen::kClosed || lobby.swallow;
  uint16_t buttons = 0;
  if (result == 0) {
    buttons = static_cast<uint16_t>(base[state + 4] << 8 | base[state + 5]);
    // The left stick counts as the d-pad.
    const auto x = static_cast<int16_t>(base[state + 8] << 8 | base[state + 9]);
    const auto y = static_cast<int16_t>(base[state + 10] << 8 | base[state + 11]);
    if (y > 20000) buttons |= kUp;
    if (y < -20000) buttons |= kDown;
    if (x < -20000) buttons |= kLeft;
    if (x > 20000) buttons |= kRight;
  }
  const int64_t now = NowMs();
  uint16_t pressed = buttons & ~lobby.previous;
  lobby.previous = buttons;
  // Repeat of held directions: after 0.4 s every 0.12 s, after 1.5 s every 0.04 s.
  const uint16_t directions = buttons & 0x000F;
  if (directions && directions == lobby.held) {
    const int64_t held = now - lobby.held_since_ms;
    if (held > 400 && now - lobby.repeated_ms > (held > 1500 ? 40 : 120)) {
      pressed |= directions;
      lobby.repeated_ms = now;
    }
  } else {
    lobby.held = directions;
    lobby.held_since_ms = now;
    lobby.repeated_ms = now;
  }
  if (lobby.swallow) {
    if (buttons == 0) lobby.swallow = false;
    return true;
  }
  if (lobby.screen == Screen::kClosed) {
    // A host still waiting for the guest closes the lobby by holding B for two seconds (at the
    // main menu its pad is frozen until the guest arrives).
    if (lobby.hosting && MpSessionActive() && MpSessionLink() != 3) {
      if (!(buttons & kB)) {
        lobby.b_since_ms = 0;
      } else if (!lobby.b_since_ms) {
        lobby.b_since_ms = now;
      } else if (now - lobby.b_since_ms > 2000 && MpSessionCancel()) {
        REXLOG_INFO("FWCTEST lobby: chiusa da chi ospita");
        lobby.hosting = false;
        lobby.b_since_ms = 0;
        lobby.swallow = true;
        ++g_responder;
        return true;
      }
    }
    if (!lobby.title || lobby.hosting || lobby.joined || MpSessionActive()) return false;
    if (now < lobby.locked_until_ms) return false;
    if (pressed & kY) {
      LoadConfig(lobby);
      lobby.screen = Screen::kMain;
      lobby.row = 0;
      lobby.editing = false;
      REXLOG_INFO("FWCTEST lobby: pannello aperto");
      return true;
    }
    // START or A are going to the game, which will leave the title screen: for a while it
    // does not open.
    if (buttons & (kStart | kA)) lobby.locked_until_ms = now + 3000;
    return false;
  }
  if (lobby.screen == Screen::kConnecting) {
    const int link = MpSessionLink();
    if (link == 3) {
      lobby.joined = true;
      Close(lobby);
      REXLOG_INFO("FWCTEST lobby: dentro la lobby «{}»", lobby.target.name);
    } else if (link == 4) {
      Message(lobby, T("PASSWORD SBAGLIATA", "WRONG PASSWORD"), Screen::kJoin);
    } else if (link == 5) {
      Message(lobby, T("COLLEGAMENTO NON RIUSCITO", "CONNECTION FAILED"), Screen::kJoin);
    }
    return true;
  }
  if (pressed) Press(lobby, pressed);
  return true;
}
