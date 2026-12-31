// SPDX-License-Identifier: GPL-3.0-or-later
//
// Follows iDroid's kernel/diskimage.cpp (GPL-3.0-or-later), adapted to Windows.

#include "ikernel/disk_images.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <mutex>

#include "base/log.h"
#include "base/world.h"
#include "ikernel/exec.h"
#include "ikernel/volumes.h"
#include "xnu/identity.h"

namespace idw::ikernel::disk_images {
namespace {

namespace fs = std::filesystem;
constexpr char kAnnounce[] = "com.apple.system.kernel.mount";
constexpr wchar_t kStaging[] = L".attach-";
bool g_mounter = false;
std::mutex g_attaching;  // the mounter may open an image on several threads at once

bool is_image(const std::wstring& path) {
  std::wstring ext = fs::path(path).extension().wstring();
  std::ranges::transform(ext, ext.begin(), towlower);
  for (const wchar_t* one : {L".dmg", L".iso", L".cdr", L".img", L".sparseimage"})
    if (ext == one) return true;
  return false;
}

// A path as fwprep takes it: without the \\?\ of Windows.
std::wstring plain(const std::wstring& path) { return path.starts_with(L"\\\\?\\") ? path.substr(4) : path; }

// The volume's name as a Mac has it, where '/' is ':'. Nothing that would break the list.
std::string volume_name(std::string name) {
  for (char& c : name) {
    if (c == '/') c = ':';
    else if (static_cast<unsigned char>(c) < 32) c = '_';
  }
  if (name.size() > 100) {  // cut between two characters of UTF-8
    size_t n = 100;
    while (n && (name[n] & 0xC0) == 0x80) --n;
    name.resize(n);
  }
  return name.empty() || name.front() == '.' ? "Disk Image" : name;
}

// fwprep is beside ikernel, or in its own folder of the build.
std::wstring fwprep() {
  wchar_t self[32768];
  const DWORD n = GetModuleFileNameW(nullptr, self, static_cast<DWORD>(std::size(self)));
  const fs::path here = fs::path(std::wstring(self, n)).parent_path();
  std::error_code error;
  for (const fs::path& at : {here / L"fwprep.exe", here.parent_path() / L"fwprep" / L"fwprep.exe"})
    if (fs::is_regular_file(at, error)) return at.wstring();
  return {};
}

// Runs "fwprep dmg IMAGE DIRECTORY". The volume's name, or nothing.
std::string unpack(const std::wstring& image, const std::wstring& to) {
  const std::wstring tool = fwprep();
  if (tool.empty()) return {};
  SECURITY_ATTRIBUTES inherit{sizeof inherit, nullptr, TRUE};
  HANDLE read, write;
  if (!CreatePipe(&read, &write, &inherit, 0)) return {};
  SetHandleInformation(read, HANDLE_FLAG_INHERIT, 0);
  // Only the pipe goes to fwprep, none of the guest's files.
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<uint8_t> attributes(size);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof startup;
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdOutput = startup.StartupInfo.hStdError = write;
  startup.lpAttributeList = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributes.data());
  std::wstring command = L"fwprep dmg \"" + plain(image) + L"\" \"" + plain(to) + L"\"";
  PROCESS_INFORMATION run{};
  const bool started =
      InitializeProcThreadAttributeList(startup.lpAttributeList, 1, 0, &size) &&
      UpdateProcThreadAttribute(startup.lpAttributeList, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &write, sizeof write,
                                nullptr, nullptr) &&
      CreateProcessW(tool.c_str(), command.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT,
                     nullptr, nullptr, &startup.StartupInfo, &run);
  CloseHandle(write);
  std::string out;
  char part[4096];
  for (DWORD got = 0; started;) {
    {
      world::Blocking blocking;
      if (!ReadFile(read, part, sizeof part, &got, nullptr)) got = 0;
    }
    if (!got) break;
    if (out.size() < 65536) out.append(part, got);
  }
  CloseHandle(read);
  if (!started) return {};
  DWORD code = 1;
  {
    world::Blocking blocking;
    WaitForSingleObject(run.hProcess, INFINITE);
  }
  GetExitCodeProcess(run.hProcess, &code);
  CloseHandle(run.hThread);
  CloseHandle(run.hProcess);
  // Its records, a line each; the name is after "volume ".
  const size_t at = out.find("volume ");
  if (code || at == std::string::npos) {
    logf("ikernel: disk image not read: %s", out.c_str());
    return {};
  }
  return out.substr(at + 7, out.find_first_of("\r\n", at) - at - 7);
}

// The number Windows gives a directory, or 0. A link in its place has another one.
uint64_t directory_number(const std::wstring& path) {
  const HANDLE handle = CreateFileW(path.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return 0;
  BY_HANDLE_FILE_INFORMATION info{};
  const bool got = GetFileInformationByHandle(handle, &info) && (info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY);
  CloseHandle(handle);
  return got ? static_cast<uint64_t>(info.nFileIndexHigh) << 32 | info.nFileIndexLow : 0;
}

// Takes away what was unpacked, if the directory there is still the one it was unpacked into.
void remove_unpacked(const std::wstring& at, uint64_t number) {
  std::error_code error;
  if (number && directory_number(at) == number) fs::remove_all(at, error);
}

// Moves the unpacked volume to `wanted`, which is not there or an empty directory. Its mount point,
// or nothing.
std::string put_at(const std::wstring& staging, const std::string& wanted) {
  path::Resolved at;  // the host's name for it, with what Windows forbids written otherwise
  if (wanted.find_first_of("\t\n") != std::string::npos || path::resolve(wanted, true, &at)) return {};
  const bool was_there = RemoveDirectoryW(at.host.c_str());  // only an empty one goes
  if (MoveFileW(staging.c_str(), at.host.c_str())) return at.guest;
  if (was_there) CreateDirectoryW(at.host.c_str(), nullptr);
  return {};
}

// Unpacks the image and lists it as a volume, on `wanted` or, when that is empty, on /Volumes/NAME.
// Its mount point, or nothing.
std::string attach(const path::Resolved& image, const std::string& wanted = {}) {
  const std::string present = volumes::image_mounted(image.guest);
  if (!present.empty()) {
    path::Resolved asked;
    return wanted.empty() || (!path::resolve(wanted, true, &asked) && asked.guest == present) ? present : std::string();
  }
  path::Resolved place;
  if (path::resolve("/Volumes", true, &place)) return {};
  CreateDirectoryW(place.host.c_str(), nullptr);  // a boot may have taken it
  const std::wstring staging = place.host + L"\\" + kStaging + std::to_wstring(GetCurrentProcessId());
  std::error_code error;
  fs::remove_all(staging, error);
  logf("ikernel: disk image %s: unpacking", image.guest.c_str());
  std::string name = unpack(image.host, staging), on;
  if (!name.empty()) {
    if (!wanted.empty()) {
      on = put_at(staging, wanted);
    } else {
      name = volume_name(name);
      for (int i = 0; i < 100 && on.empty(); ++i) on = put_at(staging, "/Volumes/" + (i ? name + " " + std::to_string(i) : name));
    }
  }
  if (on.empty()) {
    fs::remove_all(staging, error);
    return {};
  }
  path::Resolved at;
  const uint64_t number = path::resolve(on, true, &at) ? 0 : directory_number(at.host);
  if (volumes::add_image(on, image.guest, number)) return on;
  remove_unpacked(at.host, number);
  return {};
}

std::string xml(const std::string& text) {
  std::string out;
  for (const char c : text) {
    if (c == '&') out += "&amp;";
    else if (c == '<') out += "&lt;";
    else if (c == '>') out += "&gt;";
    else out += c;
  }
  return out;
}

// What hdiutil says of an attached volume.
std::string said_of(const std::string& on, bool plist) {
  const std::string node = volumes::image_node(on);
  if (!plist) return node + "        \tApple_HFS                      \t" + on + "\n";
  return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
         "\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\">\n<dict>\n<key>system-entities</key>\n"
         "<array>\n<dict>\n<key>content-hint</key><string>Apple_HFS</string>\n<key>dev-entry</key><string>" + node +
         "</string>\n<key>mount-point</key><string>" + xml(on) +
         "</string>\n<key>potentially-mountable</key><true/>\n<key>volume-kind</key><string>hfs</string>\n</dict>\n</array>\n"
         "</dict>\n</plist>\n";
}

struct Answer {
  bool failed;
  std::string text;
  bool announce;  // the volumes changed: macOS is to be told
};

// hdiutil attach IMAGE, with the options that matter: where, and what to say.
Answer attach_command(const std::vector<std::string>& arguments) {
  // Options followed by a value of their own, which is not the image.
  static constexpr const char* kWithValue[] = {"-mountpoint", "-mountroot", "-mountrandom", "-owners", "-encryption", "-imagekey",
                                               "-srcimagekey", "-drivekey", "-cacert", "-section", "-mount"};
  std::string image, mount_point, mount_root;
  bool plist = false, quiet = false, browse = true;
  for (size_t i = 2; i < arguments.size(); ++i) {
    const std::string& a = arguments[i];
    if (a.empty() || a.front() != '-') {
      image = a;
      continue;
    }
    if (a == "-plist") plist = true;
    else if (a == "-quiet") quiet = true;
    else if (a == "-nobrowse") browse = false;
    else if (std::ranges::any_of(kWithValue, [&](const char* o) { return a == o; }) && i + 1 < arguments.size()) {
      const std::string& value = arguments[++i];
      if (a == "-mountpoint") mount_point = value;
      else if (a == "-mountroot" || a == "-mountrandom") mount_root = value;
    }
  }
  path::Resolved r;
  DWORD attributes = INVALID_FILE_ATTRIBUTES;
  if (!image.empty() && image.find_first_of("\t\n") == std::string::npos && !path::resolve(image, true, &r))
    attributes = GetFileAttributesW(r.host.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY))
    return {true, "hdiutil: attach failed - No such file or directory\n", false};
  std::unique_lock one(g_attaching, std::defer_lock);
  {
    world::Blocking blocking;
    one.lock();
  }
  if (mount_point.empty() && !mount_root.empty()) mount_point = mount_root + "/dmg." + std::to_string(GetCurrentProcessId());
  const std::string on = attach(r, mount_point);
  if (on.empty()) return {true, "hdiutil: attach failed - image not recognized or mount point busy\n", false};
  return {false, quiet ? std::string() : said_of(on, plist), browse};
}

// hdiutil detach MOUNTPOINT or /dev/diskN.
Answer detach_command(const std::vector<std::string>& arguments) {
  std::string what;
  bool quiet = false;
  for (size_t i = 2; i < arguments.size(); ++i) {
    if (arguments[i] == "-quiet") quiet = true;
    else if (!arguments[i].empty() && arguments[i].front() != '-') what = arguments[i];
  }
  const std::string at_node = volumes::image_at_node(what);
  const std::string on = at_node.empty() ? what : at_node;
  std::string node = on.empty() ? std::string() : volumes::image_node(on);
  path::Resolved r;
  if (node.empty() && !on.empty() && !path::resolve(on, true, &r)) node = volumes::image_node(r.guest);
  if (node.empty() || detach(on)) return {true, "hdiutil: detach failed - No such file or directory\n", false};
  return {false, quiet ? std::string() : "\"" + node.substr(5, node.rfind('s') - 5) + "\" ejected.\n", true};
}

}  // namespace

