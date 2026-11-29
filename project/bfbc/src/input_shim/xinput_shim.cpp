// xinput_shim - a stand-in for xinput1_4.dll that serves gamepad state from a recorded session.
//
// Why this works: the runtime's XInput backend loads the host library by name and needs four entry points
// (in 0.11 that is refs/rexglue-src/src/hid/xinput/xinput_input_driver.cpp:59-71 - it loads "xinput1_4.dll"
// and takes XInputSetState and the rest by name, failing the driver if an export is missing; under 0.10 the
// same code sat in src/input/xinput/xinput_input_driver.cpp:92-125). The driver is chosen by a settings
// value: hid.drivers, a priority list, so this run asks for `--hid.drivers=xinput` (0.10 called it
// input_backend, and that name has no alias now). With that driver first and this DLL next to the
// executable, the guest's controller comes from a file instead of a device. Nothing in the title or the
// generated code changes, and manual play is unaffected because the test runner (tools/playtest.ps1) puts
// this DLL beside the executable only for the duration of a scripted run.
//
// A timeline keyed to the clock is not enough. A recorded session replays presses at the same milliseconds
// after process start, but the title is not at the same *state* at those milliseconds on another run - and
// a press aimed at a screen that is not there yet does nothing (measured: six presses replayed from a
// recording, one had an effect, then the title went idle and started its own attract movie). So the timeline
// is state-synced: a `wait_log` line holds the pad until the runtime log shows the game reaching a point,
// and the times that follow are measured from that moment. The log is the same evidence a person reads, and
// unlike a screenshot it does not depend on the window being foreground.
//
// Session file lines (blank and '#' lines are ignored; the recorder's "<action> ... # t=1234" spelling and
// the hand-editable "<t> <action>" spelling are both accepted):
//
//   <t> press NAME / release NAME      digital buttons, by XInput bit names
//   <t> stick left x,y                 absolute thumb position
//   <t> trigger left 0-255             absolute trigger
//   <t> hold NAME 150                  how long a press lasted; recorded, ignored on replay
//   wait_log PATTERN [timeout_ms]      hold until the runtime log contains PATTERN, then restart the clock
//   every <period_ms> <count> press NAME    repeat a short press, for walking a menu
//
// Environment:
//   BFBC_INPUT_SCRIPT   session file to play (required; without it the shim reports no controller)
//   BFBC_GAME_LOG_DIR   directory whose newest *.log is the observed game log (for wait_log)
//   BFBC_RUMBLE_LOG     append the shim's own trace here: rumble from the title, and every wait_log result.
//                       Vibration is an observable reaction of the game, so a test can ask whether it felt
//                       anything; the wait lines are the proof the sync happened.
//
// Threading. The state below is shared, and from 0.11 on it is reached from more than one thread: the
// driver's Initialize starts a plug-poll thread that calls XInputGetCapabilities for every slot on an
// interval (refs/rexglue-src/src/hid/xinput/xinput_input_driver.cpp:73-85), alongside the thread that
// answers the title's own input calls. Under 0.10 there was a single caller, and the lazy Init() plus
// the log-reading cursor ran unprotected. What that cost: the run died ten milliseconds after
// "New controller connected to user 0." with exit code 0xC0000374 (STATUS_HEAP_CORRUPTION), with
// nothing from any exception handler because the heap manager fastfails rather than raising - so the
// only sign was the exit code (logs/bfbc_291.log, 2026-11-14). One mutex now covers every entry point
// that touches state; no path here calls another one that takes the lock, so there is no ordering to
// get wrong.

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace {

constexpr DWORD kNotConnected = 1167;  // ERROR_DEVICE_NOT_CONNECTED

struct XINPUT_GAMEPAD_SHIM {
  uint16_t wButtons;
  uint8_t bLeftTrigger, bRightTrigger;
  int16_t sThumbLX, sThumbLY, sThumbRX, sThumbRY;
};
struct XINPUT_STATE_SHIM {
  uint32_t dwPacketNumber;
  XINPUT_GAMEPAD_SHIM GamePad;
};
struct XINPUT_VIBRATION_SHIM {
  uint16_t LeftMotorSpeed, RightMotorSpeed;
};
struct XINPUT_CAPABILITIES_SHIM {
  uint8_t Type, SubType, Flags;
  XINPUT_GAMEPAD_SHIM Input;
  XINPUT_VIBRATION_SHIM Vibration;
};
struct XINPUT_KEYSTROKE_SHIM {
  uint16_t VirtualKey;
  wchar_t Unicode;
  uint16_t Flags;
  uint8_t UserIndex;
  uint8_t HidCode;
};

// Names as tools/gamepad_record.ps1 writes them. "A", "B", "X", "Y" are upper case on purpose.
struct NameBit {
  const char* name;
  uint16_t bit;
};
constexpr NameBit kNames[] = {
    {"DPAD_UP", 0x0001},       {"DPAD_DOWN", 0x0002},   {"DPAD_LEFT", 0x0004},
    {"DPAD_RIGHT", 0x0008},    {"START", 0x0010},       {"BACK", 0x0020},
    {"LEFT_STICK", 0x0040},    {"RIGHT_STICK", 0x0080}, {"LEFT_SHOULDER", 0x0100},
    {"RIGHT_SHOULDER", 0x0200}, {"GUIDE", 0x0400},      {"A", 0x1000},
    {"B", 0x2000},             {"X", 0x4000},           {"Y", 0x8000},
};

struct PadState {
  uint16_t buttons = 0;
  uint8_t lt = 0, rt = 0;
  int16_t lx = 0, ly = 0, rx = 0, ry = 0;
};

// An event is either an action to apply, or a barrier that holds the pad until the game log shows something.
struct Event {
  long long t_ms = 0;
  std::vector<std::string> words;  // action, when wait is false
  bool wait = false;
  std::string pattern;
  long long timeout_ms = 30000;
};

// One mutex for all of the state below, taken by every exported entry point. Init, Evaluate, ApplyAction
// and Trace assume their caller already holds it.
std::mutex g_mu;

std::vector<Event> g_events;
size_t g_cursor = 0;
long long g_process_start_ms = 0;
long long g_shift_ms = 0;         // clock offset: t values after a barrier run from that barrier
long long g_wait_start_ms = 0;    // when the barrier at the cursor began waiting, 0 when not waiting
PadState g_live{};
uint32_t g_packet = 1;
LONG g_rumble_left = 0, g_rumble_right = 0;
bool g_inited = false;
std::string g_log_dir, g_log_path, g_trace_path;
long long g_log_offset = 0;       // how far the observed log has been read
std::string g_log_tail;           // last bytes of it, kept so a pattern split across reads is still found

bool NameToBit(const std::string& s, uint16_t* out) {
  for (const NameBit& n : kNames) {
    if (s == n.name) {
      *out = n.bit;
      return true;
    }
  }
  return false;
}

long long NowMs();

void Trace(const std::string& line) {
  if (g_trace_path.empty()) return;
  FILE* f = fopen(g_trace_path.c_str(), "a");
  if (!f) return;
  fprintf(f, "%lld %s\n", NowMs(), line.c_str());
  fclose(f);
}

// Split a session line into words, and take the timestamp either from a leading number or from the
// trailing "# t=NNN" that the recorder writes. Control lines (wait_log) carry no timestamp.
bool ParseLine(const char* line, long long* t_ms, std::vector<std::string>* words) {
  std::string s(line);
  long long tail_t = -1;
  size_t hash = s.find('#');
  if (hash != std::string::npos) {
    std::string comment = s.substr(hash);
    size_t eq = comment.find("t=");
    if (eq != std::string::npos) tail_t = strtoll(comment.c_str() + eq + 2, nullptr, 10);
    s = s.substr(0, hash);
  }
  words->clear();
  std::string w;
  for (char c : s) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == ',') {
      if (!w.empty()) {
        words->push_back(w);
        w.clear();
      }
    } else {
      w.push_back(c);
    }
  }
  if (!w.empty()) words->push_back(w);
  if (words->empty()) return false;

  char first = (*words)[0][0];
  if (first == '-' || isdigit((unsigned char)first)) {
    *t_ms = strtoll((*words)[0].c_str(), nullptr, 10);
    words->erase(words->begin());
  } else if (tail_t >= 0) {
    *t_ms = tail_t;
  } else if ((*words)[0] == "wait_log" || (*words)[0] == "every") {
    *t_ms = 0;
  } else {
    return false;
  }
  return !words->empty();
}

