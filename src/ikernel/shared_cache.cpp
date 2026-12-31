// SPDX-License-Identifier: GPL-3.0-or-later
//
// File layouts follow iDroid's kernel/loader.cpp (GPL-3.0-or-later).

#include "ikernel/shared_cache.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <vector>

#include "base/log.h"
#include "ikernel/file_info.h"
#include "ikernel/path.h"
#include "vm/guest_space.h"
#include "wrappers/guest_cpu.h"
#include "xnu/gpu.h"
#include "xnu/identity.h"

namespace idw::ikernel::shared_cache {
namespace {

namespace space = guest_space;

constexpr int kEnoent = 2, kEnoexec = 8, kEnomem = 12;
// The cache's place in the OS cryptex, for iOS and for macOS (as iDroid's kernel/loader.cpp).
const char* directory_of_cache() {
  return idroid::identity::mac() ? "/System/Cryptexes/OS/System/Library/dyld" : "/System/Cryptexes/OS/System/Library/Caches/com.apple.dyld";
}
constexpr char kCryptex[] = "/System/Cryptexes/OS";
constexpr char kMainFile[] = "dyld_shared_cache_arm64e";

Info g_info;

struct Header {
  uint8_t bytes[0x200];
  template <typename T>
  T at(uint32_t offset) const {
    T v;
    memcpy(&v, bytes + offset, sizeof v);
    return v;
  }
};

struct Mapping {
  uint64_t address, size, file_offset;
  uint32_t max_protection, protection;
};
static_assert(sizeof(Mapping) == 32);

struct FileHandle {
  explicit FileHandle(const std::wstring& path)
      : handle(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, 0,
                           nullptr)) {}
  ~FileHandle() {
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
  bool read(void* to, DWORD size, uint64_t offset) const {
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(offset);
    at.OffsetHigh = static_cast<DWORD>(offset >> 32);
    DWORD done;
    return ReadFile(handle, to, size, &done, &at) && done == size;
  }
  HANDLE handle;
};

struct Range {
  uint64_t address, size;
};

int map_file(const std::wstring& path, Header* header, uint64_t* lowest, std::vector<Range>* code) {
  const FileHandle file(path);
  if (file.handle == INVALID_HANDLE_VALUE) return path::error_from_host(GetLastError());
  if (!file.read(header->bytes, sizeof header->bytes, 0) || memcmp(header->bytes, "dyld_v1", 7)) return kEnoexec;
  const uint32_t table = header->at<uint32_t>(0x10), count = header->at<uint32_t>(0x14);
  if (count > 64) return kEnoexec;
  for (uint32_t i = 0; i < count; ++i) {
    Mapping m;
    if (!file.read(&m, sizeof m, table + uint64_t{i} * sizeof m)) return kEnoexec;
    if (!m.size) continue;
    if (!space::map_file(m.address, m.size, m.protection & 7, true, false, file.handle, m.file_offset)) return kEnomem;
    *lowest = std::min(*lowest, m.address);
    if (m.protection & space::kExec) code->push_back({m.address, m.size});
  }
  return 0;
}

void change_word(uint64_t address, uint32_t word) {
  const uint64_t page = space::round_down(address);
  if (!space::protect(page, space::kPage, space::kRead | space::kWrite) || !space::copy_out(address, &word, sizeof word) ||
      !space::protect(page, space::kPage, space::kRead | space::kExec))
    logf("ikernel: cannot change the shared cache at %#llx", static_cast<unsigned long long>(address));
}

// The region launchd's dyld leaves next to the cache for every other process: a header,
// then the paths of the OS cryptex and of the cache.
bool make_dynamic_region(uint64_t address, uint64_t size) {
  if (!space::map(address, size, space::kRead | space::kWrite, true)) return false;
  auto* p = reinterpret_cast<uint8_t*>(address);
  constexpr uint32_t kCryptexAt = 80, kCacheAt = 256;
  const uint32_t file_system[2] = {static_cast<uint32_t>(g_info.device), 0};
  memcpy(p, "dyld_data    v3", 16);
  memcpy(p + 16, file_system, 8);
  memcpy(p + 24, &g_info.inode, 8);
  memcpy(p + 32, &kCryptexAt, 4);
  memcpy(p + 36, &kCacheAt, 4);
  memcpy(p + kCryptexAt, kCryptex, sizeof kCryptex);
  memcpy(p + kCacheAt, g_info.path.c_str(), g_info.path.size() + 1);
  return space::protect(address, size, space::kRead);
}

// Where there is a GPU the window server composites with Metal: two functions of QuartzCore that the
// unpacking tool turned to the processor's renderer get their first instructions back.
void restore_metal_compositor() {
  struct Word { uint64_t address; uint32_t patched, original; };
  static constexpr Word kWords[] = {
      {0x184301BB4, 0x140DBE09, 0xD503237F},  // AccelServer::renderer
      {0x1846BA540, 0xD2800000, 0xD503237F},  // CAMetalContextCreate
      {0x1846BA544, 0xD65F03C0, 0xA9BE4FF4},
  };
  for (const Word& w : kWords) {
    uint32_t now;
    if (!space::copy_in(&now, w.address, sizeof now) || (now != w.patched && now != w.original)) {
      logf("ikernel: this QuartzCore is not known: the window server draws with the processor");
      return;
    }
  }
  for (const Word& w : kWords) change_word(w.address, w.original);
}

// Instructions that the unpacking tool wants changed in every process that has no GPU, in a file
// beside the cache: "uuid HEX" of the cache, then "ADDRESS WORD" a line.
void apply_words(const std::wstring& path, const Header& cache) {
  const FileHandle file(path);
  char text[4096] = {};
  DWORD size;
  if (file.handle == INVALID_HANDLE_VALUE || !ReadFile(file.handle, text, sizeof text - 1, &size, nullptr)) return;
  char uuid[40] = "uuid ";
  for (int i = 0; i < 16; ++i) snprintf(uuid + 5 + 2 * i, 3, "%02x", cache.bytes[0x58 + i]);
  if (strncmp(text, uuid, 37)) {
    logf("ikernel: changes for another shared cache are left out");
    return;
  }
  for (const char* line = strchr(text, '\n'); line; line = strchr(line + 1, '\n')) {
    unsigned long long address;
    uint32_t word;
    if (sscanf(line, " %llx %x", &address, &word) != 2) break;
    change_word(address, word);
  }
}

bool is_subcache(const wchar_t* name) {
  const std::wstring_view s(name);
  const std::wstring_view prefix(L"dyld_shared_cache_arm64e.");
  if (!s.starts_with(prefix)) return false;
  return !s.ends_with(L".atlas") && !s.ends_with(L".symbols") && !s.ends_with(L".map");
}

}  // namespace

int map(Info* out) {
  path::Resolved main_file;
  g_info = {};
  g_info.path = std::string(directory_of_cache()) + "/" + kMainFile;
  if (int error = path::resolve(g_info.path, true, &main_file)) return error;
  Header header;
  uint64_t base = UINT64_MAX;
  std::vector<Range> code;
  if (int error = map_file(main_file.host, &header, &base, &code)) return error;
  if (base == UINT64_MAX) return kEnoexec;
  FileInfo file;
  if (int error = file_info(main_file, &file)) return error;
  g_info.inode = file.inode;
  g_info.device = file.device;

  const std::wstring directory = main_file.host.substr(0, main_file.host.find_last_of(L"\\/") + 1);
  WIN32_FIND_DATAW entry;
  const HANDLE find = FindFirstFileW((directory + L"*").c_str(), &entry);
  if (find == INVALID_HANDLE_VALUE) return kEnoent;
  int error = 0;
  do {
    Header ignored;
    uint64_t lowest = UINT64_MAX;
    if (is_subcache(entry.cFileName)) error = map_file(directory + entry.cFileName, &ignored, &lowest, &code);
    if (error) logf("ikernel: cannot map a part of the shared cache (Darwin errno %d)", error);
  } while (!error && FindNextFileW(find, &entry));
  FindClose(find);
  if (error) return error;

  namespace gpu = idroid::gpu;
  const bool kept = gpu::present() && gpu::kept_from_here();
  // macOS has none of iOS's changes for a window server without the graphics card.
  if (!gpu::present()) apply_words(directory + L"idroid-cpu", header);
  else if (!idroid::identity::mac()) restore_metal_compositor();
  apply_words(directory + L"idroid-always", header);
  if (!gpu::present() || kept) apply_words(directory + L"idroid-cpu-apps", header);

  // It is the same in every process, and stays; but for one kept from the GPU.
  if (!kept)
    for (const Range& range : code) GuestCpu::share_code(range.address, range.size);

  g_info.base = base;
  g_info.size = header.at<uint64_t>(0xE8);
  const uint64_t dynamic_offset = header.at<uint64_t>(0x1F0), dynamic_size = header.at<uint64_t>(0x1F8);
  if (dynamic_offset && dynamic_size && !make_dynamic_region(base + dynamic_offset, space::round_up(dynamic_size)))
    return kEnomem;
  *out = g_info;
  return 0;
}

uint64_t signature() {
  path::Resolved main_file;
  if (path::resolve(std::string(directory_of_cache()) + "/" + kMainFile, true, &main_file)) return 0;
  WIN32_FIND_DATAW entry;
  const std::wstring directory = main_file.host.substr(0, main_file.host.find_last_of(L"\\/") + 1);
  const HANDLE find = FindFirstFileW((directory + L"*").c_str(), &entry);
  if (find == INVALID_HANDLE_VALUE) return 0;
  uint64_t sum = 0;  // in any order
  do {
    uint64_t one = 0xCBF29CE484222325;
    const auto add = [&](uint64_t v) { one = (one ^ v) * 0x100000001B3; one ^= one >> 32; };
    if (entry.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) continue;
    // The file's start: of a part of the cache that has its UUID, any other file is short.
    const FileHandle file(directory + entry.cFileName);
    uint8_t start[4096] = {};
    DWORD read = 0;
    if (file.handle == INVALID_HANDLE_VALUE || !ReadFile(file.handle, start, sizeof start, &read, nullptr)) continue;
    for (size_t i = 0; i < sizeof start; i += 8) {
      uint64_t word;
      memcpy(&word, start + i, sizeof word);
      add(word);
    }
    for (const wchar_t* c = entry.cFileName; *c; ++c) add(*c);
    add(uint64_t{entry.nFileSizeHigh} << 32 | entry.nFileSizeLow);
    sum += one;
  } while (FindNextFileW(find, &entry));
  FindClose(find);
  return sum;
}

const Info& info() { return g_info; }

}  // namespace idw::ikernel::shared_cache
