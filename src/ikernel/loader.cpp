// SPDX-License-Identifier: GPL-3.0-or-later
//
// The rules for slides, segments and the stack follow iDroid's kernel/loader.cpp
// (GPL-3.0-or-later).

#define _CRT_RAND_S
#include "ikernel/loader.h"

#include <stdlib.h>
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

#include "ikernel/path.h"
#include "kernel/macho.h"
#include "vm/guest_space.h"
#include "wrappers/guest_cpu.h"

namespace idw::loader {
namespace {

namespace macho = idroid::macho;
namespace space = guest_space;

constexpr int kEnoexec = 8, kEnomem = 12;
constexpr uint32_t kFileExecutable = 2, kFileDylinker = 7;
constexpr uint32_t kCodeSignature = 0x1D, kSegment64 = 0x19, kUnixThread = 0x5, kLoadDylinker = 0xE;
constexpr uint32_t kThreadState64 = 6;
constexpr uint32_t kPositionIndependent = 0x200000;

template <typename T>
T read_at(const uint8_t* p) {
  T v;
  memcpy(&v, p, sizeof v);
  return v;
}

uint32_t big32(const uint8_t* p) { return __builtin_bswap32(read_at<uint32_t>(p)); }

// A read-only view of a whole file.
struct FileView {
  explicit FileView(const std::wstring& path) {
    handle = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                         OPEN_EXISTING, 0, nullptr);
    LARGE_INTEGER length;
    if (handle == INVALID_HANDLE_VALUE || !GetFileSizeEx(handle, &length)) {
      error = ikernel::path::error_from_host(GetLastError());
      return;
    }
    const HANDLE section = CreateFileMappingW(handle, nullptr, PAGE_READONLY, 0, 0, nullptr);
    if (section) {
      data = static_cast<const uint8_t*>(MapViewOfFile(section, FILE_MAP_READ, 0, 0, 0));
      CloseHandle(section);
    }
    if (data) size = static_cast<uint64_t>(length.QuadPart);
    else error = kEnoexec;
  }
  ~FileView() {
    if (data) UnmapViewOfFile(data);
    if (handle != INVALID_HANDLE_VALUE) CloseHandle(handle);
  }
  HANDLE handle = INVALID_HANDLE_VALUE;
  const uint8_t* data = nullptr;
  uint64_t size = 0;
  int error = 0;
};

// Finds the arm64 slice of a universal file, preferring arm64e.
bool select_slice(const FileView& file, uint64_t* offset, uint64_t* size) {
  *offset = 0;
  *size = file.size;
  if (file.size < 8 || big32(file.data) != 0xCAFEBABE) return true;
  const uint64_t count = big32(file.data + 4);
  bool found = false;
  for (uint64_t i = 0; i < count && 8 + (i + 1) * 20 <= file.size; ++i) {
    const uint8_t* arch = file.data + 8 + i * 20;
    if (big32(arch) != macho::kCpuTypeArm64) continue;
    const uint64_t at = big32(arch + 8), length = big32(arch + 12);
    if (at > file.size || length > file.size - at) continue;
    const bool arm64e = (big32(arch + 4) & 0xFFFFFF) == 2;
    if (found && !arm64e) continue;
    *offset = at;
    *size = length;
    found = true;
    if (arm64e) break;
  }
  return found;
}

struct Segment {
  uint64_t address, size, file_offset, file_size;
  uint32_t protection;
};

bool map_segment(const FileView& file, uint64_t slice, const Segment& s, uint64_t address) {
  if (!s.file_size) return space::map(address, s.size, s.protection, true);
  const uint64_t offset = slice + s.file_offset;
  if ((address | offset) & (space::kPage - 1)) {
    // Built for smaller pages: a copy instead of a view.
    if (!space::map(address, s.size, space::kRead | space::kWrite, true)) return false;
    memcpy(reinterpret_cast<void*>(address), file.data + offset, s.file_size);
    return space::protect(address, s.size, s.protection);
  }
  const uint64_t mapped = space::round_up(s.file_size), whole = space::round_up(s.size);
  if (!space::map_file(address, mapped, space::kRead | space::kWrite, true, false, file.handle, offset)) return false;
  // The file goes on after the segment; memory does not.
  if (mapped > s.file_size) memset(reinterpret_cast<void*>(address + s.file_size), 0, mapped - s.file_size);
  if (!space::protect(address, mapped, s.protection)) return false;
  return whole <= mapped || space::map(address + mapped, whole - mapped, s.protection, true);
}

void find_image_info(const uint8_t* c, uint32_t length, uint64_t slide, Image* out) {
  if (strncmp(reinterpret_cast<const char*>(c + 8), "__DATA", 6)) return;
  const uint32_t sections = std::min(read_at<uint32_t>(c + 64), (length - 72) / 80);
  for (uint32_t i = 0; i < sections; ++i) {
    const uint8_t* s = c + 72 + i * 80;
    if (memcmp(s, "__all_image_info", 16)) continue;
    out->all_image_info = read_at<uint64_t>(s + 32) + slide;
    out->all_image_info_size = read_at<uint64_t>(s + 40);
  }
}

uint64_t random64() {
  unsigned int low = 0, high = 0;
  rand_s(&low);
  rand_s(&high);
  return uint64_t{high} << 32 | low;
}

// Stands for all of a signed program: the signature has the hashes of its pages.
void add_to_identity(uint64_t (&identity)[2], const uint8_t* data, uint64_t size) {
  for (uint64_t i = 0; i < size; i += 8) {
    uint64_t word = 0;
    memcpy(&word, data + i, std::min<uint64_t>(8, size - i));
    identity[0] = (identity[0] ^ word) * 0x9E3779B97F4A7C15;
    identity[0] ^= identity[0] >> 32;
    identity[1] = (identity[1] + word) * 0xD6E8FEB86659FD93;
    identity[1] ^= identity[1] >> 29;
  }
}

}  // namespace