void ApplyAction(const std::vector<std::string>& w, PadState* s) {
  const std::string& action = w[0];
  if (action == "hold") return;  // a duration for the reader; the press and release carry the state
  if (action == "press" && w.size() >= 2) {
    uint16_t bit = 0;
    if (w[1] == "trigger") {
      int v = w.size() >= 3 ? atoi(w[2].c_str()) : 200;
      if (w.size() >= 4) v = atoi(w[3].c_str());
      if (w[2] == "left") {
        s->lt = (uint8_t)v;
      } else {
        s->rt = (uint8_t)v;
      }
      return;
    }
    if (w[1] == "stick") return;
    if (NameToBit(w[1], &bit)) s->buttons |= bit;
    return;
  }
  if (action == "release" && w.size() >= 2) {
    uint16_t bit = 0;
    if (w[1] == "trigger") {
      if (w.size() >= 3 && w[2] == "left") {
        s->lt = 0;
      } else {
        s->rt = 0;
      }
      return;
    }
    if (w[1] == "stick") {
      if (w.size() >= 3 && w[2] == "left") {
        s->lx = s->ly = 0;
      } else {
        s->rx = s->ry = 0;
      }
      return;
    }
    if (NameToBit(w[1], &bit)) s->buttons &= (uint16_t)~bit;
    return;
  }
  if (action == "stick" && w.size() >= 4) {
    int x = atoi(w[2].c_str()), y = atoi(w[3].c_str());
    if (w[1] == "left") {
      s->lx = (int16_t)x;
      s->ly = (int16_t)y;
    } else {
      s->rx = (int16_t)x;
      s->ry = (int16_t)y;
    }
    return;
  }
  if (action == "trigger" && w.size() >= 3) {
    int v = atoi(w[2].c_str());
    if (w[1] == "left") {
      s->lt = (uint8_t)v;
    } else {
      s->rt = (uint8_t)v;
    }
    return;
  }
  if (action == "value" && w.size() >= 4 && w[1] == "trigger") {
    int v = atoi(w[3].c_str());
    if (w[2] == "left") {
      s->lt = (uint8_t)v;
    } else {
      s->rt = (uint8_t)v;
    }
  }
}