void run_tool(const std::string& program, const std::vector<std::string>& arguments) {
  if (!idroid::identity::mac() || program != "/usr/bin/hdiutil" || arguments.size() < 2) return;
  const std::string& verb = arguments[1];
  Answer answer;
  if (verb == "attach" || verb == "mount") answer = attach_command(arguments);
  else if (verb == "detach" || verb == "eject") answer = detach_command(arguments);
  else return;  // its other work is left to it
  std::string script = "printf %s \"$1\"";
  if (answer.failed) script += " >&2; exit 1";
  else if (answer.announce) script = std::string("/usr/bin/notifyutil -p ") + kAnnounce + " >/dev/null 2>&1; " + script;
  exec::run_instead("/bin/sh", {"sh", "-c", script, "sh", answer.text});
}

void program_is(const std::string& guest) {
  g_mounter = idroid::identity::mac() && guest.ends_with("/DiskImageMounter.app/Contents/MacOS/DiskImageMounter");
}

void opening(const path::Resolved& r) {
  if (!g_mounter || !is_image(r.host) || r.guest.find_first_of("\t\n") != std::string::npos) return;
  const DWORD attributes = GetFileAttributesW(r.host.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & FILE_ATTRIBUTE_DIRECTORY)) return;
  // Held until another program takes this one's place: two threads must not both unpack, or both replace it.
  std::unique_lock one(g_attaching, std::defer_lock);
  {
    world::Blocking blocking;
    one.lock();
  }
  const std::string on = attach(r);
  if (on.empty()) return;  // DiskImageMounter reports the error
  // Tells diskarbitrationd, and so Finder, then opens the volume.
  exec::run_instead("/bin/sh", {"sh", "-c",
                                std::string("/usr/bin/notifyutil -p ") + kAnnounce +
                                    " >/dev/null 2>&1; sleep 1; exec /usr/bin/open \"$1\"",
                                "sh", on});
}

