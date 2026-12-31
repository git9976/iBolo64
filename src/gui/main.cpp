// SPDX-License-Identifier: GPL-3.0-or-later

// The control window: the systems of this computer, and what is done with the chosen one. It looks at
// them itself; what it does, it does through the command line beside it, so that both behave the same.
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <dwmapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <winhttp.h>
#include <winternl.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// gdiplus.h uses them without a namespace.
using std::max;
using std::min;
#include <gdiplus.h>

#include "base/graphics_choice.h"
#include "base/mac_choice.h"
#include "base/mac_display.h"
#include "base/mac_glass.h"
#include "base/mac_keyboard.h"
#include "base/memory_choice.h"
#include "base/full_screen_choice.h"
#include "base/pointer_choice.h"
#include "base/camera_choice.h"
#include "base/microphone_choice.h"
#include "base/refresh_choice.h"
#include "base/serial_choice.h"
#include "base/sip_choice.h"
#include "base/sound_choice.h"
#include "cli/session.h"
#include "cli/settings.h"
#include "cli/share.h"
#include "cli/systems.h"
#include "gui/texts.h"

namespace {

namespace fs = std::filesystem;
namespace t = idw::texts;
using t::fill;
using t::say;
using Files = std::vector<std::wstring>;

constexpr UINT kLooked = WM_APP + 1, kFinished = WM_APP + 2, kImportStep = WM_APP + 3, kImportEnded = WM_APP + 4;
constexpr DWORD kBetweenLooks = 2000;
// At 96 dots per inch, as all measures here.
// The systems are in a column at the left, what can be done with the chosen one is at its right.
constexpr int kWidth = 690, kHeight = 680, kSide = 210, kRow = 46;
constexpr int kMacRow = 46;  // the macOS tab has one more row of settings
constexpr int kLeft = kSide + 20, kAcross = kWidth - kSide - 40, kHalf = (kAcross - 10) / 2, kThird = (kAcross - 20) / 3;

enum Id : int { kStart = 100, kStop, kRestart, kInstall, kFolder, kShot, kStatus, kMessage, kSystems, kImport, kImportShown, kMemory, kLanguage, kSerial, kCamera, kMicrophone, kFolderOfAll, kRefresh, kSound, kInterface, kClean, kDownload, kAbout, kGraphics, kTabIos, kTabMac, kResolution, kPointer, kSip, kScale, kKeyboard, kGlass, kFullScreen, kShowPlace = 200, kShowFolder, kOtherFolder, kUsualFolder, kShowKeys, kDeleteSystem, kGigabytes = 300, kLanguages = 400, kRates = 500, kInterfaces = 700, kResolutions = 800, kPointers = 900, kScales = 950, kKeyboards = 1000 };
enum SerialBox : int { kSerialBox = 2, kSerialNote = 10, kSerialText, kSerialRandom, kSerialDefault };  // in ibolo64w.rc
enum AboutBox : int { kAboutBox = 3, kAboutIcon = 10, kAboutName, kAboutVersion, kAboutCheck, kAboutFound, kAboutStar, kAboutMark, kAboutLink };

// ---- what is seen --------------------------------------------------------------------------------

struct Look {
  bool has_root = false, runs = false, busy = false;
  unsigned process = 0;
  int guests = 0;
  ULONGLONG age = 0;           // milliseconds since iOS was started
  double own = 0;              // GB in memory that belong to its processes alone
  unsigned memory = 0;         // GB that iOS believes to have, from the next start on
  unsigned refresh = idw::refresh_choice::kOfThePhone;  // Hz, from the next start on
  idw::settings::Spoken language;
  std::string serial;
  bool camera = false, microphone = false, sound = true;
  bool mac = false, touch = false;  // of the tab; how the mouse reaches a Mac
  unsigned scale = 0;  // mac_display: the size of things, 0 as in Windows
  const idw::mac_keyboard::Layout* keyboard = nullptr;  // null: as in Windows
  bool sip_off = false;            // a Mac's System Integrity Protection
  bool glass = false;              // a Mac's Liquid Glass
  bool full_screen = false;        // a Mac's window from its start
  idw::mac_choice::Panel panel = idw::mac_choice::kOfTheMac;
  bool graphics = true;        // the graphics card draws, from the next start on
  double used = 0, total = 0;  // GB of the computer
  std::vector<std::wstring> waiting;
  struct Row {
    std::wstring name, about;
    fs::path directory;
    bool complete, runs;
    bool operator==(const Row&) const = default;
  };
  std::vector<Row> systems;
  fs::path folder;  // that they are in
  std::wstring of;  // the system all but the last two are about
};

std::mutex g_places_lock;
idw::Places g_places;     // read it with here()
bool g_one_root = false;  // the root was named: no systems to choose from
idw::Places here() {
  const std::lock_guard hold(g_places_lock);
  return g_places;
}
// The tabs: the systems of iOS, and those of macOS. Each remembers the one chosen in it.
std::atomic<bool> g_mac = false;
std::wstring g_last[2];  // under g_places_lock
// The root of a tab that has no system: no system can have this name.
constexpr wchar_t kNone[] = L".none";
// The one that was used last in this tab, or another that is there.
void find_system() {
  const fs::path home = here().home;
  const bool mac = g_mac;
  std::wstring name;
  {
    const std::lock_guard hold(g_places_lock);
    name = g_last[mac];
  }
  if (name.empty()) name = idw::systems::current(home);
  const auto all = idw::systems::all(home);
  auto found = std::find_if(all.begin(), all.end(), [&](const auto& s) { return s.mac == mac && !_wcsicmp(s.name.c_str(), name.c_str()); });
  if (found == all.end()) found = std::find_if(all.begin(), all.end(), [&](const auto& s) { return s.mac == mac && s.complete; });
  const fs::path root = found != all.end() ? found->root() : idw::systems::folder(home) / kNone / L"root";
  const std::lock_guard hold(g_places_lock);
  g_places.set_root(root);
}
// What is said of iOS, said of macOS in its tab.
std::wstring named(std::wstring text) {
  if (!g_mac) return text;
  for (size_t at = text.find(L"iOS"); at != std::wstring::npos; at = text.find(L"iOS", at + 5)) text.replace(at, 3, L"macOS");
  return text;
}
HWND g_window;
HANDLE g_look_now;
Look g_look;
bool g_looked = false;
std::wstring g_working;  // what is being done
std::wstring g_deleting;  // the system that is
fs::path g_shown_file;   // that a click on the message shows
HANDLE g_importing;      // the command line that imports
bool g_import_busy = false, g_cancelled = false;
std::wstring g_import_text;
int g_import_percent = 0;

double private_memory(const std::set<ULONG_PTR>& processes) {
  // The first fields of SYSTEM_PROCESS_INFORMATION; winternl.h does not name them all.
  struct Entry {
    ULONG next, threads;
    LONGLONG private_working_set;
    char unused[40];
    UNICODE_STRING name;
    LONG priority;
    ULONG_PTR id;
  };
  static_assert(offsetof(Entry, name) == 56 && offsetof(Entry, id) == 80);
  constexpr NTSTATUS kTooSmall = static_cast<NTSTATUS>(0xC0000004);
  std::vector<char> data(1 << 20);
  ULONG size;
  NTSTATUS status;
  while ((status = NtQuerySystemInformation(SystemProcessInformation, data.data(), static_cast<ULONG>(data.size()), &size)) == kTooSmall)
    data.resize(size + (1 << 16));
  if (status) return 0;
  LONGLONG sum = 0;
  for (const char* at = data.data();;) {
    const auto* e = reinterpret_cast<const Entry*>(at);
    if (processes.count(e->id)) sum += e->private_working_set;
    if (!e->next) break;
    at += e->next;
  }
  return static_cast<double>(sum) / (1ull << 30);
}
ULONGLONG age_of(unsigned id) {
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, id);
  FILETIME began{}, now, unused;
  if (!process) return 0;
  GetProcessTimes(process, &began, &unused, &unused, &unused);
  CloseHandle(process);
  GetSystemTimeAsFileTime(&now);
  const auto ticks = [](const FILETIME& t) { return static_cast<ULONGLONG>(t.dwHighDateTime) << 32 | t.dwLowDateTime; };
  return ticks(now) > ticks(began) ? (ticks(now) - ticks(began)) / 10000 : 0;
}
Look look() {
  Look out;
  std::error_code error;
  const idw::Places places = here();
  out.of = places.root.parent_path().filename().wstring();
  out.folder = idw::systems::folder(places.home);
  out.mac = g_mac;
  if (!g_one_root)
    for (const auto& s : idw::systems::all(places.home)) {
      if (s.mac != out.mac) continue;
      const std::wstring version = idw::to_wide(s.version + " (" + s.build + ")");
      out.systems.push_back({s.name, s.version.empty() ? L"" : (s.mac ? L"macOS " : L"iOS ") + version, s.directory, s.complete, s.complete && idw::systems::runs(s)});
    }
  if (out.mac) {
    out.touch = idw::pointer_choice::touch(places.root);
    out.panel = idw::mac_choice::read(places.root);
    out.sip_off = idw::sip_choice::off(places.root);
    out.glass = idw::mac_glass::on(places.root);
    out.full_screen = idw::full_screen_choice::on(places.root);
    out.scale = idw::mac_display::read(places.root);
    out.keyboard = idw::mac_keyboard::chosen(places.root);
  }
  out.has_root = fs::is_directory(places.root, error);
  out.memory = idw::memory_choice::read(places.root);
  out.refresh = idw::refresh_choice::read(places.root);
  if (out.has_root) out.language = idw::settings::language(places.root), out.serial = idw::settings::serial(places.root);
  out.camera = idw::camera_choice::read(places.root) != idw::camera_choice::Camera::kOff;
  out.microphone = idw::microphone_choice::read(places.root);
  out.sound = idw::sound_choice::read(places.root);
  out.graphics = idw::graphics_choice::read(places.root);
  std::string answer, processes;
  if (out.has_root) {
    idw::Session session(places.root, 200);
    out.busy = session.busy();
    out.runs = session.runs() && session.ask({"status"}, &answer) && session.ask({"ps"}, &processes);
  }
  if (out.runs) {
    sscanf(answer.c_str(), "process %u\nguests %d", &out.process, &out.guests);
    out.age = age_of(out.process);
    std::set<ULONG_PTR> ids{out.process};
    for (size_t at = 0, end; (end = processes.find('\n', at)) != std::string::npos; at = end + 1) {
      unsigned id;
      if (sscanf(processes.c_str() + at, "%*d %u", &id) == 1) ids.insert(id);
    }
    out.own = private_memory(ids);
  }
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof memory;
  GlobalMemoryStatusEx(&memory);
  out.total = static_cast<double>(memory.ullTotalPhys) / (1ull << 30);
  out.used = static_cast<double>(memory.ullTotalPhys - memory.ullAvailPhys) / (1ull << 30);
  if (!out.mac)
    for (const fs::path& app : places.waiting_apps()) out.waiting.push_back(app.wstring());
  return out;
}
void keep_looking() {
  for (;;) {
    if (!IsIconic(g_window)) {
      auto seen = std::make_unique<Look>(look());
      if (PostMessageW(g_window, kLooked, 0, reinterpret_cast<LPARAM>(seen.get()))) seen.release();
    }
    WaitForSingleObject(g_look_now, kBetweenLooks);
  }
}

// ---- what is done --------------------------------------------------------------------------------

struct Result {
  bool done;
  std::wstring text;
  fs::path file;
  Look look{};  // after it
};

