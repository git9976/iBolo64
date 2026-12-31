// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/file_info.h"

#include <windows.h>
#include <winternl.h>

#include <algorithm>
#include <cstddef>
#include <cstring>

#include "ikernel/volumes.h"
#include "xnu/identity.h"

namespace idw::ikernel {
namespace {

constexpr int64_t kEpoch = 116444736000000000;  // 1970 in host time
constexpr uint32_t kMobile = 501;

// ntdll's FILE_STAT_LX_INFORMATION.
struct StatLx {
  LARGE_INTEGER file_id, creation, last_access, last_write, change, allocation, end;
  ULONG attributes, reparse_tag, links, access, flags, uid, gid, mode, major, minor;
};
constexpr int kStatLxClass = 70;
constexpr ULONG kHasUid = 1, kHasGid = 2, kHasMode = 4, kHasDevice = 8;
constexpr uint32_t kCompressed = 0x20;  // UF_COMPRESSED: no file here is
constexpr uint32_t kRestricted = 0x80000;  // SF_RESTRICTED
struct Device {
  uint32_t flags, unused;
};

extern "C" NTSTATUS NTAPI NtSetEaFile(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG);

using QueryByName = NTSTATUS(NTAPI*)(POBJECT_ATTRIBUTES, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);

int error_of(NTSTATUS status) { return path::error_from_host(RtlNtStatusToDosError(status)); }

int query(HANDLE handle, StatLx* out) {
  IO_STATUS_BLOCK io;
  const NTSTATUS status =
      NtQueryInformationFile(handle, &io, out, sizeof *out, static_cast<FILE_INFORMATION_CLASS>(kStatLxClass));
  return status < 0 ? error_of(status) : 0;
}

// Without opening the file. False: ask in the usual way.
bool query(const std::wstring& host, StatLx* out, int* error) {
  static const auto by_name = reinterpret_cast<QueryByName>(
      reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQueryInformationByName")));
  if (!by_name || host.compare(0, 4, L"\\\\?\\")) return false;
  std::wstring native = host;
  native[1] = L'?';  // \??\ is the same place for the system itself
  UNICODE_STRING name;
  name.Buffer = native.data();
  name.Length = name.MaximumLength = static_cast<USHORT>(native.size() * sizeof(wchar_t));
  OBJECT_ATTRIBUTES object;
  InitializeObjectAttributes(&object, &name, OBJ_CASE_INSENSITIVE, nullptr, nullptr);
  IO_STATUS_BLOCK io;
  const NTSTATUS status = by_name(&object, &io, out, sizeof *out, static_cast<FILE_INFORMATION_CLASS>(kStatLxClass));
  constexpr auto kNameNotFound = static_cast<NTSTATUS>(0xC0000034), kPathNotFound = static_cast<NTSTATUS>(0xC000003A);
  *error = status < 0 ? error_of(status) : 0;
  return status >= 0 || status == kNameNotFound || status == kPathNotFound;
}

bool under(const std::string& guest, const char* directory) {
  const size_t n = strlen(directory);
  return !guest.compare(0, n, directory) && (guest.size() == n || guest[n] == '/');
}

HANDLE open_metadata(const std::wstring& host, DWORD access) {
  return CreateFileW(host.c_str(), access, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                     OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
}

void convert(const StatLx& s, const std::string& guest, FileInfo* out) {
  const auto& volume = volumes::of(guest);
  const bool directory = s.attributes & FILE_ATTRIBUTE_DIRECTORY;
  *out = {};
  out->device = volume.device;
  out->inode = volumes::is_root(volume, guest) ? volumes::kRootInode : static_cast<uint64_t>(s.file_id.QuadPart);
  out->links = s.links;
  uint16_t type = directory ? kModeDirectory : kModeRegular;
  if (!directory && (s.flags & kHasMode) && ((s.mode & kModeType) == kModeSocket || (s.mode & kModeType) == kModeFifo))
    type = s.mode & kModeType;
  out->mode = s.flags & kHasMode ? static_cast<uint16_t>(type | (s.mode & 07777)) : type | 0755;
  // The unpacked system keeps no owners; the user's home is the user's.
  out->uid = out->gid = under(guest, "/private/var/mobile") ? kMobile : 0;
  if (s.flags & kHasUid) out->uid = s.uid;
  if (s.flags & kHasGid) out->gid = s.gid;
  if (s.flags & kHasDevice) out->flags = s.major;
  if (restricted(guest)) out->flags = kRestricted;  // launchd takes system services from such files alone
  out->accessed = file_time(s.last_access.QuadPart);
  out->modified = file_time(s.last_write.QuadPart);
  out->changed = file_time(s.change.QuadPart);
  out->born = file_time(s.creation.QuadPart);
  if (!directory) {
    out->size = s.end.QuadPart;
    out->allocated = s.allocation.QuadPart;
  } else {
    out->size = 64;
  }
}

template <typename T>
size_t put_attribute(uint8_t* to, const char* name, const T& value, bool last) {
  // FILE_FULL_EA_INFORMATION, aligned to four bytes.
  const size_t length = strlen(name);
  const size_t size = (8 + length + 1 + sizeof value + 3) & ~size_t{3};
  const ULONG next = last ? 0 : static_cast<ULONG>(size);
  const USHORT value_size = sizeof value;
  memset(to, 0, size);
  memcpy(to, &next, 4);
  to[5] = static_cast<uint8_t>(length);
  memcpy(to + 6, &value_size, 2);
  memcpy(to + 8, name, length + 1);
  memcpy(to + 8 + length + 1, &value, sizeof value);
  return size;
}

}  // namespace

FileTime file_time(int64_t host) {
  const int64_t v = host - kEpoch;
  int64_t seconds = v / 10000000, rest = v % 10000000;
  if (rest < 0) --seconds, rest += 10000000;
  return {seconds, rest * 100};
}
int64_t host_time(const FileTime& t) { return t.seconds * 10000000 + t.nanoseconds / 100 + kEpoch; }

// The files SIP protects: the system volume, but not /usr/local or the volumes mounted below
// /System. Follows iDroid's kernel/darwin.cpp.
bool restricted(const std::string& guest) {
  if (!idroid::identity::mac()) return false;
  if (under(guest, "/System")) return !under(guest, "/System/Volumes/Data") && !under(guest, "/System/Volumes/Hardware");
  return (under(guest, "/usr") && !under(guest, "/usr/local")) || under(guest, "/bin") || under(guest, "/sbin");
}

int file_info(void* handle, const std::string& guest, FileInfo* out) {
  StatLx s;
  if (const int error = query(handle, &s)) return error;
  convert(s, guest, out);
  return 0;
}

int file_info(const path::Resolved& file, FileInfo* out) {
  StatLx s;
  int error;
  if (!query(file.host, &s, &error)) {
    const HANDLE handle = open_metadata(file.host, FILE_READ_ATTRIBUTES | FILE_READ_EA);
    if (handle == INVALID_HANDLE_VALUE) return path::error_from_host(GetLastError());
    error = query(handle, &s);
    CloseHandle(handle);
  }
  if (error) return error;
  convert(s, file.guest, out);
  std::string target;
  if ((s.attributes & FILE_ATTRIBUTE_SYSTEM) && path::read_link(file.host, &target)) {
    out->mode = kModeLink | 0755;
    out->size = static_cast<int64_t>(target.size());
    out->allocated = 0;
  }
  return 0;
}

int set_ownership(void* handle, const std::string& guest, const Ownership& ownership) {
  if (!ownership.uid && !ownership.gid && !ownership.mode && !ownership.flags) return 0;
  FileInfo info;
  if (const int error = file_info(handle, guest, &info)) return error;
  alignas(4) uint8_t list[96];
  size_t size = 0;
  int left = !!ownership.uid + !!ownership.gid + !!ownership.mode + !!ownership.flags;
  if (ownership.uid) size += put_attribute(list + size, "$LXUID", *ownership.uid, !--left);
  if (ownership.gid) size += put_attribute(list + size, "$LXGID", *ownership.gid, !--left);
  if (ownership.flags) size += put_attribute(list + size, "$LXDEV", Device{*ownership.flags & ~kCompressed, 0}, !--left);
  if (ownership.mode) {
    const uint32_t mode = (ownership.type ? ownership.type : info.mode & kModeType) | (*ownership.mode & 07777);
    size += put_attribute(list + size, "$LXMOD", mode, !--left);
  }
  IO_STATUS_BLOCK io;
  const NTSTATUS status = NtSetEaFile(handle, &io, list, static_cast<ULONG>(size));
  return status < 0 ? error_of(status) : 0;
}

int set_ownership(const path::Resolved& file, const Ownership& ownership) {
  const HANDLE handle = open_metadata(file.host, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA);
  if (handle == INVALID_HANDLE_VALUE) return path::error_from_host(GetLastError());
  const int error = set_ownership(handle, file.guest, ownership);
  CloseHandle(handle);
  return error;
}

uint32_t vnode_type(uint16_t mode) {
  switch (mode & kModeType) {
    case kModeRegular: return 1;
    case kModeDirectory: return 2;
    case kModeCharacter: return 4;
    case kModeLink: return 5;
    case kModeSocket: return 6;
    case kModeFifo: return 7;
    default: return 0;
  }
}

void fill_stat(const FileInfo& i, uint8_t out[kStatSize]) {
  struct Stat {
    int32_t device;
    uint16_t mode, links;
    uint64_t inode;
    uint32_t uid, gid;
    int32_t special;
    uint32_t pad;
    FileTime accessed, modified, changed, born;
    int64_t size, blocks;
    int32_t block_size;
    uint32_t flags, generation;
    int32_t spare;
    int64_t spares[2];
  } s{};
  static_assert(sizeof s == kStatSize);
  s.device = i.device;
  s.mode = i.mode;
  s.links = static_cast<uint16_t>(std::min<uint32_t>(i.links, UINT16_MAX));
  s.inode = i.inode;
  s.uid = i.uid;
  s.gid = i.gid;
  s.special = i.special;
  s.accessed = i.accessed;
  s.modified = i.modified;
  s.changed = i.changed;
  s.born = i.born;
  s.size = i.size;
  s.blocks = (i.allocated + 511) / 512;
  s.block_size = 4096;
  s.flags = i.flags;
  memcpy(out, &s, sizeof s);
}

}  // namespace idw::ikernel