int map_image(const std::wstring& host_path, Kind kind, uint64_t lowest, Image* out) {
  *out = {};
  const FileView file(host_path);
  if (file.error) return file.error;
  uint64_t slice, size;
  if (!select_slice(file, &slice, &size) || size < macho::kHeaderSize) return kEnoexec;
  const uint8_t* const base = file.data + slice;
  const macho::Header header = macho::parse_header(base);
  if (header.magic != macho::kMagic64 || header.cputype != macho::kCpuTypeArm64 ||
      header.filetype != (kind == Kind::kDylinker ? kFileDylinker : kFileExecutable) ||
      !macho::commands_in_file(header.sizeofcmds, size))
    return kEnoexec;

  // Everything is checked before the first change to memory.
  std::vector<Segment> segments;
  std::vector<std::pair<const uint8_t*, uint32_t>> data_commands;
  const uint8_t* const commands = base + macho::kHeaderSize;
  uint32_t offset = 0;
  uint64_t low = UINT64_MAX, high = 0;
  uint64_t identity[2] = {slice, header.sizeofcmds};
  bool is_signed = false;
  for (uint32_t i = 0; i < header.ncmds; ++i) {
    uint32_t command;
    const uint32_t length = macho::command_at(commands, header.sizeofcmds, offset, &command);
    if (!length) return kEnoexec;
    const uint8_t* c = commands + offset;
    offset += length;
    if (command == macho::kEncryptionInfo || command == macho::kEncryptionInfo64) {
      if (int error = macho::encrypted_errno(c, length)) return error;
    } else if (command == kLoadDylinker) {
      out->needs_dyld = true;
    } else if (command == kCodeSignature && length >= 16) {
      const uint64_t at = read_at<uint32_t>(c + 8), bytes = read_at<uint32_t>(c + 12);
      if (at > size || bytes > size - at) return kEnoexec;
      add_to_identity(identity, base + at, bytes);
      is_signed = bytes != 0;
    } else if (command == kUnixThread) {
      // cmd, cmdsize, flavor, count, then x0..x28, fp, lr, sp, pc
      if (length < 16 + 34 * 8 || read_at<uint32_t>(c + 8) != kThreadState64) return kEnoexec;
      out->entry = read_at<uint64_t>(c + 16 + 32 * 8);
    } else if (command == kSegment64) {
      if (length < 72) return kEnoexec;
      const Segment s{read_at<uint64_t>(c + 24), read_at<uint64_t>(c + 32), read_at<uint64_t>(c + 40),
                      read_at<uint64_t>(c + 48), read_at<uint32_t>(c + 60) & 7};
      if (!s.size || (kind == Kind::kExecutable && s.address < space::kLo)) continue;  // __PAGEZERO
      if (s.file_offset > size || s.file_size > size - s.file_offset || s.file_size > s.size ||
          s.address > space::g_hi || s.size > space::g_hi)
        return kEnoexec;
      segments.push_back(s);
      data_commands.emplace_back(c, length);
      low = std::min(low, s.address);
      high = std::max(high, s.address + s.size);
    }
  }
  if (segments.empty() || (low & (space::kPage - 1))) return kEnoexec;

  // Its own place lets what is translated of it be used by the next process as well.
  constexpr uint64_t kPrograms = 0x110000000, kLimit = kStackTop - kStackSize - space::kPage;
  const bool movable = kind == Kind::kDylinker || ((header.flags & kPositionIndependent) && out->needs_dyld);
  uint64_t place = 0;
  if (movable && is_signed) {
    add_to_identity(identity, base, macho::kHeaderSize + header.sizeofcmds);
    const std::wstring around = ikernel::path::beside_root(L"");
    const std::wstring name = host_path.starts_with(around) ? host_path.substr(around.size()) : std::wstring();
    place = GuestCpu::place_of_program(identity, space::round_up(high) - low, kPrograms, kLimit, name, static_cast<uint32_t>(kind));
  }
  uint64_t slide = 0;
  if (place && (kind != Kind::kDylinker || space::map(place, high - low, space::kNone, true))) {
    slide = place - low;
    for (const Segment& s : segments)
      if ((s.protection & space::kExec) && !(s.protection & space::kWrite)) GuestCpu::share_program_code(s.address + slide, s.size);
  } else if (kind == Kind::kDylinker) {
    const uint64_t at = space::map(lowest, high - low, space::kNone, false);
    if (!at) return kEnomem;
    slide = at - low;
  } else {
    if ((header.flags & kPositionIndependent) && out->needs_dyld && high + (space::kPage << 10) <= kLimit)
      slide = (1 + random64() % 0x3FF) * space::kPage;  // up to 16 MiB
    if (!space::contains(low + slide, high - low)) return kEnoexec;
  }
  for (size_t i = 0; i < segments.size(); ++i) {
    const Segment& s = segments[i];
    if (!map_segment(file, slice, s, s.address + slide)) return kEnomem;
    if (s.file_offset == 0 && s.file_size) out->header = s.address + slide;
    if (kind == Kind::kDylinker) find_image_info(data_commands[i].first, data_commands[i].second, slide, out);
  }
  if (out->entry) out->entry += slide;
  out->end = space::round_up(high + slide);
  return out->header && (out->entry || out->needs_dyld) ? 0 : kEnoexec;
}