// The command line's exit code, and what it said. `started` is given the process.
DWORD command(const std::vector<std::wstring>& words, std::string* said, const std::function<void(HANDLE)>& started = {},
              const std::function<void(const std::string&)>& heard = {}) {
  const idw::Places places = here();
  const fs::path program = places.bin / L"ibolo64.exe";
  std::wstring line = idw::quoted(program) + L" --root " + idw::quoted(places.root);
  for (const std::wstring& w : words) line += L" " + idw::quoted(w);
  SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
  HANDLE read, write;
  if (!CreatePipe(&read, &write, &inherited, 0)) return 1;
  SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = startup.hStdError = write;
  PROCESS_INFORMATION process;
  const bool made = CreateProcessW(program.c_str(), line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
  CloseHandle(write);
  DWORD code = 1;
  if (made) {
    char part[4096];
    if (started) started(process.hProcess);
    for (DWORD size; ReadFile(read, part, sizeof part, &size, nullptr) && size;) {
      said->append(part, size);
      if (heard) heard(*said);
    }
    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  } else {
    *said = "missing: " + idw::to_utf8(program);
  }
  CloseHandle(read);
  return code;
}

std::wstring explain(const std::string& said) {
  for (const auto& k : t::kKnownFailures)
    if (said.find(k.part) != std::string::npos) return named(fill(k.text, {here().log.wstring()}));
  size_t end = said.find_last_not_of("\r\n ");
  if (end == std::string::npos) return say(t::kUnknownFailure);
  const size_t begin = said.find_last_of('\n', end);
  std::string last = said.substr(begin == std::string::npos ? 0 : begin + 1);
  last.resize(last.find_last_not_of("\r\n ") + 1);
  constexpr char kSelf[] = "ibolo64: ";
  if (!last.compare(0, sizeof kSelf - 1, kSelf)) last.erase(0, sizeof kSelf - 1);
  return fill(t::kFailure, {idw::to_wide(last)});
}

Result start() {
  std::error_code error;
  const bool first = !fs::exists(here().log, error);  // each start writes it
  std::string said;
  if (command({L"start"}, &said)) return {false, explain(said), {}};
  return {true, say(g_mac ? t::kMacStarted : first ? t::kStartedFirst : t::kStarted), {}};
}
Result stop() {
  std::string said;
  if (command({L"stop"}, &said)) return {false, explain(said), {}};
  return {true, named(say(t::kIsOff)), {}};
}
Result restart() {
  const Result stopped = stop();
  return stopped.done ? start() : stopped;
}
// A Mac gets files where its user looks for downloads.
fs::path downloads_of_mac() { return here().root / L"Users" / L"darwin" / L"Downloads"; }
Result take_into_mac(const Files& files) {
  std::error_code error;
  const fs::path to = idw::any_length(downloads_of_mac());
  fs::create_directories(to, error);
  for (const std::wstring& f : files) {
    const fs::path into = to / fs::path(f).filename();
    if (fs::exists(into, error)) return {false, explain("is there already"), {}};
    fs::copy(idw::any_length(f), into, fs::copy_options::recursive, error);
    if (error) return {false, explain("cannot write to"), {}};
  }
  return {true, fill(t::kCopiedToDownloads, {std::to_wstring(files.size())}), {}};
}
Result take(const Files& files) {
  if (g_mac) return take_into_mac(files);
  Files apps{L"install"}, others{L"share", L"put"};
  std::error_code error;
  for (const std::wstring& f : files)
    (!_wcsicmp(fs::path(f).extension().c_str(), L".ipa") && !fs::is_directory(f, error) ? apps : others).push_back(f);
  Result out{true, {}, {}};
  const auto run = [&](const Files& words, const std::wstring& good) {
    std::string said;
    const bool done = !command(words, &said);
    out.done &= done;
    const bool waits = said.find("next start") != std::string::npos;
    if (!out.text.empty()) out.text += L' ';
    out.text += !done ? explain(said) : waits ? say(t::kQueued) : good;
  };
  if (apps.size() > 1) run(apps, fill(t::kInstalled, {std::to_wstring(apps.size() - 1)}));
  if (others.size() > 2) run(others, fill(t::kShared, {std::to_wstring(others.size() - 2)}));
  return out;
}
// Importing goes on beside everything else.
struct Imported {
  bool done, cancelled;
  std::wstring text, name;
};
struct ImportStep {
  std::wstring text;
  int percent;
};
void import(const std::wstring& file) {
  // How much of the whole each step is, about.
  static constexpr struct {
    const char* step;
    t::Text text;
    int from, to;
  } kSteps[] = {{"system", t::kStepSystem, 0, 60},  {"cryptex", t::kStepCryptex, 60, 80},   {"cache", t::kStepCache, 80, 93}, {"registry", t::kStepRegistry, 93, 94},
                {"data", t::kStepData, 94, 96},     {"graphics", t::kStepGraphics, 96, 97}, {"disk", t::kStepDisk, 97, 100}};
  g_import_busy = true;
  g_cancelled = false;
  g_import_text = fill(t::kChecking, {fs::path(file).filename().wstring()});
  g_import_percent = 0;
  std::thread([file] {
    std::string said, last;
    DWORD process = 0;
    const DWORD code = command({L"import", file}, &said, [&](HANDLE p) {
      process = GetProcessId(p);
      HANDLE mine = nullptr;
      DuplicateHandle(GetCurrentProcess(), p, GetCurrentProcess(), &mine, 0, FALSE, DUPLICATE_SAME_ACCESS);
      PostMessageW(g_window, kImportStep, reinterpret_cast<WPARAM>(mine), 0);
    }, [&](const std::string& all) {
      const size_t end = all.rfind('\n'), from = end == std::string::npos || !end ? std::string::npos : all.rfind('\n', end - 1);
      const std::string line = end == std::string::npos ? "" : all.substr(from == std::string::npos ? 0 : from + 1, end - (from == std::string::npos ? 0 : from + 1));
      char name[32];
      int percent;
      if (line == last || sscanf(line.c_str(), "step %31s %d", name, &percent) != 2) return;
      last = line;
      for (const auto& s : kSteps)
        if (!strcmp(name, s.step)) {
          auto step = std::make_unique<ImportStep>(ImportStep{say(s.text), s.from + (s.to - s.from) * percent / 100});
          if (PostMessageW(g_window, kImportStep, 0, reinterpret_cast<LPARAM>(step.get()))) step.release();
        }
    });
    auto out = std::make_unique<Imported>();
    out->done = !code;
    const size_t at = said.rfind("imported ");
    if (out->done && at != std::string::npos) out->name = idw::to_wide(said.substr(at + 9, said.find('\n', at) - at - 9));
    if (code) idw::systems::discard(here().home, process);  // nothing is left of it unless it was ended
    const bool plain = said.find("without the graphics") != std::string::npos;
    const bool mac = !code && idw::systems::is_mac(idw::systems::folder(here().home) / out->name / L"root");
    out->text = code ? explain(said) : fill(plain ? t::kImportedPlain : mac ? t::kMacImported : t::kImported, {out->name});
    if (PostMessageW(g_window, kImportEnded, 0, reinterpret_cast<LPARAM>(out.get()))) out.release();
  }).detach();
}
Result clean() {
  std::string said;
  if (command({L"clean"}, &said)) return {false, explain(said), {}};
  said.resize(said.find_last_not_of("\r\n ") + 1);
  return {true, fill(t::kCleaned, {idw::to_wide(said)}), {}};
}
Result erase(const std::wstring& name) {
  std::string wrong;
  const bool done = idw::systems::erase(here().home, name, &wrong);
  find_system();
  return {done, done ? fill(t::kDeleted, {name}) : explain(wrong), {}};
}
Result shoot() {
  // Not in Pictures: Windows may keep programs it does not know out of there.
  const fs::path folder = here().root.parent_path() / L"screenshots";
  std::error_code error;
  fs::create_directories(folder, error);
  SYSTEMTIME t;
  GetLocalTime(&t);
  wchar_t name[64];
  swprintf(name, 64, L"iBolo64 %04d-%02d-%02d %02d.%02d.%02d.%03d.png", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond, t.wMilliseconds);
  std::string said;
  if (command({L"shot", (folder / name).wstring()}, &said)) return {false, explain(said), {}};
  return {true, say(t::kShotSaved), folder / name};
}

// ---- the look of it ------------------------------------------------------------------------------

struct Colors {
  COLORREF back, card, line, text, faint, button, hover, accent, accent_hover, on_accent, good, idle, bad, link;
};
constexpr Colors kLight{RGB(250, 248, 243), RGB(255, 255, 255), RGB(226, 221, 209), RGB(38, 34, 26),   RGB(112, 104, 88),
                        RGB(255, 255, 255), RGB(244, 239, 227), RGB(251, 181, 34),  RGB(255, 198, 72), RGB(48, 33, 0),
                        RGB(31, 138, 76),   RGB(160, 152, 136), RGB(186, 50, 32),  RGB(0, 95, 184)};
constexpr Colors kDark{RGB(30, 28, 24),  RGB(42, 39, 34), RGB(68, 63, 54),   RGB(244, 240, 231), RGB(174, 166, 149),
                       RGB(50, 47, 41),  RGB(64, 60, 52), RGB(251, 181, 34), RGB(255, 198, 72),  RGB(48, 33, 0),
                       RGB(76, 196, 124), RGB(134, 127, 112), RGB(255, 138, 118), RGB(110, 190, 255)};

Colors g_colors = kLight;
int g_dpi = 96;
HFONT g_title, g_big, g_text, g_small, g_link, g_symbols;
HICON g_icon, g_folder_icon;
HWND g_hovered;
bool g_failed = false;  // the message tells of something that went wrong

int px(int v) { return MulDiv(v, g_dpi, 96); }
Gdiplus::Color solid(COLORREF c) { return {255, GetRValue(c), GetGValue(c), GetBValue(c)}; }

void make_fonts() {
  const auto make = [](int size, int weight, bool underlined = false, const wchar_t* face = t::kLanguages[t::g_language].font) {
    return CreateFontW(-px(size), 0, 0, 0, weight, FALSE, underlined, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                       CLEARTYPE_QUALITY, DEFAULT_PITCH, face);
  };
  for (HFONT* f : {&g_title, &g_big, &g_text, &g_small, &g_link, &g_symbols})
    if (*f) DeleteObject(*f);
  g_title = make(22, FW_BOLD);
  g_big = make(17, FW_BOLD);
  g_text = make(14, FW_NORMAL);
  g_small = make(12, FW_NORMAL);
  g_link = make(12, FW_NORMAL, true);
  g_symbols = make(18, FW_NORMAL, false, L"Segoe MDL2 Assets");
  if (g_icon) DestroyIcon(g_icon);
  g_icon = static_cast<HICON>(LoadImageW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1), IMAGE_ICON, px(56), px(56), 0));
  if (g_folder_icon) DestroyIcon(g_folder_icon);
  SHSTOCKICONINFO folder{};
  folder.cbSize = sizeof folder;
  g_folder_icon = SUCCEEDED(SHGetStockIconInfo(SIID_FOLDER, SHGSI_ICON, &folder)) ? folder.hIcon : nullptr;
}

// Draws off the screen; what is drawn appears at once.
class Canvas {
 public:
  Canvas(HDC to, RECT area, COLORREF back) : to_(to), area_(area) {
    dc_ = CreateCompatibleDC(to);
    bitmap_ = CreateCompatibleBitmap(to, area.right, area.bottom);
    before_ = SelectObject(dc_, bitmap_);
    SetBkMode(dc_, TRANSPARENT);
    const HBRUSH brush = CreateSolidBrush(back);
    FillRect(dc_, &area_, brush);
    DeleteObject(brush);
  }
  ~Canvas() {
    BitBlt(to_, 0, 0, area_.right, area_.bottom, dc_, 0, 0, SRCCOPY);
    SelectObject(dc_, before_);
    DeleteObject(bitmap_);
    DeleteDC(dc_);
  }
  Canvas(const Canvas&) = delete;
  Canvas& operator=(const Canvas&) = delete;

  HDC dc() const { return dc_; }
  void box(RECT r, int radius, COLORREF fill, COLORREF line, float width = 1, bool dashed = false) {
    using namespace Gdiplus;
    Graphics g(dc_);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    const float half = width / 2, d = static_cast<float>(2 * px(radius));
    const RectF b(static_cast<float>(r.left) + half, static_cast<float>(r.top) + half, static_cast<float>(r.right - r.left) - width,
                  static_cast<float>(r.bottom - r.top) - width);
    GraphicsPath path;
    path.AddArc(b.X, b.Y, d, d, 180, 90);
    path.AddArc(b.GetRight() - d, b.Y, d, d, 270, 90);
    path.AddArc(b.GetRight() - d, b.GetBottom() - d, d, d, 0, 90);
    path.AddArc(b.X, b.GetBottom() - d, d, d, 90, 90);
    path.CloseFigure();
    const SolidBrush brush(solid(fill));
    g.FillPath(&brush, &path);
    Pen pen(solid(line), width);
    if (dashed) pen.SetDashStyle(DashStyleDash);
    g.DrawPath(&pen, &path);
  }
  void dot(int x, int y, int size, COLORREF fill) {
    Gdiplus::Graphics g(dc_);
    g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    const Gdiplus::SolidBrush brush(solid(fill));
    g.FillEllipse(&brush, x, y, size, size);
  }
  void text(const std::wstring& s, RECT r, HFONT font, COLORREF color, UINT how) {
    const HGDIOBJ before = SelectObject(dc_, font);
    SetTextColor(dc_, color);
    DrawTextW(dc_, s.c_str(), static_cast<int>(s.size()), &r, how | DT_NOPREFIX);
    SelectObject(dc_, before);
  }
  int width(const std::wstring& s, HFONT font) {
    const HGDIOBJ before = SelectObject(dc_, font);
    SIZE size{};
    GetTextExtentPoint32W(dc_, s.c_str(), static_cast<int>(s.size()), &size);
    SelectObject(dc_, before);
    return size.cx;
  }

 private:
  HDC to_, dc_;
  RECT area_;
  HBITMAP bitmap_;
  HGDIOBJ before_;
};

RECT at(int x, int y, int width, int height) { return {px(x), px(y), px(x + width), px(y + height)}; }
HWND item(Id id) { return GetDlgItem(g_window, id); }
std::wstring text_of(HWND window) {
  std::wstring out(static_cast<size_t>(GetWindowTextLengthW(window)), 0);
  GetWindowTextW(window, out.data(), static_cast<int>(out.size()) + 1);
  return out;
}
std::wstring gigabytes(double v) {
  wchar_t out[32];
  swprintf(out, 32, L"%.1f", v);
  return out;
}