long long MsFromEpoch(const FILETIME& ft) {
  ULARGE_INTEGER u;
  u.HighPart = ft.dwHighDateTime;
  u.LowPart = ft.dwLowDateTime;
  return (long long)(u.QuadPart / 10000ull);
}

long long NowMs() {
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  if (!g_process_start_ms) return 0;
  return MsFromEpoch(now) - g_process_start_ms;
}

// The newest log file in the observed directory: the runtime names them in sequence, so this is the one the
// running title is writing to. Re-checked from time to time because it appears after the input system does.
std::string NewestLog() {
  if (g_log_dir.empty()) return std::string();
  static long long last_scan_ms = 0;
  static std::string cached;
  long long now = NowMs();
  if (!cached.empty() && now - last_scan_ms < 2000) return cached;
  last_scan_ms = now;
  std::string spec = g_log_dir + "\\*.log";
  WIN32_FIND_DATAA fd;
  HANDLE h = FindFirstFileA(spec.c_str(), &fd);
  std::string best = cached;
  unsigned long long best_time = 0;
  if (h != INVALID_HANDLE_VALUE) {
    do {
      unsigned long long t = ((unsigned long long)fd.ftLastWriteTime.dwHighDateTime << 32) |
                             fd.ftLastWriteTime.dwLowDateTime;
      std::string full = g_log_dir + "\\" + fd.cFileName;
      if (t >= best_time) {
        best_time = t;
        best = full;
      }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
  }
  if (best != cached) {
    cached = best;
    g_log_offset = 0;
    g_log_tail.clear();
  }
  return cached;
}

// Read whatever the title has appended since the last call and look for the pattern in it. The tail is kept
// short on purpose: a barrier only needs to see the new part, and a pattern that straddles a read boundary
// is still found because the last 4 KB are kept.
bool LogContains(const std::string& pattern) {
  std::string path = NewestLog();
  if (path.empty()) return false;
  FILE* f = fopen(path.c_str(), "rb");
  if (!f) return false;
  if (fseek(f, (long)g_log_offset, SEEK_SET) != 0) {
    fclose(f);
    return false;
  }
  char buf[65536];
  size_t got = fread(buf, 1, sizeof buf, f);
  fclose(f);
  if (got == 0) return false;
  g_log_offset += (long long)got;
  g_log_tail.append(buf, got);
  if (g_log_tail.size() > 400000) g_log_tail.erase(0, g_log_tail.size() - 200000);
  return g_log_tail.find(pattern) != std::string::npos;
}

void Init() {
  g_inited = true;
  FILETIME creation, exit_time, kernel, user;
  if (GetProcessTimes(GetCurrentProcess(), &creation, &exit_time, &kernel, &user)) {
    g_process_start_ms = MsFromEpoch(creation);
  }
  const char* trace = getenv("BFBC_RUMBLE_LOG");
  if (trace) g_trace_path = trace;
  const char* log_dir = getenv("BFBC_GAME_LOG_DIR");
  if (log_dir) g_log_dir = log_dir;

  const char* path = getenv("BFBC_INPUT_SCRIPT");
  if (!path) return;
  FILE* f = fopen(path, "rb");
  if (!f) return;
  char line[1024];
  long long t = 0;
  std::vector<std::string> words;
  while (fgets(line, sizeof line, f)) {
    if (!ParseLine(line, &t, &words)) continue;
    if (words[0] == "wait_log") {
      Event e;
      e.wait = true;
      if (words.size() >= 2) e.pattern = words[1];
      if (words.size() >= 3) e.timeout_ms = strtoll(words[2].c_str(), nullptr, 10);
      g_events.push_back(e);
      continue;
    }
    if (words[0] == "every" && words.size() >= 5) {
      // "every <period> <count> press A" - walking a menu is a loop, not a list of presses.
      long long period = strtoll(words[1].c_str(), nullptr, 10);
      long long count = strtoll(words[2].c_str(), nullptr, 10);
      if (period < 200) period = 200;
      std::vector<std::string> action(words.begin() + 3, words.end());
      for (long long i = 0; i < count; i++) {
        Event down;
        down.t_ms = t + i * period;
        down.words = action;
        g_events.push_back(down);
        Event up;
        up.t_ms = down.t_ms + period / 3;
        std::vector<std::string> rel;
        rel.push_back("release");
        for (size_t k = 1; k < action.size(); k++) rel.push_back(action[k]);
        up.words = rel;
        g_events.push_back(up);
      }
      continue;
    }
    Event e;
    e.t_ms = t;
    e.words = words;
    g_events.push_back(e);
  }
  fclose(f);
  // Barriers keep their place in the order; actions are ordered among themselves by time.
  std::stable_sort(g_events.begin(), g_events.end(), [](const Event& a, const Event& b) {
    if (a.wait != b.wait) return !a.wait;  // actions first at the same instant
    return a.t_ms < b.t_ms;
  });
  Trace("script loaded events=" + std::to_string(g_events.size()));
}

// Advance the timeline as far as the clock and the barriers allow, and return the pad state that follows.
// Because this runs on the title's own poll, the game is never left waiting for a device.
PadState Evaluate() {
  if (!g_inited) Init();
  long long now = NowMs();
  long long virtual_now = now - g_shift_ms;
  while (g_cursor < g_events.size()) {
    const Event& e = g_events[g_cursor];
    if (!e.wait) {
      // Stop pressing as soon as the title has arrived. The barrier that follows these presses is checked
      // ahead of them, so "press until the game opens X" does not overshoot into the next screen.
      size_t look = g_cursor;
      while (look < g_events.size() && !g_events[look].wait) look++;
      if (look < g_events.size() && !g_events[look].pattern.empty() && LogContains(g_events[look].pattern)) {
        Trace("arrived ahead of the presses: " + g_events[look].pattern + " (skipped " +
              std::to_string((long long)(look - g_cursor)) + " pending actions)");
        g_shift_ms = now;
        g_cursor = look;
        continue;
      }
    }
    if (e.wait) {
      if (!g_wait_start_ms) {
        g_wait_start_ms = now;
        Trace("wait_log begin " + e.pattern);
      }
      if (LogContains(e.pattern)) {
        Trace("wait_log seen " + e.pattern);
        g_wait_start_ms = 0;
        g_shift_ms = now;  // times that follow run from this moment
        g_cursor++;
        continue;
      }
      if (now - g_wait_start_ms >= e.timeout_ms) {
        Trace("wait_log timeout " + e.pattern);
        g_wait_start_ms = 0;
        g_shift_ms = now;
        g_cursor++;
        continue;
      }
      break;  // hold the current state; the pad does nothing while the game gets there
    }
    if (e.t_ms > virtual_now) break;
    ApplyAction(e.words, &g_live);
    g_cursor++;
  }
  return g_live;
}

}  // namespace

