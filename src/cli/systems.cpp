// SPDX-License-Identifier: GPL-3.0-or-later

#include "cli/systems.h"

#include <winioctl.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>

#include "base/mac_choice.h"
#include "base/memory_choice.h"

namespace idw::systems {
namespace {

namespace fs = std::filesystem;

constexpr wchar_t kFirst[] = L"ios";
constexpr wchar_t kImporting[] = L"importing";  // holds the number of the process that imports
// Marks a system as a Mac's from the start of its import, when its root does not say so yet.
constexpr wchar_t kMacMark[] = L"macos";
constexpr wchar_t kMacBundle[] = L"reims-graphics-mac.bundle";
constexpr wchar_t kBundle[] = L"reims-graphics.bundle";

constexpr wchar_t kUsual[] = L"instances";
// The encrypted parts of the firmware, as in iDroid's tools/fwprep/install.go.
// The system and the cryptex of iOS, then those of macOS.
constexpr const wchar_t* kArchives[][2] = {{L"141-10327-223.dmg.aea", L"141-09773-235.dmg.aea"},
                                           {L"141-12228-174.dmg.aea", L"141-12293-176.dmg.aea"}};

fs::path chosen(const fs::path& home) { return home / L"current-system"; }
fs::path elsewhere(const fs::path& home) { return home / L"instances-folder"; }  // holds the folder that the user named

std::string contents(const fs::path& file) {
  std::ifstream in(file, std::ios::binary);
  return {std::istreambuf_iterator<char>(in), {}};
}
std::string value_of(const std::string& plist, const std::string& key) {
  constexpr char kOpen[] = "<string>";
  size_t from = plist.find("<key>" + key + "</key>");
  if (from == std::string::npos || (from = plist.find(kOpen, from)) == std::string::npos) return {};
  from += sizeof kOpen - 1;
  return plist.substr(from, plist.find('<', from) - from);
}

// `line` is told what the program says, line by line. Without `input` it reads nothing.
bool run(const fs::path& program, const std::vector<std::wstring>& words, HANDLE input, const fs::path& log,
         const std::function<void(const std::string&)>& line) {
  std::wstring command = quoted(program);
  for (const std::wstring& w : words) command += L" " + quoted(w);
  SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
  HANDLE read, write;
  if (!CreatePipe(&read, &write, &inherited, 0)) return false;
  SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
  const HANDLE errors = CreateFileW(log.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_ALWAYS, 0, nullptr);
  const HANDLE nothing = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherited, OPEN_EXISTING, 0, nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof startup;
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdInput = input ? input : nothing;
  startup.hStdOutput = write;
  startup.hStdError = errors;
  PROCESS_INFORMATION process;
  const bool made = CreateProcessW(program.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
  CloseHandle(write);
  CloseHandle(nothing);
  if (errors != INVALID_HANDLE_VALUE) CloseHandle(errors);
  DWORD code = 1;
  if (made) {
    std::string held;
    char part[4096];
    for (DWORD size; ReadFile(read, part, sizeof part, &size, nullptr) && size;) {
      held.append(part, size);
      for (size_t end; (end = held.find('\n')) != std::string::npos; held.erase(0, end + 1)) line(held.substr(0, end));
    }
    if (!held.empty()) line(held);
    WaitForSingleObject(process.hProcess, INFINITE);
    GetExitCodeProcess(process.hProcess, &code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
  }
  CloseHandle(read);
  return made && !code;
}

// The phone's disk, a sparse file that the system's own newfs_apfs formats.
bool make_disk(const fs::path& ikernel, const System& system, const fs::path& log) {
  constexpr LONGLONG kSize = 128ll << 30;
  constexpr LONG kMagicAt = 32;
  constexpr char kMagic[] = {'N', 'X', 'S', 'B'};
  const fs::path image = system.directory / L"disks" / L"disk0s1";
  std::error_code error;
  fs::create_directories(image.parent_path(), error);
  const HANDLE file = CreateFileW(image.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD done;
  LARGE_INTEGER size;
  size.QuadPart = kSize;
  const bool sized = DeviceIoControl(file, FSCTL_SET_SPARSE, nullptr, 0, nullptr, 0, &done, nullptr) &&
                     SetFilePointerEx(file, size, nullptr, FILE_BEGIN) && SetEndOfFile(file);
  CloseHandle(file);
  if (!sized) return false;
  run(ikernel, {L"--no-window", L"--root", system.root().wstring(), L"/sbin/newfs_apfs", L"-C", L"-v", L"System", L"/dev/disk0s1"}, nullptr, log,
      [&](const std::string& said) { std::ofstream(log, std::ios::binary | std::ios::app) << said << '\n'; });
  char magic[sizeof kMagic]{};
  std::ifstream(image, std::ios::binary).seekg(kMagicAt).read(magic, sizeof magic);
  return !memcmp(magic, kMagic, sizeof magic);
}

// iOS and macOS draw with the graphics card through this driver, which is not part of the
// firmware. Each has its own.
bool add_graphics(const Places& places, const System& system) {
  const fs::path within = fs::path(L"System") / L"Library" / L"Extensions" / kBundle;
  std::vector<fs::path> sources{places.part(system.mac ? kMacBundle : kBundle)};
  for (const System& s : all(places.home))
    if (s.mac == system.mac && s.name != system.name) sources.push_back(s.root() / within);
  std::error_code error;
  for (const fs::path& from : sources) {
    if (!fs::is_directory(from, error)) continue;
    fs::copy(from, system.root() / within, fs::copy_options::recursive, error);
    return !error;
  }
  return false;
}

bool is_name(const std::wstring& name) {
  return !name.empty() && name.size() <= 60 && name.find_first_of(L"<>:\"/\\|?*") == std::wstring::npos && name.front() != L'.' &&
         name.front() != L' ' && name.back() != L'.' && name.back() != L' ' && std::all_of(name.begin(), name.end(), [](wchar_t c) { return c >= 0x20; });
}
// Puts iDroid's programs in macOS before each start, as its app does.
bool add_mac_parts(const Places& places, const System& system) {
  std::error_code error;
  bool all_there = true;
  const fs::path daemons = places.part(L"daemons-mac");
  if (fs::is_directory(daemons, error)) {
    fs::create_directories(any_length(system.root() / L"usr\\libexec"), error);
    fs::copy(daemons, any_length(system.root() / L"usr\\libexec"), fs::copy_options::overwrite_existing | fs::copy_options::recursive, error);
    all_there = !error;
  } else {
    all_there = false;
  }
  return all_there;
}

// A Mac's firmware: the folder with the files of one, or the IPSW for all of Apple's Macs.
bool is_mac_firmware(const fs::path& source) {
  constexpr uintmax_t kUniversal = 25595954706ull;  // of macOS 27.2.1 (26B131)
  std::error_code error;
  if (fs::is_directory(source, error)) return fs::exists(source / L"DeviceTree.j313ap.im4p", error);
  if (!_wcsnicmp(source.filename().c_str(), L"UniversalMac", 12)) return true;
  return fs::file_size(source, error) == kUniversal && !error;
}

// "iPhone14,7_27.2.1_24B156_Restore" is "iOS-27.2.1", "UniversalMac_27.2.1_26B131_Restore" is
// "macOS-27.2.1".
std::wstring fitting_name(const fs::path& source, bool mac) {
  std::wstring stem = source.has_extension() ? source.stem().wstring() : L"";
  const size_t from = stem.find(L'_'), to = from == std::wstring::npos ? from : stem.find(L'_', from + 1);
  const std::wstring version = to == std::wstring::npos ? L"" : stem.substr(from + 1, to - from - 1);
  const bool good = !version.empty() && version.find_first_not_of(L"0123456789.") == std::wstring::npos;
  const std::wstring system = mac ? L"macOS" : L"iOS";
  return good ? system + L"-" + version : system;
}

fs::path kept_key(const fs::path& directory, const wchar_t* archive) { return directory / (std::wstring(archive) + L".pem"); }
fs::path used_key(const fs::path& work, const wchar_t* archive) { return work / (std::wstring(archive) + L".key"); }
bool is_key(const fs::path& file) {
  constexpr uintmax_t kMost = 4096;
  std::error_code error;
  return fs::is_regular_file(file, error) && fs::file_size(file, error) <= kMost && contents(file).find("PRIVATE KEY-----") != std::string::npos;
}
// Puts the keys that are there where fwprep looks first. It asks Apple for one that does not fit.
void bring_keys(const fs::path& home, const fs::path& beside, const fs::path& work) {
  std::error_code error;
  fs::create_directories(work, error);
  for (const auto& firmware : kArchives)
    for (const wchar_t* archive : firmware)
      for (const fs::path& directory : {keys(home), beside})
        if (is_key(kept_key(directory, archive)) && fs::copy_file(kept_key(directory, archive), used_key(work, archive), fs::copy_options::skip_existing, error)) break;
}
// Of an archive that was opened with it.
void keep_key(const fs::path& home, const fs::path& work, const wchar_t* archive) {
  std::error_code error;
  if (!is_key(used_key(work, archive))) return;
  fs::create_directories(keys(home), error);
  fs::copy_file(used_key(work, archive), kept_key(keys(home), archive), fs::copy_options::overwrite_existing, error);
}

// The mark of an import that goes on is the last to go: what is left can be told from a system.
bool clear_away(const fs::path& place, uint64_t* freed = nullptr) {
  const DWORD kind = GetFileAttributesW(place.c_str());
  if (kind == INVALID_FILE_ATTRIBUTES) return true;
  bool all = true;
  if ((kind & FILE_ATTRIBUTE_DIRECTORY) && !(kind & FILE_ATTRIBUTE_REPARSE_POINT)) {
    std::vector<fs::path> within;
    WIN32_FIND_DATAW found;
    const HANDLE search = FindFirstFileExW((place / L"*").c_str(), FindExInfoBasic, &found, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);
    if (search != INVALID_HANDLE_VALUE) {
      do {
        const std::wstring name = found.cFileName;
        if (name != L"." && name != L"..") within.push_back(place / name);
      } while (FindNextFileW(search, &found));
      FindClose(search);
    }
    std::stable_partition(within.begin(), within.end(), [](const fs::path& p) { return p.filename() != kImporting; });
    for (const fs::path& p : within)
      if (all || p.filename() != kImporting) all &= clear_away(p, freed);
    if (!all) return false;
  }
  // Read-only files go, too, and those that a program just ended still holds.
  const HANDLE handle = CreateFileW(place.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  struct {
    DWORD flags;
  } how{0x1 | 0x2 | 0x10};  // FILE_DISPOSITION_DELETE, _POSIX_SEMANTICS, _IGNORE_READONLY_ATTRIBUTE
  constexpr auto kDispositionEx = static_cast<FILE_INFO_BY_HANDLE_CLASS>(21);
  FILE_STANDARD_INFO size{};
  GetFileInformationByHandleEx(handle, FileStandardInfo, &size, sizeof size);
  const bool gone = SetFileInformationByHandle(handle, kDispositionEx, &how, sizeof how);
  if (gone && freed && size.NumberOfLinks <= 1) *freed += static_cast<uint64_t>(size.AllocationSize.QuadPart);
  CloseHandle(handle);
  return gone;
}
bool clear_system(const fs::path& directory) {
  constexpr int kTries = 10;
  for (int i = 0; i < kTries; ++i) {
    if (clear_away(any_length(directory))) return true;
    Sleep(300);
  }
  return false;
}
// Whether the process that the mark names still imports it.
bool imports(const System& system) {
  const HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, strtoul(contents(system.directory / kImporting).c_str(), nullptr, 10));
  if (!process) return false;
  wchar_t program[MAX_PATH]{};
  DWORD size = MAX_PATH, code = 0;
  const bool there = GetExitCodeProcess(process, &code) && code == STILL_ACTIVE && QueryFullProcessImageNameW(process, 0, program, &size);
  CloseHandle(process);
  return there && !_wcsicmp(fs::path(program).filename().c_str(), L"ibolo64.exe");
}

// Its volume, "C:\", of a place that need not be there yet.
std::wstring drive_of(const fs::path& place) {
  std::error_code error;
  wchar_t out[MAX_PATH]{};
  GetVolumePathNameW(fs::absolute(place, error).c_str(), out, MAX_PATH);
  return out;
}
// iOS needs sparse files and links, and Windows may keep programs it does not know out of a folder.
bool can_hold(const fs::path& place, std::string* wrong) {
  std::error_code error;
  fs::create_directories(place, error);
  DWORD can = 0;
  constexpr DWORD kNeeded = FILE_SUPPORTS_SPARSE_FILES | FILE_SUPPORTS_REPARSE_POINTS | FILE_NAMED_STREAMS;
  if (GetVolumeInformationW(drive_of(place).c_str(), nullptr, 0, nullptr, nullptr, &can, nullptr, 0) && (can & kNeeded) != kNeeded) {
    *wrong = "this drive is not NTFS: " + to_utf8(place.wstring());
    return false;
  }
  const fs::path trial = place / (L".ibolo64-" + std::to_wstring(GetCurrentProcessId()));
  if (fs::create_directory(trial, error) && fs::remove(trial, error)) return true;
  *wrong = "cannot write to " + to_utf8(place.wstring());
  return false;
}
bool move_all(const std::vector<System>& systems, const fs::path& to, std::string* wrong) {
  for (const System& s : systems) {
    std::error_code error;
    if (runs(s) || !s.complete) {
      *wrong = to_utf8(s.name) + (s.complete ? " runs: shut it down first" : " is not complete");
      return false;
    }
    if (fs::exists(to / s.name, error)) {
      *wrong = "there is a system of this name: " + to_utf8((to / s.name).wstring());
      return false;
    }
  }
  for (size_t i = 0; i < systems.size(); ++i) {
    if (MoveFileExW(any_length(systems[i].directory).c_str(), any_length(to / systems[i].name).c_str(), MOVEFILE_WRITE_THROUGH)) continue;
    *wrong = to_utf8(systems[i].name) + " cannot be moved (error " + std::to_string(GetLastError()) + ")";
    while (i--) MoveFileExW(any_length(to / systems[i].name).c_str(), any_length(systems[i].directory).c_str(), MOVEFILE_WRITE_THROUGH);
    return false;
  }
  return true;
}

}  // namespace

fs::path folder(const fs::path& home) {
  const fs::path named = to_wide(contents(elsewhere(home)));
  return named.is_absolute() ? named : home / kUsual;
}
bool same_drive(const fs::path& a, const fs::path& b) { return !_wcsicmp(drive_of(a).c_str(), drive_of(b).c_str()); }
bool set_folder(const fs::path& home, const fs::path& to, bool move, std::string* wrong) {
  std::error_code error;
  const fs::path before = folder(home), usual = home / kUsual;
  const fs::path after = to.empty() ? usual : fs::absolute(to, error).lexically_normal();
  if (!can_hold(after, wrong)) return false;
  if (fs::equivalent(before, after, error)) move = false;
  if (move && !same_drive(before, after)) {
    *wrong = "the systems cannot be moved to another drive";
    return false;
  }
  const std::vector<System> systems = move ? all(home) : std::vector<System>{};
  if (!move_all(systems, after, wrong)) return false;
  fs::create_directories(home, error);
  bool kept;
  if (fs::equivalent(after, usual, error)) {
    fs::remove(elsewhere(home), error);
    kept = !fs::exists(elsewhere(home), error);
  } else {
    std::ofstream out(elsewhere(home), std::ios::binary | std::ios::trunc);
    kept = static_cast<bool>(out << to_utf8(after.wstring()) << std::flush);
  }
  if (kept) return true;
  *wrong = "cannot write " + to_utf8(elsewhere(home).wstring());
  for (const System& s : systems) MoveFileExW(any_length(after / s.name).c_str(), any_length(s.directory).c_str(), MOVEFILE_WRITE_THROUGH);
  return false;
}

std::vector<System> all(const fs::path& home) {
  std::vector<System> out;
  std::error_code error;
  for (const auto& entry : fs::directory_iterator(folder(home), error)) {
    System s;
    s.directory = entry.path();
    s.name = s.directory.filename().wstring();
    std::error_code no;
    const bool cut = fs::exists(s.directory / kImporting, no);
    if (!cut && !fs::exists(s.root() / L".system-volume", no)) continue;
    s.mac = fs::exists(s.directory / kMacMark, no);
    // A Mac's disks are those that the kernel makes up; its Data volume is the last to be made.
    s.complete = !cut && (s.mac ? fs::exists(s.root() / L"private\\var\\.data-volume", no) : fs::exists(s.directory / L"disks" / L"disk0s1", no));
    const std::string plist = contents(s.root() / L"System\\Library\\CoreServices\\SystemVersion.plist");
    s.version = value_of(plist, "ProductVersion");
    s.build = value_of(plist, "ProductBuildVersion");
    out.push_back(std::move(s));
  }
  std::sort(out.begin(), out.end(), [](const System& a, const System& b) { return _wcsicmp(a.name.c_str(), b.name.c_str()) < 0; });
  return out;
}

std::wstring current(const fs::path& home) {
  const std::wstring name = to_wide(contents(chosen(home)));
  return is_name(name) ? name : kFirst;
}
bool use(const fs::path& home, const std::wstring& name, std::string* wrong) {
  for (const System& s : all(home)) {
    if (_wcsicmp(s.name.c_str(), name.c_str())) continue;
    if (!s.complete) {
      *wrong = to_utf8(s.name) + " is not complete";
      return false;
    }
    std::error_code error;
    fs::create_directories(home, error);
    std::ofstream out(chosen(home), std::ios::binary | std::ios::trunc);
    if (out << to_utf8(s.name) << std::flush) return true;
    *wrong = "cannot write " + to_utf8(chosen(home).wstring());
    return false;
  }
  *wrong = "no such system: " + to_utf8(name);
  return false;
}

bool is_mac(const fs::path& root) {
  std::error_code error;
  return fs::exists(root.parent_path() / kMacMark, error);
}

bool prepare_mac(const Places& places, std::string* wrong) {
  System system;
  system.directory = places.root.parent_path();
  wrong->clear();
  if (!add_mac_parts(places, system)) *wrong = "iDroid's programs for macOS could not be put in place";
  const fs::path tool = places.part(L"fwprep.exe"), log = system.directory / L"fwprep.log";
  DeleteFileW(log.c_str());
  for (const wchar_t* step : {L"job", L"registry"})
    if (!run(tool, {step, L"-root", system.root().wstring()}, nullptr, log, [](const std::string&) {}))
      *wrong += std::string(wrong->empty() ? "" : "; ") + "macOS could not be prepared, see " + to_utf8(log.wstring());
  return wrong->empty();
}

bool runs(const System& system) {
  const Session session(system.root(), 0);
  return session.runs() || session.busy();
}

// At every start iOS puts new directories in the place of /tmp, /var/run and others and moves the
// old ones here. It deletes them only when space runs short.
bool clean(const fs::path& root, uint64_t* freed) {
  bool all = true;
  *freed = 0;
  for (const wchar_t* name : {L"private/var/dirs_cleaner", L"private/var/mobile/dirs_cleaner"}) {
    const fs::path place = any_length(root / name);
    const DWORD kind = GetFileAttributesW(place.c_str());
    if (kind == INVALID_FILE_ATTRIBUTES || !(kind & FILE_ATTRIBUTE_DIRECTORY) || (kind & FILE_ATTRIBUTE_REPARSE_POINT)) continue;
    std::error_code error;
    std::vector<fs::path> within;
    for (fs::directory_iterator at(place, error), end; !error && at != end; at.increment(error)) within.push_back(at->path());
    all &= !error;
    for (const fs::path& p : within) all &= clear_away(p, freed);
  }
  return all;
}

fs::path keys(const fs::path& home) { return home / L"keys"; }
bool has_keys(const fs::path& home) {
  // Those of one firmware are enough.
  return std::any_of(std::begin(kArchives), std::end(kArchives), [&](const auto& firmware) {
    return std::all_of(std::begin(firmware), std::end(firmware), [&](const wchar_t* archive) { return is_key(kept_key(keys(home), archive)); });
  });
}

bool import(const Places& places, const fs::path& source, std::wstring* name, const Progress& progress, std::string* wrong) {
  const bool mac = is_mac_firmware(source);
  const uintmax_t kNeeded = (mac ? 55ull : 22ull) << 30;
  const fs::path tool = places.part(L"fwprep.exe"), ikernel = places.bin / L"ikernel.exe", place = folder(places.home),
                 log = places.home / L"logs" / L"import.log";
  std::error_code error;
  const auto refuse = [&](const std::string& why) {
    *wrong = why;
    return false;
  };
  const bool folder = fs::is_directory(source, error);
  if (!folder && !fs::is_regular_file(source, error)) return refuse("no such file: " + to_utf8(source.wstring()));
  if (!fs::exists(tool, error)) return refuse("missing: " + to_utf8(tool.wstring()) + " (see README.md)");
  if (!fs::exists(ikernel, error)) return refuse("missing: " + to_utf8(ikernel.wstring()) + " (see README.md)");

  const std::vector<System> present = all(places.home);
  const auto taken = [&](const std::wstring& n) {
    std::error_code no;
    return fs::exists(place / n, no) || std::any_of(present.begin(), present.end(), [&](const System& s) { return !_wcsicmp(s.name.c_str(), n.c_str()); });
  };
  if (name->empty()) {
    const std::wstring fits = fitting_name(source, mac);
    *name = fits;
    for (int i = 2; taken(*name); ++i) *name = fits + L"-" + std::to_wstring(i);
  }
  if (!is_name(*name)) return refuse("not a name for a system: " + to_utf8(*name));
  if (taken(*name)) return refuse("there is a system of this name: " + to_utf8(*name));
  if (!can_hold(place, wrong)) return false;
  fs::create_directories(log.parent_path(), error);
  const fs::space_info space = fs::space(place, error);
  if (!error && space.available < kNeeded)
    return refuse("not enough space: needs " + std::to_string(kNeeded >> 30) + " GB, free are " + std::to_string(space.available >> 30) + " GB");

  // Whoever ends this process ends the unpacker, too.
  const HANDLE job = CreateJobObjectW(nullptr, nullptr);
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
  limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof limits);
  AssignProcessToJobObject(job, GetCurrentProcess());

  System made;
  made.name = *name;
  made.directory = place / *name;
  made.mac = mac;
  if (!fs::create_directory(made.directory, error)) return refuse("cannot make " + to_utf8(made.directory.wstring()));
  if (mac) std::ofstream(made.directory / kMacMark, std::ios::binary) << "macOS";
  std::ofstream(made.directory / kImporting, std::ios::binary) << GetCurrentProcessId();
  const auto give_up = [&](const std::string& why) {
    clear_system(made.directory);
    return refuse(why);
  };

  SECURITY_ATTRIBUTES inherited{sizeof inherited, nullptr, TRUE};
  const HANDLE input = folder ? nullptr
                              : CreateFileW(any_length(source).c_str(), GENERIC_READ, FILE_SHARE_READ, &inherited, OPEN_EXISTING,
                                            FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
  if (input == INVALID_HANDLE_VALUE) return give_up("cannot read " + to_utf8(source.wstring()));
  const fs::path work = made.directory / L"work", members = folder ? fs::absolute(source, error) : work;
  bring_keys(places.home, folder ? members : source.parent_path(), members);
  std::vector<std::wstring> words{L"install", L"-firmware", members.wstring(), L"-root", made.root().wstring(),
                                  L"-ikernel", L"none", folder ? L"-keep" : L"-local-ipsw"};
  if (mac) words.insert(words.end(), {L"-device", L"MacBookAir10,1"});
  std::string step, trouble;
  DeleteFileW(log.c_str());
  const bool unpacked = run(tool, words, input, log, [&](const std::string& line) {
    long long done = 0, total = 0;
    if (!line.compare(0, 5, "step ")) {
      step = line.substr(5);
      // Each step begins when the archive of the one before is unpacked.
      if (step == "cryptex") keep_key(places.home, members, kArchives[mac][0]);
      if (step == "cache") keep_key(places.home, members, kArchives[mac][1]);
      if (step != "done") progress(step, 0);
    } else if (sscanf(line.c_str(), "progress %lld %lld", &done, &total) == 2 && total > 0) {
      progress(step, std::clamp(static_cast<double>(done) / static_cast<double>(total), 0.0, 1.0));
    } else if (!line.compare(0, 6, "error ")) {
      trouble = line.substr(6);
    }
  });
  if (input) CloseHandle(input);
  if (!unpacked) return give_up(trouble.empty() ? "the firmware cannot be installed, see " + to_utf8(log.wstring()) : trouble);
  clear_away(any_length(work));
  progress("graphics", 0);
  const bool graphics = add_graphics(places, made);
  if (mac) {
    idw::memory_choice::write(made.root().wstring(), idw::mac_choice::kMemory);
    const bool parts = add_mac_parts(places, made);
    fs::remove(made.directory / kImporting, error);
    if (!graphics) *wrong = "without the graphics driver: macOS draws slowly and incompletely";
    else if (!parts) *wrong = "without iDroid's programs for macOS: network names and text input do not work";
    return true;
  }
  progress("disk", 0);
  if (!make_disk(ikernel, made, log)) return give_up("the disk cannot be made, see " + to_utf8(log.wstring()));
  fs::remove(made.directory / kImporting, error);
  if (!graphics) *wrong = "without the graphics driver: iOS draws slowly and incompletely";
  return true;
}

bool erase(const fs::path& home, const std::wstring& name, std::string* wrong) {
  const std::vector<System> present = all(home);
  const auto found = std::find_if(present.begin(), present.end(), [&](const System& s) { return s.name == name; });
  if (found == present.end()) {
    *wrong = "no such system: " + to_utf8(name);
    return false;
  }
  if (runs(*found) || imports(*found)) {
    *wrong = "the system is in use: " + to_utf8(name);
    return false;
  }
  // What a deletion that is cut off leaves is not taken for a system.
  const bool marked = static_cast<bool>(std::ofstream(found->directory / kImporting, std::ios::binary | std::ios::trunc) << 0 << std::flush);
  if (!marked || !clear_system(found->directory)) {
    *wrong = "the system could not be deleted: " + to_utf8(name);
    return false;
  }
  if (_wcsicmp(current(home).c_str(), name.c_str())) return true;
  const auto other = std::find_if(present.begin(), present.end(), [&](const System& s) { return s.complete && s.name != name; });
  std::string no;
  if (other != present.end()) use(home, other->name, &no);
  return true;
}

void discard(const fs::path& home, DWORD process) {
  for (const System& s : all(home)) {
    const fs::path mark = s.directory / kImporting;
    std::error_code error;
    if (fs::exists(mark, error) && contents(mark) == std::to_string(process)) clear_system(s.directory);
  }
}

}  // namespace idw::systems