bool announces(const std::string& program, const std::vector<std::string>& arguments) {
  return idroid::identity::mac() && program == "/usr/bin/notifyutil" && arguments.size() == 3 && arguments[1] == "-p" &&
         arguments[2] == kAnnounce;
}

int detach(const std::string& guest) {
  constexpr int kEinval = 22, kEio = 5;
  path::Resolved r;
  if (path::resolve(guest, true, &r)) return kEinval;
  if (!volumes::is_image(r.guest)) return kEinval;
  const uint64_t number = volumes::image_directory(r.guest);
  if (!volumes::remove_image(r.guest)) return kEio;
  // What a program still has open stays until the next start.
  remove_unpacked(r.host, number);
  // A directory that was chosen to mount on stays, empty, as under a Mac's mount.
  if (!r.guest.starts_with("/Volumes/")) CreateDirectoryW(r.host.c_str(), nullptr);
  logf("ikernel: disk image volume %s ejected", r.guest.c_str());
  return 0;
}

void boot(const std::wstring& root) {
  std::error_code error;
  const fs::path top = fs::path(root.substr(0, root.find_last_not_of(L"\\/") + 1)), places = top / L"Volumes";
  for (const volumes::Attached& was : volumes::forget_images(root)) {
    // Its path on the host, name by name; nothing that would lead out of the root.
    fs::path at = top;
    bool good = was.on.starts_with("/");
    for (size_t from = 1; good && from < was.on.size();) {
      const size_t end = std::min(was.on.find('/', from), was.on.size());
      const std::string name = was.on.substr(from, end - from);
      std::wstring host;
      good = !name.empty() && name != "." && name != ".." && path::host_name(name, &host);
      if (good) at /= host;
      from = end + 1;
    }
    if (!good || at == top) continue;
    remove_unpacked(at.wstring(), was.directory);
    if (!was.on.starts_with("/Volumes/")) CreateDirectoryW(at.c_str(), nullptr);
  }
  for (const auto& entry : fs::directory_iterator(places, error))
    if (entry.path().filename().wstring().starts_with(kStaging)) fs::remove_all(entry.path(), error);
}

}  // namespace idw::ikernel::disk_images