extern "C" {

DWORD XInputGetCapabilities(DWORD user, DWORD /*flags*/, XINPUT_CAPABILITIES_SHIM* out) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_inited) Init();
  if (user != 0 || g_events.empty() || !out) return kNotConnected;
  out->Type = 1;     // XINPUT_DEVTYPE_GAMEPAD
  out->SubType = 1;  // XINPUT_DEVSUBTYPE_GAMEPAD
  out->Flags = 0;    // wired
  out->Input.wButtons = 0xFFFF;
  out->Input.bLeftTrigger = 255;
  out->Input.bRightTrigger = 255;
  out->Input.sThumbLX = out->Input.sThumbLY = out->Input.sThumbRX = out->Input.sThumbRY = (int16_t)0xFFFF;
  out->Vibration.LeftMotorSpeed = 65535;
  out->Vibration.RightMotorSpeed = 65535;
  return 0;
}

static DWORD GetStateImpl(DWORD user, XINPUT_STATE_SHIM* out) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_inited) Init();
  if (user != 0 || g_events.empty() || !out) return kNotConnected;
  PadState s = Evaluate();
  out->dwPacketNumber = g_packet++;
  out->GamePad.wButtons = s.buttons;
  out->GamePad.bLeftTrigger = s.lt;
  out->GamePad.bRightTrigger = s.rt;
  out->GamePad.sThumbLX = s.lx;
  out->GamePad.sThumbLY = s.ly;
  out->GamePad.sThumbRX = s.rx;
  out->GamePad.sThumbRY = s.ry;
  return 0;
}