uint64_t build_stack(const Image& image, const std::string& exec_path, const std::vector<std::string>& argv,
                     const std::vector<std::string>& envp, const std::vector<std::string>& apple) {
  const uint64_t low = kStackTop - kStackSize;
  if (!space::map(low - space::kPage, space::kPage, space::kNone, true) ||
      !space::map(low, kStackSize, space::kRead | space::kWrite, true))
    return 0;

  // Strings sit in ascending order below 16 zero bytes, the pointer block below them.
  // 8 zero bytes follow each group.
  const std::string executable = "executable_path=" + exec_path;
  uint64_t bytes = executable.size() + 1 + 3 * 16;
  for (const auto* list : {&argv, &envp, &apple})
    for (const auto& s : *list) bytes += s.size() + 1;
  const uint64_t pointers = 6 + argv.size() + envp.size() + apple.size();
  if (bytes > kStackSize / 2 || pointers > kStackSize / 4 / 8) return 0;

  uint64_t cursor = (kStackTop - 16 - bytes) & ~uint64_t{15};
  const uint64_t sp = (cursor - pointers * 8) & ~uint64_t{15};
  auto put = [&cursor](const std::string& s) {
    const uint64_t at = cursor;
    memcpy(reinterpret_cast<void*>(at), s.c_str(), s.size() + 1);
    cursor += s.size() + 1;
    return at;
  };
  auto end_group = [&cursor] { cursor = ((cursor + 7) & ~uint64_t{7}) + 8; };
  uint64_t* p = reinterpret_cast<uint64_t*>(sp);
  const uint64_t executable_at = put(executable);
  end_group();
  *p++ = image.header;
  *p++ = argv.size();
  for (const auto& s : argv) *p++ = put(s);
  *p++ = 0;
  for (const auto& s : envp) *p++ = put(s);
  *p++ = 0;
  end_group();
  *p++ = executable_at;
  for (const auto& s : apple) *p++ = put(s);
  *p++ = 0;
  return sp;
}

std::vector<std::string> apple_strings(const FileId& executable, const FileId& cache, uint32_t thread_port) {
  std::vector<std::string> out;
  auto add = [&out](const char* format, auto... values) {
    char text[160];
    snprintf(text, sizeof text, format, static_cast<unsigned long long>(values)...);
    out.emplace_back(text);
  };
  add("ptr_munge=0x%llx", random64());
  add("main_stack=0x%llx,0x%llx,0x%llx,0x0", kStackTop, kStackSize, kStackTop - kStackSize);
  add("executable_file=0x%llx,0x%llx", executable.device, executable.inode);
  add("dyld_file=0x%llx,0x%llx", cache.device, cache.inode);
  // The code signature is not read yet.
  add("executable_cdhash=%040llx", 0);
  add("executable_boothash=%040llx", 0);
  out.emplace_back("arm64e_abi=os");
  add("th_port=0x%llx", thread_port);
  add("stack_guard=0x%llx", random64() & ~uint64_t{0xFF});
  add("malloc_entropy=0x%llx,0x%llx", random64(), random64());
  return out;
}

}  // namespace idw::loader
