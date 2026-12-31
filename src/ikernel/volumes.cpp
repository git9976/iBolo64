// SPDX-License-Identifier: GPL-3.0-or-later
//
// The volumes and what they report follow iDroid's kernel/bsd_fs.cpp (GPL-3.0-or-later).

#include "ikernel/volumes.h"

#include <windows.h>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <deque>
#include <filesystem>
#include <iterator>
#include <mutex>
#include <span>
#include <unordered_set>
#include <vector>

#include "ikernel/path.h"
#include "xnu/identity.h"
#include "xnu/shm.h"

namespace idw::ikernel::volumes {
namespace {
constexpr uint32_t kReadOnly = 0x1, kNoSuid = 0x8, kNoDevices = 0x10, kLocal = 0x1000, kRootFs = 0x4000,
                   kVolfs = 0x8000, kDontBrowse = 0x100000, kJournaled = 0x800000, kSnapshot = 0x40000000;
constexpr uint32_t kData = kNoSuid | kNoDevices | kLocal | kVolfs | kJournaled;
}  // namespace

namespace {
const Volume kPhone[] = {
    {"/", "apfs", "com.apple.os.update-0000000000000000@/dev/disk0s1s1",
     kReadOnly | kLocal | kRootFs | kVolfs | kJournaled | kSnapshot, 0x1000001, 0x0001},
    {"/dev", "devfs", "devfs", kLocal | kDontBrowse, 0x2000002, 0},
    {"/private/var", "apfs", "/dev/disk0s1s2", kData, 0x1000002, 0x0040},
    {"/private/preboot", "apfs", "/dev/disk0s1s3", kData, 0x1000003, 0x0010},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk2s1",
     kReadOnly | kNoSuid | kNoDevices | kLocal | kVolfs | kDontBrowse, 0x1000004, 0},
    {"/private/var/hardware", "apfs", "/dev/disk0s1s7", kData | kDontBrowse, 0x1000005, 0x0140},
};
// A Mac's volumes, following iDroid's kernel/bsd_fs.cpp. The Data volume's directories are in the
// root itself; firmlinks show them in System/Volumes/Data too.
const Volume kMac[] = {
    {"/", "apfs", "/dev/disk1s1", kReadOnly | kLocal | kRootFs | kVolfs | kJournaled | kSnapshot, 0x1000001, 0x0001},
    {"/dev", "devfs", "devfs", kLocal | kDontBrowse, 0x2000002, 0},
    {"/System/Volumes/Data", "apfs", "/dev/disk1s2", kData, 0x1000002, 0x0040},
    {"/System/Volumes/Preboot", "apfs", "/dev/disk1s3", kData | kDontBrowse, 0x1000003, 0x0010},
    {"/System/Cryptexes/OS", "apfs", "/dev/disk1s3",
     kReadOnly | kNoSuid | kNoDevices | kLocal | kVolfs | kDontBrowse, 0x1000004, 0},
    {"/System/Volumes/Hardware", "apfs", "/dev/disk2s3", kData | kDontBrowse, 0x1000005, 0x0140},
};
// With SIP off the system volume is not sealed, and may be written.
const Volume* mac_table() {
  static Volume volumes[std::size(kMac)];
  static const Volume* const filled = [] {
    std::copy(std::begin(kMac), std::end(kMac), volumes);
    if (idroid::identity::sip_off()) volumes[0].flags &= ~(kReadOnly | kSnapshot);
    return volumes;
  }();
  return filled;
}
// The trees of the root that are on the Data volume (/usr/share/firmlinks).
const char* const kFirmlinks[] = {"/Users", "/private", "/Applications", "/Library", "/opt", "/usr/local", "/cores", "/Volumes"};
// ---- the attached disk images ----

constexpr wchar_t kList[] = L"attached-volumes";
constexpr int32_t kImageDevice = 0x1000010;
constexpr uint32_t kImageFlags = kReadOnly | kNoSuid | kNoDevices | kLocal | kVolfs | 0x200000;  // ignores owners

// A line of the list: "DEVICE\tBYTES\tDIRECTORY\tON\tIMAGE".
struct Image {
  int32_t device;
  uint64_t bytes, directory;
  std::string on, image;
};
// Counts the changes of the list, so that no process has to look at the file to know of one.
std::atomic<uint32_t>* g_changes;
void changed() {
  if (g_changes) ++*g_changes;
}

std::vector<Image> read_images(const std::wstring& file) {
  std::vector<Image> out;
  const HANDLE handle = CreateFileW(file.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                    nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return out;
  std::string all(1 << 16, '\0');
  DWORD size = 0;
  if (!ReadFile(handle, all.data(), static_cast<DWORD>(all.size()), &size, nullptr)) size = 0;
  CloseHandle(handle);
  all.resize(size);
  for (size_t at = 0, end; (end = all.find('\n', at)) != std::string::npos; at = end + 1) {
    const std::string line = all.substr(at, end - at);
    const size_t a = line.find('\t'), b = line.find('\t', a + 1), c = line.find('\t', b + 1), d = line.find('\t', c + 1);
    if (a == std::string::npos || b == std::string::npos || c == std::string::npos || d == std::string::npos) continue;
    out.push_back({atoi(line.c_str()), strtoull(line.c_str() + a + 1, nullptr, 10), strtoull(line.c_str() + b + 1, nullptr, 10),
                   line.substr(c + 1, d - c - 1), line.substr(d + 1)});
  }
  return out;
}

bool write_images(const std::vector<Image>& images) {
  std::string all;
  for (const Image& i : images) 
    all += std::to_string(i.device) + "\t" + std::to_string(i.bytes) + "\t" + std::to_string(i.directory) + "\t" + i.on + "\t" +
           i.image + "\n";
  const std::wstring file = path::beside_root(kList), part = file + L".new";
  const HANDLE handle = CreateFileW(part.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return false;
  DWORD written = 0;
  const bool ok = WriteFile(handle, all.data(), static_cast<DWORD>(all.size()), &written, nullptr) && written == all.size();
  CloseHandle(handle);
  if (!ok || !MoveFileExW(part.c_str(), file.c_str(), MOVEFILE_REPLACE_EXISTING)) return false;
  changed();
  return true;
}

// Finder lists no volume whose source has a space.
std::string source_of(const std::string& name) {
  std::string out = "idroid-dmg:";
  for (const unsigned char c : name) {
    if (isalnum(c) || c == '.' || c == '_' || c == '-' || c >= 0x80) out += static_cast<char>(c);
    else out += std::string("%") + "0123456789ABCDEF"[c >> 4] + "0123456789ABCDEF"[c & 15];
  }
  return out;
}

// The Mac's volumes with the images attached now. A list that was given out stays as it was.
const std::vector<Volume>& mac_volumes() {
  struct List {
    std::deque<std::string> text;
    std::vector<Volume> volumes;
  };
  static std::mutex lock;
  static std::deque<List> lists;
  static uint32_t seen = 0;
  const std::lock_guard<std::mutex> guard(lock);
  const uint32_t now = g_changes ? g_changes->load() : 0;
  if (lists.empty() || seen != now) {
    seen = now;
    List& list = lists.emplace_back();
    const Volume* fixed = mac_table();
    list.volumes.assign(fixed, fixed + std::size(kMac));
    for (const Image& i : read_images(path::beside_root(kList))) {
      const char* on = list.text.emplace_back(i.on).c_str();
      const char* from = list.text.emplace_back(source_of(i.on.substr(i.on.rfind('/') + 1))).c_str();
      list.volumes.push_back({on, "apfs", from, kImageFlags, i.device, 0});
    }
  }
  return lists.back().volumes;
}

// The attached image that holds `guest`, or null.
const Volume* image_of(const std::string& guest) {
  const std::vector<Volume>& all = mac_volumes();
  for (size_t i = std::size(kMac); i < all.size(); ++i) {
    const size_t n = strlen(all[i].on);
    if (!guest.compare(0, n, all[i].on) && (guest.size() == n || guest[n] == '/')) return &all[i];
  }
  return nullptr;
}
}  // namespace

void init() { idroid::shm::root(g_changes); }

bool add_image(const std::string& on, const std::string& image, uint64_t directory) {
  std::vector<Image> images = read_images(path::beside_root(kList));
  int32_t device = kImageDevice;
  while (std::ranges::any_of(images, [&](const Image& i) { return i.device == device; })) ++device;
  uint64_t entries = 0, bytes = 0;
  path::Resolved r;
  if (!path::resolve(on, true, &r)) measure_tree(r.host, &entries, &bytes);
  images.push_back({device, bytes, directory, on, image});
  return write_images(images);
}

bool remove_image(const std::string& on) {
  std::vector<Image> images = read_images(path::beside_root(kList));
  std::erase_if(images, [&](const Image& i) { return i.on == on; });
  return write_images(images);
}

bool is_image(const std::string& on) {
  const Volume* v = image_of(on);
  return v && on == v->on;
}

std::string image_mounted(const std::string& image) {
  for (const Image& i : read_images(path::beside_root(kList)))
    if (i.image == image) return i.on;
  return {};
}

uint64_t image_directory(const std::string& on) {
  for (const Image& i : read_images(path::beside_root(kList)))
    if (i.on == on) return i.directory;
  return 0;
}

// The Mac has no such node: the name is what hdiutil says and takes back.
std::string image_node(const std::string& on) {
  for (const Image& i : read_images(path::beside_root(kList)))
    if (i.on == on) return "/dev/disk" + std::to_string(10 + i.device - kImageDevice) + "s1";
  return {};
}

std::string image_at_node(const std::string& node) {
  for (const Image& i : read_images(path::beside_root(kList))) {
    const std::string disk = "/dev/disk" + std::to_string(10 + i.device - kImageDevice);
    if (node == disk || node == disk + "s1") return i.on;
  }
  return {};
}

std::vector<Attached> forget_images(const std::wstring& root) {
  const std::filesystem::path top(root.substr(0, root.find_last_not_of(L"\\/") + 1));
  const std::filesystem::path file = top.parent_path() / kList;
  std::vector<Attached> attached;
  for (const Image& i : read_images(file.wstring())) attached.push_back({i.on, i.directory});
  DeleteFileW(file.c_str());
  changed();
  return attached;
}

const Volume* table(int* count) {
  if (idroid::identity::mac()) {
    const std::vector<Volume>& all = mac_volumes();
    *count = static_cast<int>(all.size());
    return all.data();
  }
  *count = static_cast<int>(std::size(kPhone));
  return kPhone;
}

const Volume& of(const std::string& guest) {
  int count;
  const Volume* volumes = table(&count);
  if (idroid::identity::mac()) {
    if (const Volume* image = image_of(guest)) return *image;
    for (const char* link : kFirmlinks) {
      const size_t n = strlen(link);
      if (!guest.compare(0, n, link) && (guest.size() == n || guest[n] == '/')) return volumes[2];  // Data
    }
  }
  const Volume* best = &volumes[0];
  size_t length = 1;
  for (int i = 0; i < count; ++i) {
    const Volume& v = volumes[i];
    const size_t n = strlen(v.on);
    if (n > length && !guest.compare(0, n, v.on) && (guest.size() == n || guest[n] == '/')) {
      best = &v;
      length = n;
    }
  }
  return *best;
}

bool is_root(const Volume& volume, const std::string& guest) { return guest == volume.on; }

const Volume* by_device(int32_t device) {
  int count;
  const Volume* volumes = table(&count);
  for (const Volume& v : std::span(volumes, count))
    if (v.device == device) return &v;
  return nullptr;
}

uint32_t type_number(const Volume& volume) { return strcmp(volume.type, "apfs") ? kTypeOther : kTypeApfs; }

Space space_of(const Volume& volume) {
  path::Resolved root;
  ULARGE_INTEGER available{}, total{}, free{};
  if (path::resolve(volume.on, true, &root) || !GetDiskFreeSpaceExW(root.host.c_str(), &available, &total, &free))
    return {};
  if (volume.device >= kImageDevice && idroid::identity::mac())  // full, as a disk image is
    for (const Image& i : read_images(path::beside_root(kList)))
      if (i.device == volume.device) return {i.bytes, 0, 0};
  // The volumes share one host disk. What is used on it counts once, on the data volume.
  int count;
  if (&volume == &table(&count)[0]) free = total;
  return {total.QuadPart, free.QuadPart, available.QuadPart};
}

bool measure_tree(const std::wstring& top, uint64_t* entries, uint64_t* bytes) {
  std::vector<std::wstring> left{top};
  std::unordered_set<int64_t> seen;
  std::vector<uint64_t> buffer(8192);
  bool complete = true;
  *entries = *bytes = 0;
  while (!left.empty()) {
    const std::wstring place = std::move(left.back());
    left.pop_back();
    const HANDLE directory = CreateFileW(place.c_str(), FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                                         nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (directory == INVALID_HANDLE_VALUE) {
      complete = false;
      continue;
    }
    while (GetFileInformationByHandleEx(directory, FileIdBothDirectoryInfo, buffer.data(), static_cast<DWORD>(buffer.size() * 8))) {
      const auto* at = reinterpret_cast<const uint8_t*>(buffer.data());
      for (;;) {
        const auto& entry = *reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(at);
        const std::wstring name(entry.FileName, entry.FileNameLength / sizeof(wchar_t));
        if (name != L"." && name != L"..") {
          ++*entries;
          if (seen.insert(entry.FileId.QuadPart).second) *bytes += entry.AllocationSize.QuadPart;
          if ((entry.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) && !(entry.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
            left.push_back(place + L"\\" + name);
        }
        if (!entry.NextEntryOffset) break;
        at += entry.NextEntryOffset;
      }
    }
    if (GetLastError() != ERROR_NO_MORE_FILES) complete = false;
    CloseHandle(directory);
  }
  return complete;
}

uint64_t used_by(const Volume& volume) {
  const Space s = space_of(volume);
  int count;
  if (&volume == &table(&count)[0] || &volume == &of("/private/var")) return s.total - s.free;
  path::Resolved root;
  uint64_t entries = 0, bytes = 0;
  if (type_number(volume) == kTypeApfs && !path::resolve(volume.on, true, &root)) measure_tree(root.host, &entries, &bytes);
  return bytes;
}

void fill_statfs(const Volume& volume, uint8_t out[kStatfsSize]) {
  memset(out, 0, kStatfsSize);
  constexpr uint32_t kBlock = 4096;
  const Space s = space_of(volume);
  const uint32_t sizes[2] = {kBlock, 1 << 20};
  const uint64_t counts[5] = {s.total / kBlock, s.free / kBlock, s.available / kBlock, s.total / kBlock,
                              s.free / kBlock};
  const uint32_t type = type_number(volume);
  const uint32_t fsid[2] = {static_cast<uint32_t>(volume.device), type};
  memcpy(out, sizes, sizeof sizes);
  memcpy(out + 8, counts, sizeof counts);
  memcpy(out + 48, fsid, sizeof fsid);
  memcpy(out + 60, &type, 4);
  memcpy(out + 64, &volume.flags, 4);
  memcpy(out + 72, volume.type, strlen(volume.type));
  memcpy(out + 88, volume.on, strlen(volume.on));
  memcpy(out + 1112, volume.from, strlen(volume.from));
}

}  // namespace idw::ikernel::volumes