DWORD XInputGetState(DWORD user, XINPUT_STATE_SHIM* out) { return GetStateImpl(user, out); }

// Ordinal 100, the guide-button variant the driver prefers when the guide_button cvar is on.
DWORD XInputGetStateEx(DWORD user, XINPUT_STATE_SHIM* out) { return GetStateImpl(user, out); }

DWORD XInputSetState(DWORD user, XINPUT_VIBRATION_SHIM* v) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_inited) Init();
  if (user != 0 || g_events.empty()) return kNotConnected;
  if (v) {
    InterlockedExchange(&g_rumble_left, v->LeftMotorSpeed);
    InterlockedExchange(&g_rumble_right, v->RightMotorSpeed);
    if (v->LeftMotorSpeed || v->RightMotorSpeed) {
      Trace("rumble " + std::to_string(v->LeftMotorSpeed) + " " + std::to_string(v->RightMotorSpeed));
    }
  }
  return 0;
}

DWORD XInputGetKeystroke(DWORD user, DWORD /*flags*/, XINPUT_KEYSTROKE_SHIM* out) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_inited) Init();
  if (user != 0 || g_events.empty()) return kNotConnected;
  if (out) {
    out->VirtualKey = 0;  // no key: the real API returns success with an empty record
    out->Unicode = 0;
    out->Flags = 0;
    out->UserIndex = 0;
    out->HidCode = 0;
  }
  return 0;
}

void XInputEnable(BOOLEAN) {}

DWORD XInputGetAudioDeviceIds(DWORD user, wchar_t* render_id, wchar_t* capture_id,
                              unsigned int* /*priv*/, DWORD* /*priv_len*/) {
  std::lock_guard<std::mutex> lock(g_mu);
  if (!g_inited) Init();
  if (user != 0 || g_events.empty()) return kNotConnected;
  if (render_id) render_id[0] = 0;
  if (capture_id) capture_id[0] = 0;
  return 0;
}

DWORD XInputWaitForDeviceChange(DWORD) { return 0; }

}  // extern "C"