void paint() {
  PAINTSTRUCT ps;
  const HDC dc = BeginPaint(g_window, &ps);
  RECT all;
  GetClientRect(g_window, &all);
  {
    Canvas c(dc, all, g_colors.back);
    for (const auto& [area, color] : {std::pair{at(0, 0, kSide, kHeight + kMacRow), g_colors.card}, {RECT{px(kSide), 0, px(kSide) + 1, px(kHeight + kMacRow)}, g_colors.line}}) {
      const HBRUSH brush = CreateSolidBrush(color);
      FillRect(c.dc(), &area, brush);
      DeleteObject(brush);
    }
    constexpr UINT kLine = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS;
    DrawIconEx(c.dc(), px(16), px(16), g_icon, px(36), px(36), 0, nullptr, DI_NORMAL);
    c.text(L"iBolo64", at(60, 16, kSide - 70, 36), g_big, g_colors.text, kLine);
    if (g_one_root) c.text(say(t::kNamedSystem), at(18, 68, kSide - 36, 22), g_small, g_colors.faint, kLine);
    const std::wstring title = here().root.parent_path().filename().wstring();
    c.text(title == kNone || (g_looked && !g_look.has_root) ? say(t::kGetStarted) : title, at(kLeft, 14, kAcross - 84, 32), g_title, g_colors.text, kLine);
    const bool mac = g_mac;
    c.text(say(mac ? t::kFilesAndLogin : t::kAppsAndFiles), at(kLeft, 204, kAcross, 22), g_small, g_colors.faint, kLine);
    c.text(say(mac ? t::kScreenAndMouse : t::kCameraAndSound), at(kLeft, 382, kAcross, 22), g_small, g_colors.faint, kLine);
    c.text(say(t::kSystemSettings), at(kLeft, 464, kAcross, 22), g_small, g_colors.faint, kLine);
    if (mac) c.text(say(t::kMacKeys), at(kLeft, 447, kAcross, 17), g_small, g_colors.faint, DT_SINGLELINE | DT_CENTER | DT_END_ELLIPSIS);
    c.box(at(kLeft, 130, kAcross, 62), 10, g_colors.card, g_colors.line);
    const std::wstring none = L"—";
    const std::wstring values[] = {g_look.runs ? std::to_wstring(g_look.guests) : none, g_look.runs ? gigabytes(g_look.own) + L" GB" : none,
                                   g_looked ? gigabytes(g_look.used) + L" / " + gigabytes(g_look.total) + L" GB" : none};
    const wchar_t* names[] = {say(t::kProcesses), say(t::kOwnMemory), say(t::kUsedMemory)};
    constexpr int kFrom[] = {0, 110, 260}, kSize[] = {110, 150, 180};
    static_assert(kFrom[2] + kSize[2] == kAcross);
    for (int i = 0; i < 3; ++i) {
      c.text(values[i], at(kLeft + kFrom[i], 138, kSize[i], 24), g_big, g_colors.text, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
      c.text(names[i], at(kLeft + kFrom[i], 164, kSize[i], 20), g_small, g_colors.faint, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    }
  }
  EndPaint(g_window, &ps);
}

void draw_system(const DRAWITEMSTRUCT& d) {
  if (d.itemID >= g_look.systems.size()) return;
  const Look::Row& s = g_look.systems[d.itemID];
  const RECT all{0, 0, d.rcItem.right - d.rcItem.left, d.rcItem.bottom - d.rcItem.top};
  const HDC dc = d.hDC;
  POINT before;
  SetViewportOrgEx(dc, d.rcItem.left, d.rcItem.top, &before);
  {
    Canvas c(dc, all, g_colors.card);
    const bool chosen = d.itemState & ODS_SELECTED;
    const RECT r{px(2), px(2), all.right - px(2), all.bottom - px(2)};
    if (chosen) c.box(r, 7, g_colors.hover, (d.itemState & ODS_FOCUS) && !(d.itemState & ODS_NOFOCUSRECT) ? g_colors.text : g_colors.accent, static_cast<float>(px(1)) * 1.5f);
    const int size = px(9), left = px(16);
    c.dot(left, (all.bottom - size) / 2, size, s.runs ? g_colors.good : g_colors.line);
    const RECT middle{left + px(22), 0, all.right - px(8), all.bottom};
    c.text(s.name, {middle.left, px(4), middle.right, px(25)}, g_text, g_colors.text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    const bool goes = !g_deleting.empty() && s.name == g_deleting;
    c.text(goes ? say(t::kBeingDeleted) : !s.complete ? say(g_importing ? t::kImporting : t::kIncomplete) : s.runs ? say(t::kRunning) : s.about, {middle.left, px(24), middle.right, px(41)}, g_small,
           s.runs ? g_colors.good : goes || s.complete || g_importing ? g_colors.faint : g_colors.bad, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
  }
  SetViewportOrgEx(dc, before.x, before.y, nullptr);
}

std::wstring scale_name(unsigned percent) {
  return percent ? std::to_wstring(percent) + L" %" : std::wstring(say(t::kAutomaticScale));
}

std::wstring keyboard_name(const idw::mac_keyboard::Layout* layout) {
  return layout ? idw::to_wide(layout->name) : std::wstring(say(t::kAsInWindows));
}

std::wstring name_of(const std::string& language) {
  for (const auto& l : idw::settings::languages())
    if (language == l.code) return l.name;
  return idw::to_wide(language);
}
void draw_item(const DRAWITEMSTRUCT& d) {
  const auto id = static_cast<Id>(d.CtlID);
  if (id == kSystems) return draw_system(d);
  const RECT r = d.rcItem;
  Canvas c(d.hDC, r, id == kDownload || id == kImport || id == kImportShown || id == kFolderOfAll || id == kTabIos || id == kTabMac ? g_colors.card : g_colors.back);
  const std::wstring text = text_of(d.hwndItem);
  if (id == kTabIos || id == kTabMac) {
    const bool chosen = (id == kTabMac) == g_mac, focused = (d.itemState & ODS_FOCUS) && !(d.itemState & ODS_NOFOCUSRECT);
    c.box(r, 8, chosen || g_hovered == d.hwndItem ? g_colors.hover : g_colors.card, focused ? g_colors.text : chosen ? g_colors.accent : g_colors.line,
          static_cast<float>(chosen ? px(2) : px(1)));
    c.text(text, r, g_text, chosen ? g_colors.text : g_colors.faint, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    return;
  }
  if (id == kStatus) {
    const int size = px(9);
    c.dot(px(1), (r.bottom - size) / 2, size, g_look.runs ? g_colors.good : g_working.empty() ? g_colors.idle : g_colors.accent);
    RECT rest = r;
    rest.left = px(17);
    c.text(text, rest, g_text, g_colors.faint, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    return;
  }
  if (id == kImportShown) {
    c.text(g_import_text, {0, 0, r.right - px(50), px(22)}, g_small, g_colors.text, DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS);
    c.text(std::to_wstring(g_import_percent) + L"%", {r.right - px(50), 0, r.right, px(22)}, g_small, g_colors.faint, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    const RECT bar{0, px(26), r.right, px(34)};
    c.box(bar, 4, g_colors.line, g_colors.line);
    const RECT done{0, bar.top, std::max<LONG>(px(8), r.right * g_import_percent / 100), bar.bottom};
    c.box(done, 4, g_colors.accent, g_colors.accent);
    return;
  }
  if (id == kMessage) {
    const COLORREF color = g_failed ? g_colors.bad : g_colors.faint;
    if (g_shown_file.empty()) {
      c.text(text, r, g_small, color, DT_WORDBREAK | DT_END_ELLIPSIS | DT_EDITCONTROL);
      return;
    }
    constexpr UINT kLine = DT_SINGLELINE | DT_VCENTER | DT_END_ELLIPSIS;
    const int half = r.bottom / 2;
    c.text(text, {0, 0, r.right, half}, g_small, color, kLine);
    DrawIconEx(c.dc(), 0, half + (half - px(16)) / 2, g_folder_icon, px(16), px(16), 0, nullptr, DI_NORMAL);
    c.text(say(t::kShowInFolder), {px(20), half, r.right, r.bottom}, g_link, g_colors.link, kLine);
    return;
  }
  const bool off = d.itemState & ODS_DISABLED, down = d.itemState & ODS_SELECTED, hovered = g_hovered == d.hwndItem && !off;
  const bool focus = (d.itemState & ODS_FOCUS) && !(d.itemState & ODS_NOFOCUSRECT);
  const bool primary = id == kStart && !off;
  const COLORREF fill = primary ? (hovered != down ? g_colors.accent_hover : g_colors.accent) : off ? g_colors.back
                        : hovered || down                                                    ? g_colors.hover
                                                                                             : g_colors.button;
  const bool unprotected = id == kSip && g_look.sip_off && !off;
  const COLORREF line = focus ? g_colors.text : unprotected ? g_colors.bad : primary ? g_colors.accent : id == kInstall && hovered ? g_colors.accent : g_colors.line;
  c.box(r, id == kInstall ? 10 : 8, fill, line, static_cast<float>(focus ? px(2) : id == kInstall ? px(1) * 1.5f : px(1)), id == kInstall && !focus);
  const COLORREF color = off ? g_colors.idle : primary ? g_colors.on_accent : g_colors.text;
  if (id == kInterface || id == kAbout) {
    constexpr wchar_t kGlobe[] = L"\xE774", kInfo[] = L"\xE946";
    c.text(id == kAbout ? kInfo : kGlobe, r, g_symbols, color, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    return;
  }
  if (id == kCamera || id == kMicrophone || id == kSound || id == kGraphics) {
    const bool on = id == kCamera ? g_look.camera : id == kMicrophone ? g_look.microphone : id == kSound ? g_look.sound : g_look.graphics;
    const int height = px(20), top = (r.bottom - height) / 2, right = r.right - px(10), left = right - px(34), gap = px(3);
    c.text(say(id == kCamera ? t::kCamera : id == kMicrophone ? t::kMicrophone : id == kSound ? t::kSound : t::kGraphics), {px(id == kGraphics ? 14 : 12), 0, left, r.bottom}, g_text, color, DT_SINGLELINE | DT_VCENTER);
    c.box({left, top, right, top + height}, 10, on && !off ? g_colors.good : g_colors.line, on && !off ? g_colors.good : g_colors.line);
    c.dot(on ? right - height + gap : left + gap, top + gap, height - 2 * gap, g_colors.card);
    return;
  }
  if (id == kSip) {
    c.text(L"SIP", {px(12), 0, r.right - px(12), r.bottom}, g_text, color, DT_SINGLELINE | DT_VCENTER);
    c.text(say(g_look.sip_off ? t::kSipOff : t::kSipOn), {px(12), 0, r.right - px(12), r.bottom}, g_text,
           off ? g_colors.idle : g_look.sip_off ? g_colors.bad : g_colors.faint, DT_SINGLELINE | DT_VCENTER | DT_RIGHT);
    return;
  }
  if (id == kResolution || id == kPointer || id == kGlass || id == kFullScreen) {
    const std::wstring value = id == kResolution ? std::to_wstring(g_look.panel.width) + L" × " + std::to_wstring(g_look.panel.height)
                               : id == kGlass      ? say(g_look.glass ? t::kGlassOn : t::kGlassOff)
                               : id == kFullScreen ? say(g_look.full_screen ? t::kOn : t::kOff)
                                                 : say(g_look.touch ? t::kAsTouch : t::kAsMouse);
    const std::wstring name = say(id == kResolution ? t::kResolution : id == kGlass ? t::kGlass : id == kFullScreen ? t::kFullScreen : t::kMouse);
    const int from = px(12) + c.width(name, g_text) + px(6);
    c.text(name, {px(12), 0, from, r.bottom}, g_text, color, DT_SINGLELINE | DT_VCENTER);
    c.text(value, {from, 0, r.right - px(10), r.bottom}, g_text, off ? g_colors.idle : g_colors.faint, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS);
    return;
  }
  if (id == kMemory || id == kRefresh || id == kLanguage || id == kSerial || id == kScale || id == kKeyboard) {
    const std::wstring value = id == kScale ? scale_name(g_look.scale)
                               : id == kKeyboard ? keyboard_name(g_look.keyboard)
                               : id == kMemory ? std::to_wstring(g_look.memory ? g_look.memory : idw::memory_choice::kOfThePhone) + L" GB"
                               : id == kRefresh ? std::to_wstring(g_look.refresh) + L" Hz"
                               : id == kLanguage ? name_of(g_look.language.code) : idw::to_wide(g_look.serial);
    const std::wstring name = say(id == kKeyboard ? t::kKeyboard : id == kScale ? t::kScaling : id == kMemory ? t::kMemory : id == kRefresh ? t::kRefreshRate : id == kLanguage ? t::kLanguage : t::kSerial);
    const int from = px(14) + c.width(name, g_text) + px(8);
    c.text(name, {px(14), 0, from, r.bottom}, g_text, color, DT_SINGLELINE | DT_VCENTER);
    c.text(value, {from, 0, r.right - px(12), r.bottom}, g_text, off ? g_colors.idle : g_colors.faint, DT_SINGLELINE | DT_VCENTER | DT_RIGHT | DT_END_ELLIPSIS);
    return;
  }
  if (id != kInstall) {
    c.text(text, r, g_text, color, DT_SINGLELINE | DT_CENTER | DT_VCENTER);
    return;
  }
  const auto row = [&](int y, int height) { return RECT{px(12), px(y), r.right - px(12), px(y + height)}; };
  const UINT middle = DT_SINGLELINE | DT_CENTER | DT_VCENTER | DT_END_ELLIPSIS;
  const size_t waiting = g_look.waiting.size();
  const int top = waiting ? 7 : 17;
  c.text(say(g_mac ? t::kMacDrop : t::kDropHere), row(top, 24), g_text, color, middle);
  c.text(say(g_mac ? t::kMacLogin : t::kOtherFiles), row(top + 26, 20), g_small, off ? g_colors.idle : g_colors.faint, middle);
  if (waiting)
    c.text(t::fill(g_look.runs ? t::kInstallingNow : t::kInstalledAtStart,
                {waiting > 1 ? t::fill(t::kAndOthers, {g_look.waiting.front(), std::to_wstring(waiting)}) : g_look.waiting.front()}),
           row(top + 48, 20), g_small, g_colors.good, middle);
}

void apply_theme() {
  DWORD light = 1, size = sizeof light;
  RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize", L"AppsUseLightTheme", RRF_RT_REG_DWORD,
               nullptr, &light, &size);
  g_colors = light ? kLight : kDark;
  const BOOL dark = !light;
  constexpr DWORD kImmersiveDarkMode = 20;
  DwmSetWindowAttribute(g_window, kImmersiveDarkMode, &dark, sizeof dark);
}
void redraw() { RedrawWindow(g_window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN); }

void put(Id id, int x, int y, int width, int height) {
  SetWindowPos(item(id), nullptr, px(x), px(y), px(width), px(height), SWP_NOZORDER | SWP_NOACTIVATE);
}
void lay_out() {
  put(kTabIos, 8, 58, (kSide - 22) / 2, 30);
  put(kTabMac, 14 + (kSide - 22) / 2, 58, (kSide - 22) / 2, 30);
  for (const Id id : {kTabIos, kTabMac}) ShowWindow(item(id), g_one_root ? SW_HIDE : SW_SHOW);
  put(kResolution, kLeft, 406, kHalf, 40);
  put(kPointer, kLeft + kHalf + 10, 406, kHalf, 40);
  put(kSystems, 8, 94, kSide - 16, 394);
  put(kImportShown, 16, 496, kSide - 32, 36);
  put(kDownload, 16, 538, kSide - 32, 36);
  put(kImport, 16, 584, kSide - 32, 36);
  put(kFolderOfAll, 16, 630, kSide - 32, 36);
  put(kAbout, kLeft + kAcross - 76, 14, 34, 34);
  put(kInterface, kLeft + kAcross - 34, 14, 34, 34);
  put(kStatus, kLeft, 50, kAcross - 42, 22);
  put(kStart, kLeft, 80, kAcross, 38);
  put(kRestart, kLeft, 80, kHalf, 38);
  put(kStop, kLeft + kHalf + 10, 80, kHalf, 38);
  put(kInstall, kLeft, 228, kAcross, 84);
  put(kFolder, kLeft, 322, kHalf, 38);
  put(kShot, kLeft + kHalf + 10, 322, kHalf, 38);
  put(kCamera, kLeft, 406, kThird, 40);
  put(kMicrophone, kLeft + kThird + 10, 406, kThird, 40);
  put(kSound, kLeft + 2 * (kThird + 10), 406, kThird, 40);
  put(kMemory, kLeft, g_mac ? 536 : 488, kHalf, 40);
  put(kRefresh, kLeft + kHalf + 10, 488, kHalf, 40);
  put(kScale, kLeft, 488, kHalf, 40);
  put(kSip, kLeft + kHalf + 10, 536, kHalf, 40);
  put(kLanguage, kLeft, 536, kHalf, 40);
  put(kSerial, kLeft + kHalf + 10, 536, kHalf, 40);
  put(kKeyboard, kLeft, 584, kHalf, 38);
  put(kGraphics, kLeft, 584, kHalf, 38);  // iOS only, where a Mac has its keyboard
  put(kClean, kLeft + kHalf + 10, 584, kHalf, 38);
  put(kGlass, kLeft, 632, kHalf, 38);
  put(kFullScreen, kLeft + kHalf + 10, 632, kHalf, 38);
  put(kMessage, kLeft, g_mac ? 632 + kMacRow : 632, kAcross, 38);
  SendMessageW(item(kSystems), LB_SETITEMHEIGHT, 0, px(kRow));
}

// ---- the window's behaviour ----------------------------------------------------------------------

void set_text(Id id, const std::wstring& text) {
  if (text_of(item(id)) != text) SetWindowTextW(item(id), text.c_str());
  InvalidateRect(item(id), nullptr, FALSE);
}
void tell(const std::wstring& text, bool failed = false, const fs::path& file = {}) {
  g_failed = failed;
  g_shown_file = file;
  set_text(kMessage, text);
}
constexpr DWORD kStyle = (WS_OVERLAPPEDWINDOW & ~(WS_THICKFRAME | WS_MAXIMIZEBOX)) | WS_CLIPCHILDREN;
void size_window() {
  RECT frame{0, 0, px(kWidth), px(g_mac ? kHeight + kMacRow : kHeight)};
  AdjustWindowRectExForDpi(&frame, kStyle, FALSE, 0, static_cast<UINT>(g_dpi));
  SetWindowPos(g_window, nullptr, 0, 0, frame.right - frame.left, frame.bottom - frame.top, SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE);
}
void show_systems() {
  static std::vector<Look::Row> shown;
  const HWND list = item(kSystems);
  if (shown != g_look.systems) {
    shown = g_look.systems;
    const int top = ListBox_GetTopIndex(list);
    SendMessageW(list, WM_SETREDRAW, FALSE, 0);
    ListBox_ResetContent(list);
    for (const Look::Row& s : shown) ListBox_AddString(list, (s.name + L", " + s.about + (s.runs ? std::wstring(L", ") + say(t::kRunning) : L"")).c_str());
    ListBox_SetTopIndex(list, top);
    SendMessageW(list, WM_SETREDRAW, TRUE, 0);
  }
  const std::wstring chosen = here().root.parent_path().filename().wstring();
  const auto at = std::find_if(shown.begin(), shown.end(), [&](const Look::Row& s) { return s.name == chosen; });
  const int index = at == shown.end() ? LB_ERR : static_cast<int>(at - shown.begin());
  if (ListBox_GetCurSel(list) != index) ListBox_SetCurSel(list, index);
}
void refresh() {
  constexpr ULONGLONG kUntilHome = 60000;
  show_systems();
  const bool idle = g_working.empty(), runs = g_look.runs || g_look.busy;
  set_text(kStatus, !idle                          ? g_working
                    : !g_looked                    ? say(t::kReading)
                    : !g_look.has_root             ? say(g_one_root ? t::kNotFound : g_mac ? t::kNoMacYet : t::kNoSystem)
                    : g_look.busy                  ? say(t::kBusy)
                    : !g_look.runs                 ? named(say(t::kNotRunning))
                    : g_look.age < kUntilHome      ? named(say(t::kComingUp))
                                                   : say(t::kRunning));
  const HWND focus = GetFocus();
  ShowWindow(item(kStart), runs ? SW_HIDE : SW_SHOW);
  ShowWindow(item(kRestart), runs ? SW_SHOW : SW_HIDE);
  ShowWindow(item(kStop), runs ? SW_SHOW : SW_HIDE);
  EnableWindow(item(kStart), idle && g_looked && g_look.has_root);
  for (const Id id : {kRestart, kStop, kShot}) EnableWindow(item(id), idle && g_look.runs);
  set_text(kMemory, say(t::kMemory) + (L" " + std::to_wstring(g_look.memory ? g_look.memory : idw::memory_choice::kOfThePhone) + L" GB"));
  set_text(kRefresh, say(t::kRefreshRate) + (L" " + std::to_wstring(g_look.refresh) + L" Hz"));
  set_text(kLanguage, say(t::kLanguage) + (L" " + name_of(g_look.language.code)));
  const auto switched = [](bool on, const t::Text& name) { return fill(on ? t::kSwitchedOn : t::kSwitchedOff, {say(name)}); };
  set_text(kCamera, switched(g_look.camera, t::kCamera));
  set_text(kMicrophone, switched(g_look.microphone, t::kMicrophone));
  set_text(kSound, switched(g_look.sound, t::kSound));
  set_text(kResolution, say(t::kResolution) + (L" " + std::to_wstring(g_look.panel.width) + L"x" + std::to_wstring(g_look.panel.height)));
  set_text(kPointer, say(t::kMouse) + (L" " + std::wstring(say(g_look.touch ? t::kAsTouch : t::kAsMouse))));
  set_text(kKeyboard, say(t::kKeyboard) + (L" " + keyboard_name(g_look.keyboard)));
  set_text(kScale, say(t::kScaling) + (L" " + scale_name(g_look.scale)));
  set_text(kSip, std::wstring(L"SIP ") + say(g_look.sip_off ? t::kSipOff : t::kSipOn));
  set_text(kGlass, std::wstring(say(t::kGlass)) + L" " + say(g_look.glass ? t::kGlassOn : t::kGlassOff));
  set_text(kFullScreen, std::wstring(say(t::kFullScreen)) + L" " + say(g_look.full_screen ? t::kOn : t::kOff));
  set_text(kGraphics, switched(g_look.graphics, t::kGraphics));
  const bool mac = g_mac;
  for (const Id id : {kCamera, kMicrophone, kSound, kLanguage, kSerial, kGraphics}) ShowWindow(item(id), mac ? SW_HIDE : SW_SHOW);
  for (const Id id : {kResolution, kPointer, kSip, kScale, kKeyboard, kGlass, kFullScreen}) ShowWindow(item(id), mac ? SW_SHOW : SW_HIDE);
  for (const Id id : {kInstall, kFolder, kMemory, kRefresh, kLanguage, kSerial, kCamera, kMicrophone, kSound, kGraphics, kClean, kResolution, kPointer, kSip, kScale, kKeyboard, kGlass, kFullScreen})
    EnableWindow(item(id), idle && g_look.has_root);
  for (const Id id : {kTabIos, kTabMac}) {
    EnableWindow(item(id), idle);
    InvalidateRect(item(id), nullptr, FALSE);
  }
  InvalidateRect(g_window, nullptr, FALSE);
  EnableWindow(item(kSystems), idle);
  EnableWindow(item(kFolderOfAll), idle && g_looked && !g_import_busy && !g_one_root);
  if (focus && (!IsWindowVisible(focus) || !IsWindowEnabled(focus))) SetFocus(g_window);
  redraw();
}
template <typename F>
void work(const std::wstring& what, F f) {
  if (!g_working.empty()) return;
  g_working = what;
  tell(L"");
  refresh();
  std::thread([f] {
    auto result = std::make_unique<Result>(f());
    result->look = look();
    if (PostMessageW(g_window, kFinished, 0, reinterpret_cast<LPARAM>(result.get()))) result.release();
  }).detach();
}
void begin_import(const std::wstring& file) {
  if (g_import_busy) return tell(say(t::kImportFirst), true);
  import(file);
}
void choose_system(int index) {
  if (index < 0 || index >= static_cast<int>(g_look.systems.size())) return;
  const Look::Row s = g_look.systems[static_cast<size_t>(index)];
  if (!s.complete) return tell(say(g_importing ? t::kNotImportedYet : t::kImportBroken), true, s.directory);
  if (s.directory / L"root" == here().root) return;
  std::string wrong;
  if (!idw::systems::use(here().home, s.name, &wrong)) return tell(explain(wrong), true);
  {
    const std::lock_guard hold(g_places_lock);
    g_places.set_root(s.directory / L"root");
  }
  {
    const std::lock_guard hold(g_places_lock);
    g_last[g_mac] = s.name;
  }
  g_looked = false;
  Look next;
  next.systems = g_look.systems;
  next.mac = g_mac;
  next.of = s.name;
  g_look = next;
  tell(L"");
  refresh();
  SetEvent(g_look_now);
}
void give(Files files) {
  const auto firmware = std::stable_partition(files.begin(), files.end(), [](const std::wstring& f) { return _wcsicmp(fs::path(f).extension().c_str(), L".ipsw"); });
  if (firmware != files.end()) begin_import(*firmware);
  files.erase(firmware, files.end());
  if (files.empty()) return;
  if (!g_look.has_root && g_looked) return tell(say(t::kNoSystemYet), true);
  if (!g_working.empty()) return tell(say(t::kStillWorking), true);
  const bool app = std::any_of(files.begin(), files.end(), [](const std::wstring& f) { return !_wcsicmp(fs::path(f).extension().c_str(), L".ipa"); });
  work(app && g_look.runs ? say(t::kInstalling) : fill(t::kHandling, {std::to_wstring(files.size())}), [files] { return take(files); });
}

// The button that was pressed; IDCANCEL also for none. `usual`: the one for the Enter key, or else the first.
int ask(const wchar_t* question, const wchar_t* more, const std::vector<TASKDIALOG_BUTTON>& buttons, int usual = 0, PCWSTR icon = nullptr) {
  TASKDIALOGCONFIG c{};
  c.cbSize = sizeof c;
  c.hwndParent = g_window;
  c.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
  c.pszWindowTitle = L"iBolo64";
  c.pszMainIcon = icon;
  c.pszMainInstruction = question;
  c.pszContent = more;
  c.cButtons = static_cast<UINT>(buttons.size());
  c.pButtons = buttons.data();
  c.nDefaultButton = usual ? usual : buttons.front().nButtonID;
  int pressed = IDCANCEL;
  return SUCCEEDED(TaskDialogIndirect(&c, &pressed, nullptr, nullptr)) ? pressed : IDCANCEL;
}
bool confirmed(const wchar_t* question, const wchar_t* yes, const wchar_t* more = say(t::kUnsavedIsLost), const wchar_t* no = say(t::kCancel)) {
  return ask(question, more, {{IDOK, yes}, {IDCANCEL, no}}) == IDOK;
}
fs::path choose_place(const fs::path& now) {
  fs::path out;
  IFileOpenDialog* dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return out;
  dialog->SetTitle(say(t::kChooseLocation));
  dialog->SetOptions(FOS_PICKFOLDERS | FOS_PATHMUSTEXIST | FOS_FORCEFILESYSTEM);
  IShellItem* item = nullptr;
  if (SUCCEEDED(SHCreateItemFromParsingName(now.c_str(), nullptr, IID_PPV_ARGS(&item)))) {
    dialog->SetFolder(item);
    std::exchange(item, nullptr)->Release();
  }
  wchar_t* name;
  if (SUCCEEDED(dialog->Show(g_window)) && SUCCEEDED(dialog->GetResult(&item))) {
    if (SUCCEEDED(item->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
      out = name;
      CoTaskMemFree(name);
    }
    item->Release();
  }
  dialog->Release();
  return out;
}
Files choose(bool firmware) {
  Files out;
  IFileOpenDialog* dialog;
  if (FAILED(CoCreateInstance(CLSID_FileOpenDialog, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&dialog)))) return out;
  const COMDLG_FILTERSPEC apps[] = {{say(t::kIosApps), L"*.ipa"}, {say(t::kAllFiles), L"*.*"}}, systems[] = {{say(t::kIosFirmware), L"*.ipsw"}};
  const COMDLG_FILTERSPEC of_mac[] = {{say(t::kMacFirmware), L"*.ipsw"}}, any[] = {{say(t::kAllFiles), L"*.*"}};
  if (g_mac) {
    dialog->SetFileTypes(1, firmware ? of_mac : any);
    if (firmware) dialog->SetTitle(say(t::kChooseMacFirmware));
  } else {
    dialog->SetFileTypes(firmware ? 1 : 2, firmware ? systems : apps);
    dialog->SetTitle(say(firmware ? t::kChooseFirmware : t::kChooseIpa));
  }
  dialog->SetOptions((firmware ? 0 : FOS_ALLOWMULTISELECT) | FOS_FILEMUSTEXIST | FOS_FORCEFILESYSTEM);
  IShellItemArray* items = nullptr;
  DWORD count = 0;
  if (SUCCEEDED(dialog->Show(g_window)) && SUCCEEDED(dialog->GetResults(&items))) items->GetCount(&count);
  for (DWORD i = 0; i < count; ++i) {
    IShellItem* one;
    wchar_t* name;
    if (FAILED(items->GetItemAt(i, &one))) continue;
    if (SUCCEEDED(one->GetDisplayName(SIGDN_FILESYSPATH, &name))) {
      out.push_back(name);
      CoTaskMemFree(name);
    }
    one->Release();
  }
  if (items) items->Release();
  dialog->Release();
  return out;
}
void show_file(const fs::path& file) {
  if (const auto list = ILCreateFromPathW(file.c_str())) {
    SHOpenFolderAndSelectItems(list, 0, nullptr, 0);
    ILFree(list);
  }
}

// Where the systems are kept.
void choose_folder() {
  const fs::path home = here().home, now = g_look.folder;
  const bool usual = now == home / L"instances";
  const HMENU menu = CreatePopupMenu();
  std::wstring shown;  // an ampersand would mark a key
  for (const wchar_t c : now.wstring()) shown.append(c == L'&' ? 2 : 1, c);
  AppendMenuW(menu, MF_STRING | MF_GRAYED, 0, shown.c_str());
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING, kShowFolder, say(t::kOpenFolder));
  AppendMenuW(menu, MF_STRING, kOtherFolder, say(t::kChangeLocation));
  if (!usual) AppendMenuW(menu, MF_STRING, kUsualFolder, say(t::kUsualLocation));
  const bool keys = idw::systems::has_keys(home);
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  AppendMenuW(menu, MF_STRING | (keys ? 0 : MF_GRAYED), kShowKeys, say(keys ? t::kKeysSaved : t::kKeysNotSaved));
  RECT r;
  GetWindowRect(item(kFolderOfAll), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  std::error_code error;
  if (picked == kShowFolder) {
    fs::create_directories(now, error);
    ShellExecuteW(g_window, L"open", now.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  }
  if (picked == kShowKeys) ShellExecuteW(g_window, L"open", idw::systems::keys(home).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
  if (picked != kOtherFolder && picked != kUsualFolder) return;
  const fs::path to = picked == kUsualFolder ? home / L"instances" : choose_place(now);
  if (to.empty() || to == now) return;
  bool move = false;
  if (!g_look.systems.empty()) {
    const bool can = idw::systems::same_drive(now, to);
    const std::wstring more = fill(can ? t::kAskMoveMore : t::kAskOtherDriveMore, {to.wstring()});
    std::vector<TASKDIALOG_BUTTON> buttons;
    if (can) buttons.push_back({IDYES, say(t::kMoveSystems)});
    buttons.push_back({IDNO, say(t::kOnlyLocation)});
    buttons.push_back({IDCANCEL, say(t::kCancel)});
    const int pressed = ask(say(can ? t::kAskMove : t::kAskOtherDrive), more.c_str(), buttons);
    if (pressed != IDYES && pressed != IDNO) return;
    move = pressed == IDYES;
  }
  work(say(move ? t::kMoving : t::kChangingLocation), [home, to, move] {
    std::string wrong;
    if (!idw::systems::set_folder(home, to, move, &wrong)) return Result{false, explain(wrong), {}};
    find_system();
    return Result{true, fill(t::kLocationChanged, {to.wstring()}), {}};
  });
}

std::wstring when_it_applies() { return named(say(g_look.runs ? t::kAfterRestart : t::kAtNextStart)); }
void choose_memory() {
  const HMENU menu = CreatePopupMenu();
  const unsigned usual = g_mac ? idw::mac_choice::kMemory : idw::memory_choice::kOfThePhone;
  for (const unsigned size : {4u, 6u, 8u, 12u, 16u}) {
    if (size >= g_look.total) break;
    if (g_mac ? size < 6 : size > 12) continue;
    std::wstring text = std::to_wstring(size) + L" GB";
    if (size == usual) text = fill(g_mac ? t::kAsOnMac : t::kAsOnPhone, {text});
    AppendMenuW(menu, MF_STRING | (size == g_look.memory ? MF_CHECKED : 0), kGigabytes + size, text.c_str());
  }
  RECT r;
  GetWindowRect(item(kMemory), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kGigabytes) return;
  const auto size = static_cast<unsigned>(picked - kGigabytes);
  if (size == g_look.memory) return;
  if (!idw::memory_choice::write(here().root, size)) return tell(say(t::kNotSaved), true);
  g_look.memory = size;
  tell(fill(t::kMemorySet, {std::to_wstring(size) + L" GB", when_it_applies()}));
  refresh();
}

void choose_refresh() {
  const HMENU menu = CreatePopupMenu();
  for (const unsigned rate : idw::refresh_choice::kRates) {
    const std::wstring text = fill(rate == idw::refresh_choice::kOfThePhone ? t::kAsOnPhone : t::kSmoother, {std::to_wstring(rate) + L" Hz"});
    AppendMenuW(menu, MF_STRING | (rate == g_look.refresh ? MF_CHECKED : 0), kRates + rate, text.c_str());
  }
  RECT r;
  GetWindowRect(item(kRefresh), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kRates) return;
  const auto rate = static_cast<unsigned>(picked - kRates);
  if (rate == g_look.refresh) return;
  if (!idw::refresh_choice::write(here().root, rate)) return tell(say(t::kNotSaved), true);
  g_look.refresh = rate;
  tell(fill(t::kRefreshSet, {std::to_wstring(rate) + L" Hz", when_it_applies()}));
  refresh();
}

void choose_resolution() {
  const HMENU menu = CreatePopupMenu();
  for (size_t i = 0; i < std::size(idw::mac_choice::kPanels); ++i) {
    const auto& p = idw::mac_choice::kPanels[i];
    std::wstring text = std::to_wstring(p.width) + L" × " + std::to_wstring(p.height);
    if (p == idw::mac_choice::kOfTheMac) text = fill(t::kAsOnMac, {text});
    AppendMenuW(menu, MF_STRING | (p == g_look.panel ? MF_CHECKED : 0), kResolutions + i, text.c_str());
  }
  RECT r;
  GetWindowRect(item(kResolution), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kResolutions) return;
  const auto& panel = idw::mac_choice::kPanels[static_cast<size_t>(picked - kResolutions)];
  if (panel == g_look.panel) return;
  if (!idw::mac_choice::write(here().root, panel)) return tell(say(t::kNotSaved), true);
  g_look.panel = panel;
  tell(named(fill(t::kResolutionSet, {std::to_wstring(panel.width) + L" × " + std::to_wstring(panel.height), when_it_applies()})));
  refresh();
}

void choose_scale() {
  namespace display = idw::mac_display;
  const HMENU menu = CreatePopupMenu();
  std::vector<unsigned> sizes{0};
  sizes.insert(sizes.end(), std::begin(display::kSizes), std::end(display::kSizes));
  for (size_t i = 0; i < sizes.size(); ++i)
    AppendMenuW(menu, MF_STRING | (sizes[i] == g_look.scale ? MF_CHECKED : 0), kScales + i, scale_name(sizes[i]).c_str());
  RECT r;
  GetWindowRect(item(kScale), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kScales) return;
  const unsigned scale = sizes[picked - kScales];
  if (scale == g_look.scale) return;
  if (!display::write(here().root, scale)) return tell(say(t::kNotSaved), true);
  g_look.scale = scale;
  tell(named(fill(t::kScalingSet, {scale_name(scale), g_look.runs ? named(say(t::kAtOnce)) : when_it_applies()})));
  refresh();
}

void choose_keyboard() {
  namespace keyboard = idw::mac_keyboard;
  const HMENU menu = CreatePopupMenu();
  const std::wstring windows = std::wstring(say(t::kAsInWindows)) + L" (" + idw::to_wide(keyboard::of_windows().name) + L")";
  AppendMenuW(menu, MF_STRING | (g_look.keyboard ? 0 : MF_CHECKED), kKeyboards, windows.c_str());
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  for (size_t i = 0; i < std::size(keyboard::kLayouts); ++i)
    AppendMenuW(menu, MF_STRING | (&keyboard::kLayouts[i] == g_look.keyboard ? MF_CHECKED : 0), kKeyboards + 1 + i,
                idw::to_wide(keyboard::kLayouts[i].name).c_str());
  RECT r;
  GetWindowRect(item(kKeyboard), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kKeyboards) return;
  const keyboard::Layout* layout = picked == kKeyboards ? nullptr : &keyboard::kLayouts[picked - kKeyboards - 1];
  if (layout == g_look.keyboard) return;
  if (!keyboard::write(here().root, layout)) return tell(say(t::kNotSaved), true);
  g_look.keyboard = layout;
  tell(named(fill(t::kKeyboardSet, {keyboard_name(layout), when_it_applies()})));
  refresh();
}

void choose_pointer() {
  const HMENU menu = CreatePopupMenu();
  AppendMenuW(menu, MF_STRING | (g_look.touch ? 0 : MF_CHECKED), kPointers, say(t::kAsMouse));
  AppendMenuW(menu, MF_STRING | (g_look.touch ? MF_CHECKED : 0), kPointers + 1, say(t::kAsTouch));
  RECT r;
  GetWindowRect(item(kPointer), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kPointers) return;
  const bool touch = picked == kPointers + 1;
  if (touch == g_look.touch) return;
  if (!idw::pointer_choice::write(here().root, touch)) return tell(say(t::kNotSaved), true);
  g_look.touch = touch;
  tell(named(fill(t::kMouseSet, {say(touch ? t::kAsTouch : t::kAsMouse), when_it_applies()})));
  refresh();
}

// A warning before SIP is turned off; its first button keeps it on.
void choose_sip() {
  const bool off = !g_look.sip_off;
  if (off && ask(say(t::kSipQuestion), say(t::kSipWarning), {{IDCANCEL, say(t::kCancel)}, {IDOK, say(t::kSipDisable)}}, 0, TD_WARNING_ICON) != IDOK)
    return;
  if (!idw::sip_choice::write(here().root, off)) return tell(say(t::kNotSaved), true);
  g_look.sip_off = off;
  tell(named(fill(t::kSipSet, {say(off ? t::kSipOff : t::kSipOn), when_it_applies()})), off);
  refresh();
}

void choose_glass() {
  const bool on = !g_look.glass;
  if (on && ask(say(t::kGlassQuestion), say(t::kGlassWarning), {{IDCANCEL, say(t::kCancel)}, {IDOK, say(t::kGlassEnable)}}, 0, TD_WARNING_ICON) != IDOK)
    return;
  if (!idw::mac_glass::write(here().root, on)) return tell(say(t::kNotSaved), true);
  g_look.glass = on;
  tell(named(fill(t::kGlassSet, {say(on ? t::kGlassOn : t::kGlassOff), when_it_applies()})));
  refresh();
}

void choose_full_screen() {
  const bool on = !g_look.full_screen;
  if (!idw::full_screen_choice::write(here().root, on)) return tell(say(t::kNotSaved), true);
  g_look.full_screen = on;
  tell(named(fill(t::kFullScreenSet, {say(on ? t::kOn : t::kOff), when_it_applies()})));
  refresh();
}

void choose_language() {
  const HMENU menu = CreatePopupMenu();
  const auto& all = idw::settings::languages();
  for (size_t i = 0; i < all.size(); ++i)
    AppendMenuW(menu, MF_STRING | (g_look.language.code == all[i].code ? MF_CHECKED : 0), kLanguages + i, all[i].name);
  RECT r;
  GetWindowRect(item(kLanguage), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_BOTTOMALIGN, r.left, r.top, 0, g_window, nullptr);
  DestroyMenu(menu);
  if (picked < kLanguages) return;
  const auto& language = all[static_cast<size_t>(picked - kLanguages)];
  if (g_look.language.code == language.code) return;
  if (!idw::settings::set_language(here().root, language.code)) return tell(say(t::kNotSaved), true);
  g_look.language = {language.code, true};
  tell(fill(t::kLanguageSet, {language.name, when_it_applies()}));
  refresh();
}

INT_PTR CALLBACK serial_box(HWND box, UINT message, WPARAM w, LPARAM) {
  if (message == WM_INITDIALOG) {
    SetWindowTextW(box, say(t::kSerial));
    SetDlgItemTextW(box, kSerialNote, say(t::kSerialNote));
    SetDlgItemTextW(box, kSerialRandom, say(t::kRandom));
    SetDlgItemTextW(box, kSerialDefault, say(t::kDefault));
    SetDlgItemTextW(box, IDOK, say(t::kSave));
    SetDlgItemTextW(box, IDCANCEL, say(t::kCancel));
    SendDlgItemMessageW(box, kSerialText, EM_SETLIMITTEXT, idw::serial_choice::kLongest, 0);
    SetDlgItemTextW(box, kSerialText, idw::to_wide(g_look.serial).c_str());
    return TRUE;
  }
  if (message != WM_COMMAND) return FALSE;
  switch (LOWORD(w)) {
    case kSerialRandom: SetDlgItemTextW(box, kSerialText, idw::to_wide(idw::settings::random_serial()).c_str()); return TRUE;
    case kSerialDefault: SetDlgItemTextW(box, kSerialText, idw::to_wide(idw::serial_choice::kDefault).c_str()); return TRUE;
    case IDCANCEL: EndDialog(box, IDCANCEL); return TRUE;
    case IDOK: {
      const std::string text = idw::to_utf8(text_of(GetDlgItem(box, kSerialText)));
      if (!idw::serial_choice::valid(text)) {
        SetDlgItemTextW(box, kSerialNote, say(t::kSerialWrong));
        MessageBeep(MB_ICONWARNING);
        return TRUE;
      }
      if (text == g_look.serial) {
        EndDialog(box, IDCANCEL);
        return TRUE;
      }
      g_look.serial = text;
      EndDialog(box, IDOK);
      return TRUE;
    }
  }
  return FALSE;
}
void choose_serial() {
  const fs::path root = here().root;
  if (DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kSerialBox), g_window, serial_box, 0) != IDOK) return;
  if (!idw::settings::set_serial(root, g_look.serial)) return tell(say(t::kNotSaved), true);
  refresh();
  tell(fill(t::kSerialSet, {idw::to_wide(g_look.serial), when_it_applies()}));
}

void switch_camera() {
  using idw::camera_choice::Camera;
  const idw::Places places = here();
  const bool on = !g_look.camera;
  if (on && !idw::settings::has_camera_part(places))
    return tell(fill(t::kNoCameraPart, {idw::settings::kCameraPart}), true);
  work(say(on ? t::kCameraGoesOn : t::kCameraGoesOff), [places, on] {
    const std::string wrong = idw::settings::switch_camera(places, on ? Camera::kWebcam : Camera::kOff);
    if (!wrong.empty()) return Result{false, explain(wrong), {}};
    const std::wstring name = places.root.parent_path().filename().wstring();
    return Result{true, fill(on ? t::kCameraOn : t::kCameraOff, {name}), {}};
  });
}
void switch_microphone() {
  const bool on = !g_look.microphone;
  if (!idw::microphone_choice::write(here().root, on)) return tell(say(t::kNotSaved), true);
  g_look.microphone = on;
  tell(fill(on ? t::kMicrophoneOn : t::kMicrophoneOff, {here().root.parent_path().filename().wstring()}));
  refresh();
}
void switch_sound() {
  const bool on = !g_look.sound;
  if (!idw::sound_choice::write(here().root, on)) return tell(say(t::kNotSaved), true);
  g_look.sound = on;
  tell(fill(on ? t::kSoundOn : t::kSoundOff, {here().root.parent_path().filename().wstring()}));
  refresh();
}
void switch_graphics() {
  const bool on = !g_look.graphics;
  if (!idw::graphics_choice::write(here().root, on)) return tell(say(t::kNotSaved), true);
  g_look.graphics = on;
  tell(fill(on ? t::kGraphicsOn : t::kGraphicsOff, {when_it_applies()}));
  refresh();
}

// The window's own language: the one that was chosen here, or that of Windows.
fs::path language_file() { return here().home / L"window-language"; }
int chosen_language() {
  char code[16] = "";
  if (FILE* f = _wfopen(language_file().c_str(), L"rb")) {
    if (fscanf(f, "%15s", code) != 1) code[0] = 0;
    fclose(f);
  }
  for (int i = 0; i < static_cast<int>(std::size(t::kLanguages)); ++i)
    if (!strcmp(code, t::kLanguages[i].code)) return i;
  return -1;
}
int language_of_windows() {
  const LANGID id = GetUserDefaultUILanguage();
  const WORD sub = SUBLANGID(id);
  switch (PRIMARYLANGID(id)) {
    case LANG_CHINESE:
      return sub == SUBLANG_CHINESE_TRADITIONAL || sub == SUBLANG_CHINESE_HONGKONG || sub == SUBLANG_CHINESE_MACAU ? t::kHant : t::kHans;
    case LANG_JAPANESE: return t::kJapanese;
    case LANG_KOREAN: return t::kKorean;
    default: return t::kEnglish;
  }
}
void speak() {
  const int chosen = chosen_language();
  t::g_language = chosen < 0 ? language_of_windows() : chosen;
}
void label() {
  SetWindowTextW(g_window, say(t::kTitle));
  SetWindowTextW(item(kAbout), say(t::kAbout));
  SetWindowTextW(item(kInterface), say(t::kInterfaceLanguage));
  SetWindowTextW(item(kDownload), say(t::kDownload));
  SetWindowTextW(item(kImport), say(g_importing ? t::kCancelImport : t::kImport));
  SetWindowTextW(item(kFolderOfAll), say(t::kLocation));
  SetWindowTextW(item(kStart), say(t::kStart));
  SetWindowTextW(item(kRestart), say(t::kRestart));
  SetWindowTextW(item(kStop), say(t::kShutDown));
  SetWindowTextW(item(kInstall), say(g_mac ? t::kMacDrop : t::kChooseIpa));
  SetWindowTextW(item(kFolder), say(g_mac ? t::kDownloads : t::kSharedFolder));
  SetWindowTextW(item(kTabIos), say(t::kTabIos));
  SetWindowTextW(item(kTabMac), say(t::kTabMac));
  SetWindowTextW(item(kShot), say(t::kScreenshot));
  SetWindowTextW(item(kSerial), say(t::kSerial));
  SetWindowTextW(item(kClean), say(t::kClean));
}
void choose_interface() {
  const HMENU menu = CreatePopupMenu();
  const int now = chosen_language();
  AppendMenuW(menu, MF_STRING | (now < 0 ? MF_CHECKED : 0), kInterfaces, say(t::kLikeWindows));
  AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
  for (int i = 0; i < static_cast<int>(std::size(t::kLanguages)); ++i)
    AppendMenuW(menu, MF_STRING | (now == i ? MF_CHECKED : 0), static_cast<UINT_PTR>(kInterfaces + 1 + i), t::kLanguages[i].name);
  RECT r;
  GetWindowRect(item(kInterface), &r);
  const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTALIGN, r.right, r.bottom, 0, g_window, nullptr) - kInterfaces - 1;
  DestroyMenu(menu);
  if (picked < -1 || picked == now) return;
  bool saved = false;
  if (picked < 0) {
    saved = DeleteFileW(language_file().c_str());
  } else if (FILE* f = _wfopen(language_file().c_str(), L"wb")) {
    const bool written = fprintf(f, "%s\n", t::kLanguages[picked].code) > 0;
    saved = !fclose(f) && written;
  }
  if (!saved) return tell(say(t::kNotSaved), true);
  speak();
  make_fonts();
  label();
  tell(L"");
  refresh();
}

void label();
void lay_out();
void show_tab(bool mac) {
  g_mac = mac;
  size_window();
  find_system();
  const std::wstring name = here().root.parent_path().filename().wstring();
  std::string wrong;
  if (name != kNone) idw::systems::use(here().home, name, &wrong);  // so that the command line agrees
  g_looked = false;
  g_look = Look{};
  g_look.mac = mac;
  g_look.of = name;
  label();
  refresh();
  SetEvent(g_look_now);
}
// Said once: the first time the macOS tab is there.
void warn_of_mac_memory() {
  if (!g_mac || g_one_root) return;
  const fs::path said = here().home / L"mac-memory-said";
  std::error_code error;
  if (fs::exists(said, error)) return;
  MEMORYSTATUSEX memory{};
  memory.dwLength = sizeof memory;
  GlobalMemoryStatusEx(&memory);
  // Windows keeps a little of it to itself: 31.8 GB are the 32 of the PC.
  const std::wstring gigabytes = std::to_wstring((memory.ullTotalPhys + (1ull << 29)) >> 30);
  fs::create_directories(here().home, error);
  if (const HANDLE file = CreateFileW(said.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr); file != INVALID_HANDLE_VALUE)
    CloseHandle(file);
  ask(say(t::kMacMemoryTitle), fill(t::kMacMemory, {gigabytes}).c_str(), {{IDOK, L"OK"}}, 0, TD_WARNING_ICON);
}

void choose_tab(bool mac) {
  if (g_one_root || g_mac == mac || !g_working.empty()) return;
  tell(L"");
  show_tab(mac);
  warn_of_mac_memory();
}

// The browser does it, from Apple.
void download_firmware() {
  constexpr wchar_t kFirmware[] =
      L"https://updates.cdn-apple.com/2026FallFCS/c88fcdd7-5c0b-4f57-81f3-42fc081327fc/iPhone14,7_27.2.1_24B156_Restore.ipsw";
  constexpr wchar_t kOfMac[] =
      L"https://updates.cdn-apple.com/2026FallFCS/c202a724-db7e-4d56-917b-110aa0226507/UniversalMac_27.2.1_26B131_Restore.ipsw";
  const bool opened = reinterpret_cast<INT_PTR>(ShellExecuteW(g_window, L"open", g_mac ? kOfMac : kFirmware, nullptr, nullptr, SW_SHOWNORMAL)) > 32;
  tell(say(!opened ? t::kNoBrowser : g_mac ? t::kDownloadOpenedMac : t::kDownloadOpened), !opened);
}

// A version as one number that can be compared; 0: none.
LPARAM version_in(const std::wstring& text) {
  unsigned major = 0, minor = 0, patch = 0;
  if (swscanf(text.c_str(), L"%u.%u.%u", &major, &minor, &patch) < 2 || (major | minor | patch) > 0xFFFF) return 0;
  return static_cast<LPARAM>(major) << 32 | static_cast<LPARAM>(minor) << 16 | static_cast<LPARAM>(patch);
}
std::wstring version_text(LPARAM version) {
  const std::wstring out = std::to_wstring(version >> 32) + L"." + std::to_wstring(version >> 16 & 0xFFFF);
  return version & 0xFFFF ? out + L"." + std::to_wstring(version & 0xFFFF) : out;
}
// The page of the latest release, ".../releases/tag/v0.4.1"; empty: not found. GitHub is asked by the
// project's number, which stays when the project or its owner gets another name.
constexpr wchar_t kTag[] = L"/releases/tag/v";
std::wstring latest_release() {
  constexpr int kPatience = 10000;
  constexpr size_t kMost = 1 << 20;
  constexpr char kPage[] = "\"html_url\":\"";
  const HINTERNET session = WinHttpOpen(L"iBolo64", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, nullptr, nullptr, 0);
  if (session) WinHttpSetTimeouts(session, kPatience, kPatience, kPatience, kPatience);
  const HINTERNET host = session ? WinHttpConnect(session, L"api.github.com", INTERNET_DEFAULT_HTTPS_PORT, 0) : nullptr;
  const HINTERNET request = host ? WinHttpOpenRequest(host, L"GET", L"/repositories/1516771683/releases/latest", nullptr, nullptr, nullptr, WINHTTP_FLAG_SECURE) : nullptr;
  std::string answer;
  if (request && WinHttpSendRequest(request, nullptr, 0, nullptr, 0, 0, 0) && WinHttpReceiveResponse(request, nullptr)) {
    char part[4096];
    for (DWORD size; answer.size() < kMost && WinHttpReadData(request, part, sizeof part, &size) && size;) answer.append(part, size);
  }
  for (const HINTERNET h : {request, host, session})
    if (h) WinHttpCloseHandle(h);
  const size_t at = answer.find(kPage);  // the first is that of the release
  if (at == std::string::npos) return {};
  const size_t from = at + sizeof kPage - 1;
  const std::wstring page = idw::to_wide(answer.substr(from, answer.find('"', from) - from));
  return page.starts_with(L"https://github.com/") && page.find(kTag) != std::wstring::npos ? page : L"";
}
// GitHub's mark, black.
HICON github_mark(int size) {
  constexpr float kCurves[][6] = {  // each from the end of the one before, on a square of 16
      {-4.42f, 0, -8, 3.58f, -8, 8},
      {0, 3.54f, 2.29f, 6.53f, 5.47f, 7.59f},
      {.4f, .07f, .55f, -.17f, .55f, -.38f},
      {0, -.19f, -.01f, -.82f, -.01f, -1.49f},
      {-2.01f, .37f, -2.53f, -.49f, -2.69f, -.94f},
      {-.09f, -.23f, -.48f, -.94f, -.82f, -1.13f},
      {-.28f, -.15f, -.68f, -.52f, -.01f, -.53f},
      {.63f, -.01f, 1.08f, .58f, 1.23f, .82f},
      {.72f, 1.21f, 1.87f, .87f, 2.33f, .66f},
      {.07f, -.52f, .28f, -.87f, .51f, -1.07f},
      {-1.78f, -.2f, -3.64f, -.89f, -3.64f, -3.95f},
      {0, -.87f, .31f, -1.59f, .82f, -2.15f},
      {-.08f, -.2f, -.36f, -1.02f, .08f, -2.12f},
      {0, 0, .67f, -.21f, 2.2f, .82f},
      {.64f, -.18f, 1.32f, -.27f, 2, -.27f},
      {.68f, 0, 1.36f, .09f, 2, .27f},
      {1.53f, -1.04f, 2.2f, -.82f, 2.2f, -.82f},
      {.44f, 1.1f, .16f, 1.92f, .08f, 2.12f},
      {.51f, .56f, .82f, 1.27f, .82f, 2.15f},
      {0, 3.07f, -1.87f, 3.75f, -3.65f, 3.95f},
      {.29f, .25f, .54f, .73f, .54f, 1.48f},
      {0, 1.07f, -.01f, 1.93f, -.01f, 2.2f},
      {0, .21f, .15f, .46f, .55f, .38f},
      {3.16f, -1.06f, 5.45f, -4.05f, 5.45f, -7.59f},
      {0, -4.42f, -3.58f, -8, -8, -8},
  };
  Gdiplus::GraphicsPath path;
  float x = 8, y = 0;
  for (const auto& c : kCurves) {
    path.AddBezier(x, y, x + c[0], y + c[1], x + c[2], y + c[3], x + c[4], y + c[5]);
    x += c[4];
    y += c[5];
  }
  Gdiplus::Bitmap bitmap(size, size, PixelFormat32bppARGB);
  Gdiplus::Graphics g(&bitmap);
  g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
  g.ScaleTransform(static_cast<float>(size) / 16, static_cast<float>(size) / 16);
  const Gdiplus::SolidBrush brush(Gdiplus::Color(255, 0, 0, 0));
  g.FillPath(&brush, &path);
  HICON icon = nullptr;
  bitmap.GetHICON(&icon);
  return icon;
}
void copy_text(HWND owner, const std::wstring& text) {
  const size_t size = (text.size() + 1) * sizeof(wchar_t);
  const HGLOBAL memory = GlobalAlloc(GMEM_MOVEABLE, size);
  if (!memory) return;
  memcpy(GlobalLock(memory), text.c_str(), size);
  GlobalUnlock(memory);
  bool given = false;
  if (OpenClipboard(owner)) {
    given = EmptyClipboard() && SetClipboardData(CF_UNICODETEXT, memory);
    CloseClipboard();
  }
  if (!given) GlobalFree(memory);
}

constexpr wchar_t kProject[] = L"https://github.com/git9976/iBolo64";
std::wstring g_newer;  // the page of a newer release that was found
INT_PTR CALLBACK about_box(HWND box, UINT message, WPARAM w, LPARAM l) {
  constexpr UINT kChecked = WM_APP;
  switch (message) {
    case WM_INITDIALOG:
      g_newer.clear();
      SetWindowTextW(box, say(t::kAbout));
      SendDlgItemMessageW(box, kAboutIcon, STM_SETICON, reinterpret_cast<WPARAM>(g_icon), 0);
      SetDlgItemTextW(box, kAboutName, L"iBolo64");
      SendDlgItemMessageW(box, kAboutName, WM_SETFONT, reinterpret_cast<WPARAM>(g_big), TRUE);
      SetDlgItemTextW(box, kAboutVersion, fill(t::kVersion, {IBOLO64_VERSION}).c_str());
      SetDlgItemTextW(box, kAboutCheck, say(t::kCheckUpdate));
      SetDlgItemTextW(box, kAboutStar, say(t::kAskStar));
      SendDlgItemMessageW(box, kAboutMark, STM_SETICON, static_cast<WPARAM>(l), 0);
      SetDlgItemTextW(box, kAboutLink, L"<a>github.com/git9976/iBolo64</a>");
      return TRUE;
    case kChecked: {
      const std::unique_ptr<std::wstring> page(reinterpret_cast<std::wstring*>(l));
      const LPARAM version = page->empty() ? 0 : version_in(page->substr(page->find(kTag) + std::size(kTag) - 1));
      if (version > version_in(IBOLO64_VERSION)) g_newer = *page;
      SetDlgItemTextW(box, kAboutFound, !version ? say(t::kCheckFailed) : !g_newer.empty() ? fill(t::kNewVersion, {version_text(version)}).c_str() : say(t::kUpToDate));
      if (!g_newer.empty()) SetDlgItemTextW(box, kAboutCheck, say(t::kGetUpdate));
      EnableWindow(GetDlgItem(box, kAboutCheck), TRUE);
      return TRUE;
    }
    case WM_COMMAND:
      if (LOWORD(w) == kAboutCheck && g_newer.empty()) {
        SetDlgItemTextW(box, kAboutFound, say(t::kCheckingUpdate));
        SetFocus(GetDlgItem(box, kAboutLink));
        EnableWindow(GetDlgItem(box, kAboutCheck), FALSE);
        std::thread([box] {
          auto page = std::make_unique<std::wstring>(latest_release());
          if (PostMessageW(box, kChecked, 0, reinterpret_cast<LPARAM>(page.get()))) page.release();
        }).detach();
        return TRUE;
      }
      if (LOWORD(w) != kAboutCheck && LOWORD(w) != kAboutMark && LOWORD(w) != IDCANCEL) return FALSE;
      EndDialog(box, LOWORD(w));
      return TRUE;
    case WM_NOTIFY: {
      const auto& what = *reinterpret_cast<const NMHDR*>(l);
      if (what.idFrom != kAboutLink || (what.code != NM_CLICK && what.code != NM_RETURN)) return FALSE;
      EndDialog(box, kAboutLink);
      return TRUE;
    }
    case WM_CONTEXTMENU: {
      const HWND link = GetDlgItem(box, kAboutLink);
      if (reinterpret_cast<HWND>(w) != link) return FALSE;
      POINT at{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
      if (l == -1) {  // from the keyboard
        at = {px(10), px(10)};
        ClientToScreen(link, &at);
      }
      const HMENU menu = CreatePopupMenu();
      AppendMenuW(menu, MF_STRING, kAboutLink, say(t::kCopyLink));
      if (TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, box, nullptr) == kAboutLink) copy_text(box, kProject);
      DestroyMenu(menu);
      return TRUE;
    }
  }
  return FALSE;
}
void show_about() {
  const INITCOMMONCONTROLSEX links{sizeof links, ICC_LINK_CLASS};
  InitCommonControlsEx(&links);
  const HICON mark = github_mark(px(16));
  const INT_PTR pressed = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(kAboutBox), g_window, about_box, reinterpret_cast<LPARAM>(mark));
  if (mark) DestroyIcon(mark);
  if (pressed != kAboutCheck && pressed != kAboutMark && pressed != kAboutLink) return;
  const std::wstring page = pressed == kAboutCheck ? g_newer : kProject;
  if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_window, L"open", page.c_str(), nullptr, nullptr, SW_SHOWNORMAL)) <= 32) tell(say(t::kNoBrowser), true);
}
void press(int id) {
  if (id == kMessage && !g_shown_file.empty()) return show_file(g_shown_file);
  if (id == kImport && !g_import_busy) return give(choose(true));
  if (id == kImport) {
    if (confirmed(say(t::kAskCancelImport), say(t::kCancelImport), say(t::kAskCancelImportMore), say(t::kKeepImporting)) && g_importing) {
      g_cancelled = true;
      TerminateProcess(g_importing, 1);
    }
    return;
  }
  if (id == kInterface) return choose_interface();
  if (id == kTabIos || id == kTabMac) return choose_tab(id == kTabMac);
  if (id == kDownload) return download_firmware();
  if (id == kAbout) return show_about();
  if (!g_working.empty()) return;
  switch (id) {
    case kStart: {
      std::error_code error;  // no log yet: it never started
      if (g_mac && !fs::exists(here().log, error)) ask(say(t::kMacFirstStart), say(t::kMacFirstStartMore), {{IDOK, L"OK"}});
      return work(say(t::kStarting), start);
    }
    case kStop:
      if (confirmed(named(say(t::kAskShutDown)).c_str(), say(t::kShutDown), named(say(t::kUnsavedIsLost)).c_str())) work(say(t::kShuttingDown), stop);
      return;
    case kRestart:
      if (confirmed(named(say(t::kAskRestart)).c_str(), say(t::kRestart), named(say(t::kUnsavedIsLost)).c_str())) work(say(t::kRestarting), restart);
      return;
    case kInstall: return give(choose(false));
    case kFolderOfAll: return choose_folder();
    case kMemory: return choose_memory();
    case kRefresh: return choose_refresh();
    case kLanguage: return choose_language();
    case kSerial: return choose_serial();
    case kCamera: return switch_camera();
    case kMicrophone: return switch_microphone();
    case kSound: return switch_sound();
    case kGraphics: return switch_graphics();
    case kShot: return work(say(t::kShooting), shoot);
    case kClean: return work(say(t::kCleaning), clean);
    case kResolution: return choose_resolution();
    case kPointer: return choose_pointer();
    case kScale: return choose_scale();
    case kKeyboard: return choose_keyboard();
    case kSip: return choose_sip();
    case kGlass: return choose_glass();
    case kFullScreen: return choose_full_screen();
    case kFolder: {
      if (g_mac) {
        std::error_code error;
        const fs::path downloads = downloads_of_mac();
        fs::create_directories(idw::any_length(downloads), error);
        ShellExecuteW(g_window, L"open", downloads.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        return;
      }
      std::wstring said, wrong;
      if (!idw::share::command(here().root, {L"open"}, &said, &wrong)) tell(explain(idw::to_utf8(wrong)), true);
      return;
    }
  }
}

LRESULT CALLBACK button_proc(HWND window, UINT message, WPARAM w, LPARAM l, UINT_PTR, DWORD_PTR) {
  if (message == WM_MOUSEMOVE && g_hovered != window) {
    g_hovered = window;
    TRACKMOUSEEVENT track{sizeof track, TME_LEAVE, window, 0};
    TrackMouseEvent(&track);
    InvalidateRect(window, nullptr, FALSE);
  } else if (message == WM_MOUSELEAVE && g_hovered == window) {
    g_hovered = nullptr;
    InvalidateRect(window, nullptr, FALSE);
  } else if (message == WM_ERASEBKGND) {
    return 1;
  }
  return DefSubclassProc(window, message, w, l);
}

LRESULT CALLBACK handle(HWND window, UINT message, WPARAM w, LPARAM l) {
  switch (message) {
    case WM_CREATE: {
      g_window = window;
      const auto add = [&](const wchar_t* kind, DWORD style, Id id) {
        return CreateWindowW(kind, L"", WS_CHILD | style, 0, 0, 0, 0, window, reinterpret_cast<HMENU>(static_cast<INT_PTR>(id)), nullptr, nullptr);
      };
      add(L"STATIC", WS_VISIBLE | SS_OWNERDRAW, kStatus);
      add(L"LISTBOX", WS_VISIBLE | WS_TABSTOP | WS_VSCROLL | LBS_OWNERDRAWFIXED | LBS_HASSTRINGS | LBS_NOTIFY | LBS_NOINTEGRALHEIGHT, kSystems);
      for (const Id id : {kDownload, kTabIos, kTabMac, kImport, kFolderOfAll, kResolution, kPointer, kSip, kScale, kKeyboard, kGlass, kFullScreen, kStart, kRestart, kStop, kInstall, kFolder, kShot, kMemory, kRefresh, kLanguage, kSerial, kGraphics, kClean, kCamera, kMicrophone, kSound, kAbout, kInterface})
        SetWindowSubclass(add(L"BUTTON", WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, id), button_proc, 0, 0);
      add(L"STATIC", WS_VISIBLE | SS_OWNERDRAW | SS_NOTIFY, kMessage);
      add(L"STATIC", SS_OWNERDRAW, kImportShown);
      label();
      DragAcceptFiles(window, TRUE);
      apply_theme();
      return 0;
    }
    case kLooked: {
      const std::unique_ptr<Look> seen(reinterpret_cast<Look*>(l));
      if (seen->of != here().root.parent_path().filename().wstring()) return 0;  // of the one chosen before
      g_look = *seen;
      g_looked = true;
      refresh();
      return 0;
    }
    case kFinished: {
      const std::unique_ptr<Result> result(reinterpret_cast<Result*>(l));
      g_working.clear();
      g_deleting.clear();
      g_look = result->look;
      tell(result->text, !result->done, result->file);
      refresh();
      return 0;
    }
    case kImportStep: {
      if (w) {
        g_importing = reinterpret_cast<HANDLE>(w);
        SetWindowTextW(item(kImport), say(t::kCancelImport));
        ShowWindow(item(kImportShown), SW_SHOW);
        tell(say(t::kImportTime));
      } else {
        const std::unique_ptr<ImportStep> step(reinterpret_cast<ImportStep*>(l));
        g_import_text = step->text;
        g_import_percent = step->percent;
      }
      SetWindowTextW(item(kImportShown), g_import_text.c_str());
      InvalidateRect(item(kImportShown), nullptr, FALSE);
      SetEvent(g_look_now);
      return 0;
    }
    case kImportEnded: {
      const std::unique_ptr<Imported> ended(reinterpret_cast<Imported*>(l));
      if (g_importing) CloseHandle(g_importing);
      g_importing = nullptr;
      g_import_busy = false;
      SetWindowTextW(item(kImport), say(t::kImport));
      ShowWindow(item(kImportShown), SW_HIDE);
      // To the new system: when it is of the other tab, or the first one of this.
      if (ended->done && !g_one_root && g_working.empty()) {
        const bool mac = idw::systems::is_mac(idw::systems::folder(here().home) / ended->name / L"root");
        if (mac != g_mac || !g_look.has_root) {
          {
            const std::lock_guard hold(g_places_lock);
            g_last[mac] = ended->name;
          }
          show_tab(mac);
        }
      }
      tell(g_cancelled ? say(t::kImportCancelled) : ended->text, !ended->done && !g_cancelled);
      SetEvent(g_look_now);
      if (!g_cancelled && GetForegroundWindow() != window) FlashWindow(window, TRUE);
      return 0;
    }
    case WM_MEASUREITEM: reinterpret_cast<MEASUREITEMSTRUCT*>(l)->itemHeight = static_cast<UINT>(px(kRow)); return TRUE;
    case WM_CTLCOLORLISTBOX: {
      static HBRUSH brush;
      if (brush) DeleteObject(brush);
      brush = CreateSolidBrush(g_colors.card);
      return reinterpret_cast<LRESULT>(brush);
    }
    case WM_CONTEXTMENU: {
      const HWND list = item(kSystems);
      if (reinterpret_cast<HWND>(w) != list) break;
      POINT at{GET_X_LPARAM(l), GET_Y_LPARAM(l)};
      int index = ListBox_GetCurSel(list);
      if (l == -1) {  // from the keyboard
        at = {px(40), px(20)};
        ClientToScreen(list, &at);
      } else {
        POINT in = at;
        ScreenToClient(list, &in);
        const LRESULT hit = SendMessageW(list, LB_ITEMFROMPOINT, 0, MAKELPARAM(in.x, in.y));
        index = HIWORD(hit) ? -1 : LOWORD(hit);
      }
      if (index < 0 || index >= static_cast<int>(g_look.systems.size())) return 0;
      const Look::Row s = g_look.systems[static_cast<size_t>(index)];
      const bool used = s.runs || (!s.complete && g_import_busy);
      const HMENU menu = CreatePopupMenu();
      AppendMenuW(menu, MF_STRING, kShowPlace, say(t::kShowInExplorer));
      AppendMenuW(menu, MF_STRING | (used ? MF_GRAYED : 0), kDeleteSystem, say(t::kDeleteSystem));
      const int picked = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_RIGHTBUTTON, at.x, at.y, 0, window, nullptr);
      DestroyMenu(menu);
      if (picked == kShowPlace) show_file(s.directory);
      if (picked == kDeleteSystem && ask(fill(t::kAskDelete, {s.name}).c_str(), say(t::kAskDeleteMore), {{IDOK, say(t::kDelete)}, {IDCANCEL, say(t::kCancel)}}, IDCANCEL) == IDOK) {
        g_deleting = s.name;
        work(say(t::kDeleting), [name = s.name] { return erase(name); });
      }
      return 0;
    }
    case WM_COMMAND:
      if (LOWORD(w) == kSystems) {
        if (HIWORD(w) == LBN_SELCHANGE) {
          choose_system(ListBox_GetCurSel(item(kSystems)));
          show_systems();
        }
        return 0;
      }
      if (LOWORD(w) == IDOK) {
        const HWND focus = GetFocus();
        if (focus && focus != window && focus != item(kSystems)) SendMessageW(focus, BM_CLICK, 0, 0);
      } else if (HIWORD(w) == BN_CLICKED) {  // the same number as STN_CLICKED
        press(LOWORD(w));
      }
      return 0;
    case WM_DRAWITEM: draw_item(*reinterpret_cast<const DRAWITEMSTRUCT*>(l)); return TRUE;
    case WM_SETCURSOR:
      if (reinterpret_cast<HWND>(w) == item(kMessage) && !g_shown_file.empty()) {
        SetCursor(LoadCursorW(nullptr, IDC_HAND));
        return TRUE;
      }
      break;
    case WM_DROPFILES: {
      const auto drop = reinterpret_cast<HDROP>(w);
      Files files(DragQueryFileW(drop, 0xFFFFFFFF, nullptr, 0));
      for (UINT i = 0; i < files.size(); ++i) {
        files[i].resize(DragQueryFileW(drop, i, nullptr, 0));
        DragQueryFileW(drop, i, files[i].data(), static_cast<UINT>(files[i].size()) + 1);
      }
      DragFinish(drop);
      SetForegroundWindow(window);
      give(files);
      return 0;
    }
    case WM_COPYDATA: {  // files, from another start of this program
      const auto* data = reinterpret_cast<const COPYDATASTRUCT*>(l);
      const std::wstring all(static_cast<const wchar_t*>(data->lpData), data->cbData / sizeof(wchar_t));
      Files files;
      for (size_t from = 0, end; (end = all.find(L'\n', from)) != std::wstring::npos; from = end + 1) files.push_back(all.substr(from, end - from));
      give(files);
      return TRUE;
    }
    case WM_SIZE:
      if (w != SIZE_MINIMIZED) SetEvent(g_look_now);
      return 0;
    case WM_DPICHANGED: {
      g_dpi = HIWORD(w);
      make_fonts();
      const RECT& r = *reinterpret_cast<const RECT*>(l);
      SetWindowPos(window, nullptr, r.left, r.top, r.right - r.left, r.bottom - r.top, SWP_NOZORDER | SWP_NOACTIVATE);
      lay_out();
      redraw();
      return 0;
    }
    case WM_SETTINGCHANGE:
      apply_theme();
      redraw();
      return 0;
    case WM_ERASEBKGND: return 1;
    case WM_PAINT: paint(); return 0;
    case WM_CLOSE:
      // Half a start or an installation cut off would leave a mess.
      if (!g_working.empty() || g_import_busy) {
        tell(say(g_import_busy ? t::kCloseAfterImport : t::kCloseAfterWork), true);
        return 0;
      }
      DestroyWindow(window);
      return 0;
    case WM_DESTROY: PostQuitMessage(0); return 0;
  }
  return DefWindowProcW(window, message, w, l);
}

}  // namespace

int WINAPI wWinMain(HINSTANCE instance, HINSTANCE, wchar_t*, int show) {
  int count;
  wchar_t** all = CommandLineToArgvW(GetCommandLineW(), &count);
  Files files(all + 1, all + count);
  LocalFree(all);
  std::error_code error;
  if (files.size() >= 2 && files[0] == L"--root") {
    g_one_root = true;
    g_places.set_root(files[1]);
    g_mac = idw::systems::is_mac(g_places.root);
    files.erase(files.begin(), files.begin() + 2);
  } else {
    fs::create_directories(g_places.home, error);
    // The tab of the system used last, or else of one that is there.
    const auto all = idw::systems::all(g_places.home);
    const std::wstring name = idw::systems::current(g_places.home);
    auto found = std::find_if(all.begin(), all.end(), [&](const auto& s) { return !_wcsicmp(s.name.c_str(), name.c_str()); });
    if (found == all.end()) found = std::find_if(all.begin(), all.end(), [](const auto& s) { return s.complete; });
    g_mac = found != all.end() && found->mac;
    find_system();
  }
  for (std::wstring& f : files) f = fs::absolute(f, error).wstring();

  // One window for the systems, and for each root that was named.
  const std::wstring pipe = idw::control_link::pipe_name((g_one_root ? g_places.root : g_places.home).c_str());
  const std::wstring name = L"iBolo64Control" + pipe.substr(std::min(pipe.size(), pipe.find_last_of(L'-')));
  if (const HWND other = FindWindowW(name.c_str(), nullptr)) {
    if (IsIconic(other)) ShowWindow(other, SW_RESTORE);
    SetForegroundWindow(other);
    std::wstring lines;
    for (const std::wstring& f : files) lines += f + L'\n';
    COPYDATASTRUCT data{0, static_cast<DWORD>(lines.size() * sizeof(wchar_t)), lines.data()};
    if (!files.empty()) SendMessageW(other, WM_COPYDATA, 0, reinterpret_cast<LPARAM>(&data));
    return 0;
  }

  speak();
  CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
  ULONG_PTR drawing;
  const Gdiplus::GdiplusStartupInput input;
  Gdiplus::GdiplusStartup(&drawing, &input, nullptr);
  g_look_now = CreateEventW(nullptr, FALSE, FALSE, nullptr);

  WNDCLASSW kind{};
  kind.lpfnWndProc = handle;
  kind.hInstance = instance;
  kind.hCursor = LoadCursorW(nullptr, IDC_ARROW);
  kind.hIcon = LoadIconW(instance, MAKEINTRESOURCEW(1));
  kind.lpszClassName = name.c_str();
  RegisterClassW(&kind);
  CreateWindowExW(0, kind.lpszClassName, L"", kStyle, CW_USEDEFAULT, CW_USEDEFAULT, 0, 0, nullptr, nullptr, instance, nullptr);
  if (!g_window) return 1;
  g_dpi = static_cast<int>(GetDpiForWindow(g_window));
  make_fonts();
  size_window();
  lay_out();
  refresh();
  ShowWindow(g_window, show);
  std::thread(keep_looking).detach();
  give(files);
  warn_of_mac_memory();  // the window may open on that tab

  for (MSG m; GetMessageW(&m, nullptr, 0, 0) > 0;) {
    if (IsDialogMessageW(g_window, &m)) continue;
    TranslateMessage(&m);
    DispatchMessageW(&m);
  }
  return 0;
}
