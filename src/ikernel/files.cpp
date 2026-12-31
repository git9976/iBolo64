// SPDX-License-Identifier: GPL-3.0-or-later
//
// What the calls answer follows iDroid's kernel/bsd.cpp and bsd_fs.cpp (GPL-3.0-or-later).

#define _CRT_RAND_S
#include "ikernel/files.h"

#include <stdlib.h>
#include <windows.h>
#include <winioctl.h>
#include <winternl.h>

#include <algorithm>
#include <cstddef>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "base/log.h"
#include "base/world.h"
#include "ikernel/attributes.h"
#include "ikernel/disk_images.h"
#include "ikernel/tty.h"
#include "ikernel/file_events.h"
#include "ikernel/file_info.h"
#include "ikernel/file_locks.h"
#include "ikernel/file_table.h"
#include "ikernel/path.h"
#include "ikernel/sockets.h"
#include "ikernel/volumes.h"
#include "kernel/gen/trap_names.inc"
#include "kernel/iokit.h"
#include "vm/guest_space.h"
#include "wrappers/guest_cpu.h"
#include "xnu/proc.h"
#include "xnu/vm.h"

namespace idw::ikernel::files {
namespace {

using namespace idroid::gen;
namespace space = guest_space;

constexpr int kEperm = 1, kEnoent = 2, kEio = 5, kEbadf = 9, kEnomem = 12, kEacces = 13, kEfault = 14, kEexist = 17,
              kExdev = 18, kEnotdir = 20, kEisdir = 21, kEinval = 22, kEnotty = 25, kEnospc = 28, kEspipe = 29,
              kErofs = 30, kErange = 34, kEagain = 35, kEnotsup = 45, kEloop = 62, kEnametoolong = 63,
              kEoverflow = 84, kEnoattr = 93;

// open() flags
constexpr uint32_t kAccessMode = 3, kWriteOnly = 1, kNonBlock = 4, kAppend = 8, kShareLock = 0x10,
                   kExclusiveLock = 0x20, kNoFollow = 0x100, kCreate = 0x200,
                   kTruncate = 0x400, kExclusive = 0x800, kDirectory = 0x100000, kSymlink = 0x200000,
                   kCloseOnExec = 0x1000000, kNoFollowAny = 0x20000000;
constexpr uint32_t kStatusFlags = kAccessMode | kAppend | kNonBlock;
// Flags of the ...at() calls.
constexpr int32_t kCurrentDirectory = -2;
constexpr uint32_t kAtNoFollow = 0x20, kAtFollow = 0x40, kAtRemoveDirectory = 0x80, kAtNoFollowAny = 0x800;

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;

SECURITY_ATTRIBUTES g_inherit{sizeof g_inherit, nullptr, TRUE};
std::atomic<uint32_t> g_umask{022};

int host_error() { return path::error_from_host(GetLastError()); }

int copy_string(uint64_t address, std::string* out) {
  out->clear();
  while (out->size() < 1024) {
    char part[64];
    const size_t n = std::min<uint64_t>(sizeof part, space::kPage - (address & (space::kPage - 1)));
    if (!space::copy_in(part, address, n)) return kEfault;
    if (const void* end = memchr(part, 0, n)) {
      out->append(part, static_cast<const char*>(end) - part);
      return 0;
    }
    out->append(part, n);
    address += n;
  }
  return kEnametoolong;
}

// Where a path of a call leads. `fd` is where a relative one starts.
struct Place {
  uint64_t address;
  int32_t fd = kCurrentDirectory;
  bool follow = true;
  bool no_links = false;
};
Place place_at(uint64_t fd, uint64_t address, uint32_t flags = 0) {
  return {address, static_cast<int32_t>(fd), !(flags & (kAtNoFollow | kAtNoFollowAny)), (flags & kAtNoFollowAny) != 0};
}

int resolve(const Place& place, path::Resolved* out) {
  std::string guest;
  if (const int error = copy_string(place.address, &guest)) return error;
  if (guest.empty() || guest[0] == '/' || place.fd == kCurrentDirectory)
    return path::resolve(guest, place.follow, out, nullptr, place.no_links);
  const FileRef base = file_of(place.fd);
  if (!base) return kEbadf;
  if (base->kind != Kind::kDirectory) return kEnotdir;
  return path::resolve(guest, place.follow, out, &base->guest_path, place.no_links);
}

// The volumes that are mounted read-only stay as they were unpacked.
int check_writable(const path::Resolved& r) {
  constexpr uint32_t kReadOnly = 1;
  return path::sealed() && (volumes::of(r.guest).flags & kReadOnly) ? kErofs : 0;  // not "/" with SIP off
}
int resolve_to_change(const Place& place, path::Resolved* out) {
  const int error = resolve(place, out);
  return error ? error : check_writable(*out);
}

// The file of an open descriptor, by its path of now.
int resolve_open(const File& file, path::Resolved* out) {
  if (file.kind != Kind::kFile && file.kind != Kind::kDirectory) return kEinval;
  std::string guest;
  if (path::path_of_handle(file.handle, &guest)) guest = file.guest_path;
  return path::resolve(guest, false, out);
}

// ---- devices ----

struct DeviceName {
  std::string path;
  Device device;
  int32_t number;
  uint64_t inode;
  uint16_t mode;
};
constexpr struct {
  const char* path;
  Device device;
  int32_t number;
} kDevices[] = {
    {"/dev/console", Device::kConsole, 0x0000000},   {"/dev/null", Device::kNull, 0x3000002},
    {"/dev/zero", Device::kZero, 0x3000003},         {"/dev/random", Device::kRandom, 0x11000000},
    {"/dev/urandom", Device::kRandom, 0x11000001},   {"/dev/fsevents", Device::kFileEvents, 0xD000000},
};
std::optional<DeviceName> device_of(const std::string& guest) {
  if (guest.compare(0, 5, "/dev/")) return {};
  if (tty::Node node; tty::node(guest, &node))
    return DeviceName{guest, Device::kTerminal, static_cast<int32_t>(node.number), 0x500 + (node.number >> 24) * 64 + (node.number & 0xFF),
                      static_cast<uint16_t>(kModeCharacter | node.permissions)};
  for (const auto& d : kDevices)
    if (guest == d.path)
      return DeviceName{guest, d.device, d.number, 300 + static_cast<uint64_t>(&d - kDevices),
                        static_cast<uint16_t>(kModeCharacter | (d.device == Device::kConsole      ? 0600
                                                                : d.device == Device::kFileEvents ? 0644
                                                                                                  : 0666))};
  // The disks that IOKit has: a block device and a raw one each.
  bool raw;
  uint32_t number;
  if (!idroid::iokit::disk_node(guest.c_str() + 5, &raw, &number)) return {};
  return DeviceName{guest, Device::kDisk, static_cast<int32_t>(number), 0x300 + (number & 0xFF) * 2 + raw,
                    static_cast<uint16_t>((raw ? kModeCharacter : kModeBlock) | 0640)};
}
FileInfo device_info(const DeviceName& device) {
  constexpr uint32_t kOperator = 5;
  FileInfo info;
  info.device = volumes::of(device.path).device;
  info.special = device.number;
  info.inode = device.inode;
  info.mode = device.mode;
  if (device.device == Device::kDisk) info.gid = kOperator;
  if (tty::Node node; device.device == Device::kTerminal && tty::node(device.path, &node)) info.uid = node.uid, info.gid = node.gid;
  return info;
}

int open_device(const DeviceName& device, uint32_t flags, FileRef* out) {
  if (device.device == Device::kTerminal) return tty::open(device.path, flags, out);
  auto file = std::make_shared<File>();
  if (device.device == Device::kDisk) {
    // What a disk itself holds is an image beside the root. (The files on it are the host's.)
    constexpr int kEnxio = 6;
    const std::string name = device.path.substr(device.path.rfind('/') + ((device.mode & kModeType) == kModeCharacter ? 2 : 1));
    const uint32_t mode = flags & kAccessMode;
    file->handle = CreateFileW(path::beside_root(L"disks\\" + std::wstring(name.begin(), name.end())).c_str(),
                               (mode == kWriteOnly ? 0 : GENERIC_READ) | (mode ? GENERIC_WRITE : 0), kShareAll, &g_inherit,
                               OPEN_EXISTING, 0, nullptr);
    if (file->handle == INVALID_HANDLE_VALUE) return kEnxio;
    file->kind = Kind::kFile;
    file->device = Device::kDisk;
    file->flags = flags & kStatusFlags;
    file->guest_path = device.path;
    *out = std::move(file);
    return 0;
  }
  file->kind = Kind::kDevice;
  file->device = device.device;
  file->flags = flags & kStatusFlags;
  file->guest_path = device.path;
  if (device.device == Device::kConsole &&
      !DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_ERROR_HANDLE), GetCurrentProcess(), &file->handle, 0,
                       TRUE, DUPLICATE_SAME_ACCESS))
    return host_error();
  *out = std::move(file);
  return 0;
}

// ---- open, read, write ----

Ownership of_creator(uint32_t mode) {
  const auto& cred = idroid::proc::cred();
  return {cred.euid, cred.egid, static_cast<uint16_t>(mode & 07777 & ~g_umask), 0, {}};
}

int open_object(const path::Resolved& r, uint32_t flags, uint32_t mode_bits, FileRef* out) {
  if (r.guest.starts_with("/dev/bpf") && r.guest.size() == 9) return sockets::open_packets(flags, out);
  // The PC's one webcam is behind every lens.
  for (const char* lens : {"/dev/idroid-camera-stream", "/dev/idroid-camera-front-stream"})
    if (r.guest == lens) return sockets::open_camera(flags, out);
  const uint32_t mode = flags & kAccessMode;
  if (mode == kAccessMode) return kEinval;
  if (const auto device = device_of(r.guest)) return open_device(*device, flags, out);
  if (!mode) disk_images::opening(r);
  auto file = std::make_shared<File>();
  file->flags = flags & kStatusFlags;

  const DWORD attributes = GetFileAttributesW(r.host.c_str());
  const bool exists = attributes != INVALID_FILE_ATTRIBUTES;
  const bool directory = exists && (attributes & FILE_ATTRIBUTE_DIRECTORY);
  if (exists) {
    if ((flags & kCreate) && (flags & kExclusive)) return kEexist;
    std::string target;
    if (!(flags & kSymlink) && (attributes & FILE_ATTRIBUTE_SYSTEM) && path::read_link(r.host, &target))
      return kEloop;
    if (directory && (mode || (flags & kCreate))) return kEisdir;
    if (!directory && (flags & kDirectory)) return kEnotdir;
  }
  if (mode || (flags & kTruncate) || (!exists && (flags & kCreate)))
    if (const int error = check_writable(r)) return error;
  DWORD access = FILE_READ_EA | FILE_READ_ATTRIBUTES;  // fstat() needs no right to read
  if (mode != kWriteOnly) access |= GENERIC_READ;
  if (mode) access |= GENERIC_WRITE;
  if (flags & kTruncate) access |= FILE_WRITE_DATA;
  // The owner is written with the handle that makes the file, so nobody sees it without.
  if (!exists && (flags & kCreate)) access |= FILE_WRITE_EA;
  const DWORD disposition = !(flags & kCreate) || directory ? OPEN_EXISTING
                            : flags & kExclusive            ? CREATE_NEW
                                                            : OPEN_ALWAYS;
  file->handle = CreateFileW(r.host.c_str(), access, kShareAll, &g_inherit, disposition,
                             FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  const DWORD opened = GetLastError();
  if (file->handle == INVALID_HANDLE_VALUE) return path::error_from_host(opened);
  if ((flags & kCreate) && opened != ERROR_ALREADY_EXISTS)
    if (const int error = set_ownership(file->handle, r.guest, of_creator(mode_bits))) return error;
  file->kind = directory ? Kind::kDirectory : Kind::kFile;
  if (flags & (kShareLock | kExclusiveLock)) {
    const auto type = flags & kExclusiveLock ? file_locks::Type::kExclusive : file_locks::Type::kShared;
    if (const int error = file_locks::set_whole(*file, type, !(flags & kNonBlock))) return error;
  }
  if ((flags & kTruncate) && !space::set_file_size(file->handle, 0)) return host_error();
  file->guest_path = r.guest;
  *out = std::move(file);
  return 0;
}
Result open_resolved(const path::Resolved& r, uint32_t flags, uint32_t mode_bits) {
  FileRef file;
  const int error = open_object(r, flags, mode_bits, &file);
  return error ? Result{error} : install(std::move(file), flags & kCloseOnExec);
}

bool follows(uint32_t flags) {
  return !(flags & (kNoFollow | kSymlink | kNoFollowAny)) && !((flags & kCreate) && (flags & kExclusive));
}

Result open_file(Place place, uint32_t flags, uint32_t mode) {
  place.no_links = flags & kNoFollowAny;
  place.follow = follows(flags);
  path::Resolved r;
  if (const int error = resolve(place, &r)) return {error};
  return open_resolved(r, flags, mode);
}

Result open_by_inode(uint64_t volume_address, uint64_t inode_address, uint32_t flags) {
  int32_t volume[2];
  uint64_t inode;
  if (!space::copy_in(volume, volume_address, sizeof volume) || !space::copy_in(&inode, inode_address, sizeof inode))
    return {kEfault};
  std::string guest;
  if (inode == volumes::kRootInode) {
    const volumes::Volume* v = volumes::by_device(volume[0]);
    if (!v) return {kEnoent};
    guest = v->on;
  } else if (const int error = path::path_of_inode(inode, &guest)) {
    return {error};
  }
  path::Resolved r;
  if (const int error = path::resolve(guest, false, &r)) return {error};
  return open_resolved(r, flags & ~(kCreate | kExclusive), 0);
}

// What a pipe has to read or room to write. A reader learns of the end from ReadFile.
bool pipe_ready(HANDLE pipe, bool write) {
  if (!write) {
    DWORD ready = 0;
    return !PeekNamedPipe(pipe, nullptr, 0, nullptr, &ready, nullptr) || ready;
  }
  struct PipeInformation {
    ULONG type, configuration, most, current, in_quota, readable, out_quota, writable, state, end;
  } information;
  constexpr int kPipeLocalInformation = 24;
  IO_STATUS_BLOCK io;
  return NtQueryInformationFile(pipe, &io, &information, sizeof information,
                                static_cast<FILE_INFORMATION_CLASS>(kPipeLocalInformation)) < 0 ||
         information.writable;
}

Result device_transfer(File& file, uint8_t* memory, uint32_t size, bool write) {
  switch (file.device) {
    case Device::kConsole: {
      if (!write) return {0, 0};
      DWORD done = 0;
      return WriteFile(file.handle, memory, size, &done, nullptr) ? Result{0, done} : Result{host_error()};
    }
    case Device::kNull: return {0, write ? size : 0};
    case Device::kFileEvents: return {kEio};  // only its watchers are read
    case Device::kZero:
      if (!write) memset(memory, 0, size);
      return {0, size};
    default:
      if (!write)
        for (uint32_t i = 0; i < size; i += 4) {
          unsigned word;
          rand_s(&word);
          memcpy(memory + i, &word, std::min<uint32_t>(4, size - i));
        }
      return {0, size};
  }
}

// Reads or writes at the file's position, or at *offset without moving it.
Result transfer(File& file, void* memory, uint32_t size, bool write, const uint64_t* offset) {
  const uint32_t flags = file.flags, mode = flags & kAccessMode;
  if (write ? !mode : mode == kWriteOnly) return {kEbadf};
  if (file.kind == Kind::kDirectory) return {kEisdir};
  if (file.kind == Kind::kDevice) return device_transfer(file, static_cast<uint8_t*>(memory), size, write);
  if (offset && file.kind != Kind::kFile) return {kEspipe};
  if (file.kind == Kind::kChannel) return sockets::transfer(file, memory, size, write);
  if (!size) return {};
  DWORD done = 0;
  bool ok;
  auto transfer_once = [&](OVERLAPPED* at) {
    return write ? WriteFile(file.handle, memory, size, &done, at) : ReadFile(file.handle, memory, size, &done, at);
  };
  if (file.kind == Kind::kPipe) {
    if ((flags & kNonBlock) && !pipe_ready(file.handle, write)) return {kEagain};
    world::Blocking blocking;
    ok = transfer_once(nullptr);
  } else if (offset) {
    // The host moves the position even when an offset is given.
    Guard guard(file.position);
    LARGE_INTEGER zero{}, old;
    if (!SetFilePointerEx(file.handle, zero, &old, FILE_CURRENT)) return {host_error()};
    OVERLAPPED at{};
    at.Offset = static_cast<DWORD>(*offset);
    at.OffsetHigh = static_cast<DWORD>(*offset >> 32);
    ok = transfer_once(&at);
    const DWORD error = GetLastError();
    SetFilePointerEx(file.handle, old, nullptr, FILE_BEGIN);
    SetLastError(error);
  } else {
    Guard guard(file.position);
    OVERLAPPED end{};
    end.Offset = end.OffsetHigh = 0xFFFFFFFF;  // append, whatever others write
    ok = transfer_once(write && (flags & kAppend) ? &end : nullptr);
  }
  if (ok) {
    if (write && file.kind == Kind::kFile) space::file_written(file.handle);
    return {0, done};
  }
  const DWORD error = GetLastError();
  if (!write && (error == ERROR_HANDLE_EOF || error == ERROR_BROKEN_PIPE)) return {0, 0};
  return {error == ERROR_NOACCESS ? kEfault : path::error_from_host(error)};
}

Result transfer(uint64_t fd, uint64_t buffer, uint64_t size, bool write, const uint64_t* offset = nullptr) {
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  if (size > INT32_MAX) return {kEinval};
  if (size && !space::accessible(buffer, size, !write)) return {kEfault};
  return transfer(*file, reinterpret_cast<void*>(buffer), static_cast<uint32_t>(size), write, offset);
}

// The pieces go through one buffer, as the call must not be split.
Result transfer_pieces(uint64_t fd, uint64_t list, uint64_t count, bool write, const uint64_t* offset = nullptr) {
  struct Piece {
    uint64_t address, size;
  };
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  if (!count || count > 1024) return {kEinval};
  std::vector<Piece> pieces(count);
  if (!space::copy_in(pieces.data(), list, count * sizeof(Piece))) return {kEfault};
  uint64_t size = 0;
  for (const Piece& p : pieces) {
    if (p.size > INT32_MAX - size) return {kEinval};
    if (p.size && !space::accessible(p.address, p.size, !write)) return {kEfault};
    size += p.size;
  }
  std::vector<uint8_t> all(size);
  if (write) {
    uint8_t* to = all.data();
    for (const Piece& p : pieces) {
      if (p.size && !space::copy_in(to, p.address, p.size)) return {kEfault};
      to += p.size;
    }
  }
  const Result r = transfer(*file, all.data(), static_cast<uint32_t>(size), write, offset);
  if (!write && !r.error) {
    uint64_t left = r.value;
    const uint8_t* from = all.data();
    for (const Piece& p : pieces) {
      const uint64_t n = std::min(left, p.size);
      if (n && !space::copy_out(p.address, from, n)) return {kEfault};
      from += n;
      left -= n;
    }
  }
  return r;
}

Result seek(uint64_t fd, uint64_t offset, uint32_t whence) {
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  if (file->kind == Kind::kDevice) return {};
  if (file->kind == Kind::kPipe || file->kind == Kind::kChannel) return {kEspipe};
  if (whence > 2) return {kEinval};  // SEEK_HOLE and SEEK_DATA are missing
  Guard guard(file->position);
  if (file->kind == Kind::kDirectory) {
    const int64_t at = static_cast<int64_t>(offset) + (whence == 1 ? static_cast<int64_t>(file->next_entry) : 0);
    if (whence == 2 || at < 0) return {kEinval};
    file->next_entry = static_cast<size_t>(at);
    return {0, static_cast<uint64_t>(at)};
  }
  LARGE_INTEGER to, at;
  to.QuadPart = static_cast<int64_t>(offset);
  if (!SetFilePointerEx(file->handle, to, &at, whence)) return {host_error()};
  return {0, static_cast<uint64_t>(at.QuadPart)};
}

int set_size(HANDLE handle, uint64_t size) {
  if (static_cast<int64_t>(size) < 0) return kEinval;
  return space::set_file_size(handle, size) ? 0 : host_error();
}

// ---- information ----

int open_info(const File& file, FileInfo* out) {
  switch (file.kind) {
    case Kind::kFile:
    case Kind::kDirectory:
      if (file.device != Device::kDisk) return file_info(file.handle, file.guest_path, out);
      [[fallthrough]];
    case Kind::kDevice:
      if (const auto device = device_of(file.guest_path)) {
        *out = device_info(*device);
        return 0;
      }
      *out = {};
      out->mode = kModeCharacter | 0620;
      return 0;
    case Kind::kPipe:
      *out = {};
      out->mode = kModeFifo | 0600;
      out->inode = reinterpret_cast<uint64_t>(&file);
      return 0;
    case Kind::kChannel: sockets::describe(file, out); return 0;
    case Kind::kQueue:
    case Kind::kSemaphore:
    case Kind::kNetworkPaths:
      *out = {};
      out->mode = kModeFifo;
      return 0;
  }
  return kEbadf;
}

int path_info(const path::Resolved& r, FileInfo* out) {
  if (const auto device = device_of(r.guest)) {
    *out = device_info(*device);
    return 0;
  }
  return file_info(r, out);
}

int give_stat(const FileInfo& info, uint64_t to) {
  uint8_t stat[kStatSize];
  fill_stat(info, stat);
  return space::copy_out(to, stat, sizeof stat) ? 0 : kEfault;
}
int stat_path(const Place& place, uint64_t to) {
  path::Resolved r;
  FileInfo info;
  if (const int error = resolve(place, &r)) return error;
  if (const int error = path_info(r, &info)) return error;
  return give_stat(info, to);
}
int stat_open(uint64_t fd, uint64_t to) {
  const FileRef file = file_of(fd);
  if (!file) return kEbadf;
  FileInfo info;
  if (const int error = open_info(*file, &info)) return error;
  return give_stat(info, to);
}

int check_exists(const Place& place) {
  path::Resolved r;
  if (const int error = resolve(place, &r)) return error;
  if (device_of(r.guest)) return 0;
  return GetFileAttributesW(r.host.c_str()) != INVALID_FILE_ATTRIBUTES ? 0 : host_error();
}

// accessx_np(): descriptors of 16 bytes (place of the name, wanted rights), then the names. Place 0
// is the name before. One errno for each.
int check_many(uint64_t entries, uint64_t size, uint64_t results) {
  constexpr size_t kEntry = 16, kMost = 65536;
  if (size < kEntry || size > kMost) return kEinval;
  std::vector<uint8_t> all(size);
  if (!space::copy_in(all.data(), entries, size)) return kEfault;
  uint32_t end;
  memcpy(&end, all.data(), sizeof end);
  if (end < kEntry || end > size) return kEinval;
  uint32_t name = 0;
  std::vector<int32_t> out;
  for (uint32_t at = 0; at + kEntry <= end; at += kEntry) {
    uint32_t place;
    memcpy(&place, &all[at], sizeof place);
    if (place) name = place;
    if (name >= size || !memchr(&all[name], 0, size - name)) return kEinval;
    out.push_back(check_exists({entries + name}));
  }
  return space::copy_out(results, out.data(), out.size() * sizeof(int32_t)) ? 0 : kEfault;
}

int give_statfs(const std::string& guest, uint64_t to) {
  uint8_t data[volumes::kStatfsSize];
  volumes::fill_statfs(volumes::of(guest), data);
  return space::copy_out(to, data, sizeof data) ? 0 : kEfault;
}
Result list_volumes(uint64_t to, uint64_t size) {
  int mounted;
  const volumes::Volume* all = volumes::table(&mounted);
  if (!to) return {0, static_cast<uint64_t>(mounted)};
  if (static_cast<int64_t>(size) < 0) return {kEinval};
  const uint64_t count = std::min<uint64_t>(size / volumes::kStatfsSize, mounted);
  for (uint64_t i = 0; i < count; ++i)
    if (const int error = give_statfs(all[i].on, to + i * volumes::kStatfsSize)) return {error};
  return {0, count};
}

Result path_of_id(uint64_t buffer, uint64_t size, uint64_t volume_address, uint64_t inode) {
  int32_t volume[2];
  if (!space::copy_in(volume, volume_address, sizeof volume)) return {kEfault};
  const volumes::Volume* v = volumes::by_device(volume[0]);
  if (!v) return {kEnoent};
  std::string guest = v->on;
  if (inode != volumes::kRootInode)
    if (const int error = path::path_of_inode(inode, &guest)) return {error};
  if (guest.size() + 1 > size) return {kEnospc};
  return space::copy_out(buffer, guest.c_str(), guest.size() + 1) ? Result{0, guest.size() + 1} : Result{kEfault};
}

Result path_limit(uint64_t name) {
  switch (name) {
    case 1: return {0, 32767};                                          // LINK_MAX
    case 2: case 3: case 5: case 10: return {0, name == 10 ? 255u : 1024u};  // MAX_CANON, MAX_INPUT, PATH_MAX
    case 4: return {0, 255};                                            // NAME_MAX
    case 6: return {0, 512};                                            // PIPE_BUF
    case 7: case 8: return {0, 200112};                                 // CHOWN_RESTRICTED, NO_TRUNC
    case 9: return {0, 255};                                            // VDISABLE
    case 11: case 12: case 13: case 14: case 15: return {0, 1};         // case rules, security, links
    case 18: return {0, 64};                                            // FILESIZEBITS
    case 20: case 22: case 23: case 27: return {0, 4096};               // transfer and hole sizes
    case 24: return {0, 1023};                                          // SYMLINK_MAX
    case 26: return {0, 31};                                            // XATTR_SIZE_BITS
    default: return {kEinval};
  }
}

// ---- attribute lists ----

Result give_attributes(const path::Resolved& r, const FileInfo& info, uint64_t list_address, uint64_t buffer,
                       uint64_t size, uint64_t options) {
  attributes::List list;
  if (!space::copy_in(&list, list_address, sizeof list)) return {kEfault};
  std::vector<uint8_t> packed;
  if (const int error = attributes::pack(r, info, list, options, &packed)) return {error};
  if (packed.size() > size && !(options & attributes::kReportFullSize)) {
    const auto cut = static_cast<uint32_t>(size);
    memcpy(packed.data(), &cut, sizeof cut);
  }
  const size_t n = std::min<uint64_t>(size, packed.size());
  return {space::copy_out(buffer, packed.data(), n) ? 0 : kEfault};
}

Result attributes_of_path(Place place, uint64_t list, uint64_t buffer, uint64_t size, uint64_t options) {
  place.follow = !(options & (attributes::kNoFollow | attributes::kNoFollowAny));
  place.no_links = options & attributes::kNoFollowAny;
  path::Resolved r;
  FileInfo info;
  if (const int error = resolve(place, &r)) return {error};
  if (const int error = path_info(r, &info)) return {error};
  return give_attributes(r, info, list, buffer, size, options);
}
Result attributes_of_open(uint64_t fd, uint64_t list, uint64_t buffer, uint64_t size, uint64_t options) {
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  path::Resolved r;
  FileInfo info;
  if (const int error = resolve_open(*file, &r)) return {error};
  if (const int error = open_info(*file, &info)) return {error};
  return give_attributes(r, info, list, buffer, size, options);
}

int read_entries(File& directory) {
  constexpr DWORD kBuffer = 64 * 1024;
  std::vector<uint64_t> buffer(kBuffer / 8);
  directory.entries.clear();
  auto kind = FileIdBothDirectoryRestartInfo;
  while (GetFileInformationByHandleEx(directory.handle, kind, buffer.data(), kBuffer)) {
    kind = FileIdBothDirectoryInfo;
    const auto* at = reinterpret_cast<const uint8_t*>(buffer.data());
    for (;;) {
      const auto* e = reinterpret_cast<const FILE_ID_BOTH_DIR_INFO*>(at);
      // Only links have the system attribute (see path.h).
      const uint16_t mode = e->FileAttributes & FILE_ATTRIBUTE_DIRECTORY ? kModeDirectory
                            : e->FileAttributes & FILE_ATTRIBUTE_SYSTEM  ? kModeLink
                                                                         : kModeRegular;
      directory.entries.push_back({path::guest_name(e->FileName, e->FileNameLength / sizeof(wchar_t)),
                                   static_cast<uint64_t>(e->FileId.QuadPart), directory_type(mode)});
      if (!e->NextEntryOffset) break;
      at += e->NextEntryOffset;
    }
  }
  return GetLastError() == ERROR_NO_MORE_FILES ? 0 : host_error();
}

int open_directory(uint64_t fd, FileRef* out) {
  *out = file_of(fd);
  return !*out ? kEbadf : (*out)->kind != Kind::kDirectory ? kEnotdir : 0;
}

// getdirentries64(fd, buffer, size, &position)
Result list_directory(uint64_t fd, uint64_t buffer, uint64_t size, uint64_t position) {
  constexpr uint32_t kEndFlag = 1, kFlagsFrom = 1024;  // a large buffer ends with a flag word
  FileRef file;
  if (const int error = open_directory(fd, &file)) return {error};
  if (size > INT32_MAX) size = INT32_MAX;
  const bool with_flags = size >= kFlagsFrom;
  const uint64_t room = with_flags ? size - 4 : size;
  Guard guard(file->position);
  if (!file->next_entry || file->entries.empty())
    if (const int error = read_entries(*file)) return {error};
  const uint64_t start = file->next_entry;
  std::vector<uint8_t> out;
  size_t i = start;
  for (; i < file->entries.size(); ++i) {
    const DirectoryEntry& e = file->entries[i];
    // struct dirent: inode, offset of the next, record length, name length, type, name.
    const auto length = static_cast<uint16_t>((21 + e.name.size() + 1 + 7) & ~size_t{7});
    if (out.size() + length > room) break;
    const uint64_t next = i + 1;
    const auto name_length = static_cast<uint16_t>(e.name.size());
    const size_t at = out.size();
    out.resize(at + length);
    memcpy(&out[at], &e.inode, 8);
    memcpy(&out[at + 8], &next, 8);
    memcpy(&out[at + 16], &length, 2);
    memcpy(&out[at + 18], &name_length, 2);
    out[at + 20] = e.type;
    memcpy(&out[at + 21], e.name.data(), e.name.size());
  }
  if (out.empty() && i < file->entries.size()) return {kEinval};
  if (!out.empty() && !space::copy_out(buffer, out.data(), out.size())) return {kEfault};
  if (position && !space::copy_out(position, &start, sizeof start)) return {kEfault};
  if (with_flags) {
    const uint32_t flags = i >= file->entries.size() ? kEndFlag : 0;
    if (!space::copy_out(buffer + room, &flags, sizeof flags)) return {kEfault};
  }
  file->next_entry = i;
  return {0, out.size()};
}

// getattrlistbulk(fd, list, buffer, size, options): one record for each entry.
Result list_attributes(uint64_t fd, uint64_t list_address, uint64_t buffer, uint64_t size, uint64_t options) {
  constexpr uint64_t kSnapshots = 0x40;
  FileRef file;
  if (const int error = open_directory(fd, &file)) return {error};
  if (options & kSnapshots) return {};
  attributes::List list;
  if (!space::copy_in(&list, list_address, sizeof list)) return {kEfault};
  constexpr uint32_t kRequired = attributes::kName | attributes::kReturned;
  if (list.volume || (list.common & kRequired) != kRequired) return {kEinval};
  path::Resolved directory;
  if (const int error = resolve_open(*file, &directory)) return {error};
  Guard guard(file->position);
  if (!file->next_entry || file->entries.empty())
    if (const int error = read_entries(*file)) return {error};
  uint64_t used = 0, count = 0;
  for (; file->next_entry < file->entries.size(); ++file->next_entry) {
    const std::string& name = file->entries[file->next_entry].name;
    if (name == "." || name == "..") continue;
    path::Resolved r;
    FileInfo info;
    std::vector<uint8_t> packed;
    if (path::resolve(name, false, &r, &directory.guest) || path_info(r, &info)) continue;  // it is gone
    if (const int error = attributes::pack(r, info, list, options | attributes::kExtended, &packed)) return {error};
    packed.resize((packed.size() + 7) & ~size_t{7});
    const auto length = static_cast<uint32_t>(packed.size());
    memcpy(packed.data(), &length, sizeof length);
    if (used + length > size) {
      if (!count) return {kErange};
      break;
    }
    if (!space::copy_out(buffer + used, packed.data(), length)) return {kEfault};
    used += length;
    ++count;
  }
  return {0, count};
}

int set_times(const path::Resolved& r, const FileTime* accessed, const FileTime* modified, const FileTime* born) {
  if (const int error = check_writable(r)) return error;
  const HANDLE handle = CreateFileW(r.host.c_str(), FILE_WRITE_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return host_error();
  FILE_BASIC_INFO info{};  // zero leaves a time as it is
  if (accessed) info.LastAccessTime.QuadPart = host_time(*accessed);
  if (modified) info.LastWriteTime.QuadPart = host_time(*modified);
  if (born) info.CreationTime.QuadPart = host_time(*born);
  const bool ok = SetFileInformationByHandle(handle, FileBasicInfo, &info, sizeof info);
  const int error = ok ? 0 : host_error();
  CloseHandle(handle);
  return error;
}

// setattrlist(): owner, mode, flags and times are kept, what else can be set is accepted.
int set_attributes(const path::Resolved& r, uint64_t list_address, uint64_t buffer, uint64_t size) {
  constexpr uint32_t kSettable = 0x51C7FF00;
  attributes::List list;
  if (!space::copy_in(&list, list_address, sizeof list)) return kEfault;
  if ((list.common & ~kSettable) || list.directory || list.fork || size > 8192) return kEinval;
  std::vector<uint8_t> data(size);
  if (size && !space::copy_in(data.data(), buffer, size)) return kEfault;
  size_t at = 0;
  bool short_buffer = false;
  auto take = [&](void* to, size_t n) {
    if (at + n > data.size()) {
      short_buffer = true;
      return;
    }
    if (to) memcpy(to, &data[at], n);
    at += n;
  };
  FileTime born{}, modified{}, accessed{};
  Ownership ownership;
  uint32_t word = 0;
  for (uint32_t bit = 0x100; bit && bit <= 0x40000000; bit <<= 1) {
    if (!(list.common & bit)) continue;
    switch (bit) {
      case 0x200: take(&born, 16); break;
      case 0x400: take(&modified, 16); break;
      case 0x1000: take(&accessed, 16); break;
      case 0x800: case 0x2000: case 0x10000000: take(nullptr, 16); break;
      case 0x4000: take(nullptr, 32); break;
      case 0x8000: take(&word, 4), ownership.uid = word; break;
      case 0x10000: take(&word, 4), ownership.gid = word; break;
      case 0x40000: take(&word, 4), ownership.flags = word; break;
      case 0x20000: take(&word, 4), ownership.mode = static_cast<uint16_t>(word); break;
      case 0x400000: take(nullptr, 8); break;
      case 0x800000: case 0x1000000: take(nullptr, 16); break;
      default: take(nullptr, 4); break;
    }
  }
  if (short_buffer) return kEinval;
  if (const int error = check_writable(r)) return error;
  if (const int error = set_ownership(r, ownership)) return error;
  if (!(list.common & 0x1600)) return 0;
  return set_times(r, list.common & 0x1000 ? &accessed : nullptr, list.common & 0x400 ? &modified : nullptr,
                   list.common & 0x200 ? &born : nullptr);
}

Result use_times(const path::Resolved& r, uint64_t address) {
  FILETIME now;
  GetSystemTimePreciseAsFileTime(&now);
  FileTime t[2];
  t[0] = t[1] = file_time(static_cast<int64_t>(static_cast<uint64_t>(now.dwHighDateTime) << 32 | now.dwLowDateTime));
  if (address) {
    struct {
      int64_t seconds;
      int32_t microseconds, pad;
    } given[2];
    if (!space::copy_in(given, address, sizeof given)) return {kEfault};
    for (int i = 0; i < 2; ++i) t[i] = {given[i].seconds, given[i].microseconds * int64_t{1000}};
  }
  return {set_times(r, &t[0], &t[1], nullptr)};
}

// ---- names ----

int make_directory(const Place& place, uint32_t mode) {
  path::Resolved r;
  if (const int error = resolve(place, &r)) return error;
  if (GetFileAttributesW(r.host.c_str()) != INVALID_FILE_ATTRIBUTES) return kEexist;
  if (const int error = check_writable(r)) return error;
  if (!CreateDirectoryW(r.host.c_str(), nullptr)) return host_error();
  const HANDLE handle = CreateFileW(r.host.c_str(), FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | FILE_READ_EA | FILE_READ_ATTRIBUTES,
                                    kShareAll, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return host_error();
  FILE_CASE_SENSITIVE_INFO sensitive{FILE_CS_FLAG_CASE_SENSITIVE_DIR};
  SetFileInformationByHandle(handle, FileCaseSensitiveInfo, &sensitive, sizeof sensitive);
  const int error = set_ownership(handle, r.guest, of_creator(mode));
  CloseHandle(handle);
  return error;
}

int remove_name(const Place& place, bool directory) {
  path::Resolved r;
  if (const int error = resolve_to_change(place, &r)) return error;
  const DWORD attributes = GetFileAttributesW(r.host.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return host_error();
  const bool is_directory = attributes & FILE_ATTRIBUTE_DIRECTORY;
  if (directory) return !is_directory ? kEnotdir : RemoveDirectoryW(r.host.c_str()) ? 0 : host_error();
  return is_directory ? kEperm : DeleteFileW(r.host.c_str()) ? 0 : host_error();
}

int move_host(const std::wstring& from, const std::wstring& to, bool replace) {
  const HANDLE handle = CreateFileW(from.c_str(), DELETE | FILE_READ_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_BACKUP_SEMANTICS, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return host_error();
  const size_t name_size = to.size() * sizeof(wchar_t);
  std::vector<uint64_t> buffer((sizeof(FILE_RENAME_INFO) + name_size) / 8 + 1);
  auto* info = reinterpret_cast<FILE_RENAME_INFO*>(buffer.data());
  constexpr DWORD kReplace = 1, kPosix = 2, kIgnoreReadOnly = 0x40;
  info->Flags = kPosix | kIgnoreReadOnly | (replace ? kReplace : 0);
  info->FileNameLength = static_cast<DWORD>(name_size);
  memcpy(info->FileName, to.data(), name_size);
  const bool ok = SetFileInformationByHandle(handle, FileRenameInfoEx, info, static_cast<DWORD>(buffer.size() * 8));
  const int error = ok ? 0 : host_error();
  CloseHandle(handle);
  return error;
}

int rename_file(Place from, Place to, uint32_t flags) {
  constexpr uint32_t kSwap = 2, kExclude = 4;
  // Also RENAME_SECLUDE (0x1), RENAME_NOFOLLOW_ANY (0x10) and RENAME_RESOLVE_BENEATH (0x20),
  // which ask for nothing more here.
  if (flags & ~(kSwap | kExclude | 0x31)) return kEinval;
  from.follow = to.follow = false;
  path::Resolved a, b;
  if (const int error = resolve_to_change(from, &a)) return error;
  if (const int error = resolve_to_change(to, &b)) return error;
  if (volumes::of(a.guest).device != volumes::of(b.guest).device) return kExdev;
  const DWORD source = GetFileAttributesW(a.host.c_str()), target = GetFileAttributesW(b.host.c_str());
  if (source == INVALID_FILE_ATTRIBUTES) return host_error();
  if (a.guest == b.guest) return 0;
  const bool exists = target != INVALID_FILE_ATTRIBUTES;
  if (flags & kSwap) {
    if (!exists) return kEnoent;
    const std::wstring aside = a.host + L"~idw-swap" + std::to_wstring(GetCurrentThreadId());
    if (const int error = move_host(a.host, aside, false)) return error;
    if (const int error = move_host(b.host, a.host, false)) {
      move_host(aside, a.host, false);
      return error;
    }
    return move_host(aside, b.host, false);
  }
  if (exists) {
    if (flags & kExclude) return kEexist;
    const bool from_directory = source & FILE_ATTRIBUTE_DIRECTORY, to_directory = target & FILE_ATTRIBUTE_DIRECTORY;
    if (from_directory && !to_directory) return kEnotdir;
    if (!from_directory && to_directory) return kEisdir;
    if (to_directory && !RemoveDirectoryW(b.host.c_str())) return host_error();
  }
  return move_host(a.host, b.host, true);
}

int link_file(const Place& from, Place to) {
  to.follow = false;
  path::Resolved a, b;
  if (const int error = resolve(from, &a)) return error;
  if (const int error = resolve_to_change(to, &b)) return error;
  if (volumes::of(a.guest).device != volumes::of(b.guest).device) return kExdev;
  const DWORD attributes = GetFileAttributesW(a.host.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return host_error();
  if (attributes & FILE_ATTRIBUTE_DIRECTORY) return kEperm;
  return CreateHardLinkW(b.host.c_str(), a.host.c_str(), nullptr) ? 0 : host_error();
}

// clonefile(): a copy, extended attributes and streams included. Directories are left to the
// caller, which copies one file at a time then.
int clone_file(const path::Resolved& from, Place to) {
  to.follow = false;
  path::Resolved r;
  if (const int error = resolve_to_change(to, &r)) return error;
  const DWORD attributes = GetFileAttributesW(from.host.c_str());
  if (attributes == INVALID_FILE_ATTRIBUTES) return host_error();
  if (attributes & FILE_ATTRIBUTE_DIRECTORY) return kEnotsup;
  return CopyFileW(from.host.c_str(), r.host.c_str(), TRUE) ? 0 : host_error();
}

// fclonefileat(): also of a file whose name is gone, which its descriptor alone still knows.
int clone_open_file(const FileRef& file, Place to) {
  if (!file) return kEbadf;
  FILE_STANDARD_INFO standard;
  path::Resolved r;
  if (file->kind != Kind::kFile || !GetFileInformationByHandleEx(file->handle, FileStandardInfo, &standard, sizeof standard) ||
      !standard.DeletePending) {
    const int error = resolve_open(*file, &r);
    return error ? error : clone_file(r, to);
  }
  to.follow = false;
  if (const int error = resolve_to_change(to, &r)) return error;
  FileInfo info;
  if (const int error = file_info(file->handle, file->guest_path, &info)) return error;
  const HANDLE copy = CreateFileW(r.host.c_str(), GENERIC_WRITE | FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA | DELETE,
                                  kShareAll, nullptr, CREATE_NEW, 0, nullptr);
  if (copy == INVALID_HANDLE_VALUE) return host_error();
  int error = 0;
  std::vector<uint8_t> piece(1 << 16);
  for (uint64_t at = 0; !error;) {
    const Result read = transfer(*file, piece.data(), static_cast<uint32_t>(piece.size()), false, &at);
    error = read.error;
    if (error || !read.value) break;
    DWORD done;
    if (!WriteFile(copy, piece.data(), static_cast<DWORD>(read.value), &done, nullptr)) error = host_error();
    at += read.value;
  }
  Ownership same;
  same.uid = info.uid, same.gid = info.gid, same.mode = static_cast<uint16_t>(info.mode & 07777), same.flags = info.flags;
  if (!error) error = set_ownership(copy, r.guest, same);
  if (error) {
    FILE_DISPOSITION_INFO remove{TRUE};
    SetFileInformationByHandle(copy, FileDispositionInfo, &remove, sizeof remove);
  }
  CloseHandle(copy);
  return error;
}

Result read_link(const Place& place, uint64_t buffer, uint64_t size) {
  path::Resolved r;
  if (const int error = resolve(place, &r)) return {error};
  if (GetFileAttributesW(r.host.c_str()) == INVALID_FILE_ATTRIBUTES) return {host_error()};
  std::string target;
  if (!path::read_link(r.host, &target)) return {kEinval};
  const size_t n = std::min<uint64_t>(size, target.size());
  return space::copy_out(buffer, target.data(), n) ? Result{0, n} : Result{kEfault};
}

int make_link(uint64_t target_address, Place place) {
  std::string target;
  if (const int error = copy_string(target_address, &target)) return error;
  place.follow = false;
  path::Resolved r;
  if (const int error = resolve_to_change(place, &r)) return error;
  return path::make_link(r.host, target);
}

int change_ownership(const Place& place, const Ownership& ownership) {
  path::Resolved r;
  if (const int error = resolve_to_change(place, &r)) return error;
  if (device_of(r.guest)) return 0;
  return set_ownership(r, ownership);
}
int change_ownership(uint64_t fd, const Ownership& ownership) {
  const FileRef file = file_of(fd);
  if (!file) return kEbadf;
  if (file->kind == Kind::kDevice || file->kind == Kind::kPipe || file->kind == Kind::kChannel) return 0;
  path::Resolved r;
  if (const int error = resolve_open(*file, &r)) return error;
  if (const int error = check_writable(r)) return error;
  return set_ownership(r, ownership);
}
Ownership owner(uint64_t uid, uint64_t gid) {
  Ownership o;
  if (static_cast<uint32_t>(uid) != ~0u) o.uid = static_cast<uint32_t>(uid);
  if (static_cast<uint32_t>(gid) != ~0u) o.gid = static_cast<uint32_t>(gid);
  return o;
}
Ownership permissions(uint64_t mode) {
  Ownership o;
  o.mode = static_cast<uint16_t>(mode & 07777);
  return o;
}
Ownership flags_of(uint64_t flags) {
  Ownership o;
  o.flags = static_cast<uint32_t>(flags);
  return o;
}

// ---- extended attributes, each a stream of the host file ----

constexpr wchar_t kStreamPrefix[] = L":idw-";
constexpr size_t kPrefixLength = sizeof kStreamPrefix / sizeof(wchar_t) - 1;

int stream_of(const path::Resolved& r, const std::string& name, std::wstring* out) {
  if (name.empty() || name.size() > 127) return name.empty() ? kEinval : kEnametoolong;
  std::wstring wide;
  if (!path::host_name(name, &wide)) return kEinval;
  *out = r.host + kStreamPrefix + wide;
  return 0;
}
int stream_of(const path::Resolved& r, uint64_t name_address, std::wstring* out) {
  std::string name;
  const int error = copy_string(name_address, &name);
  return error ? error : stream_of(r, name, out);
}

Result get_attribute(const path::Resolved& r, const uint64_t* a) {  // name, value, size, position, options
  std::wstring stream;
  if (const int error = stream_of(r, a[0], &stream)) return {error};
  if (GetFileAttributesW(r.host.c_str()) == INVALID_FILE_ATTRIBUTES) return {host_error()};
  const HANDLE handle = CreateFileW(stream.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return {kEnoattr};
  LARGE_INTEGER size{};
  GetFileSizeEx(handle, &size);
  std::vector<uint8_t> value(static_cast<size_t>(size.QuadPart));
  DWORD done = 0;
  const bool ok = ReadFile(handle, value.data(), static_cast<DWORD>(value.size()), &done, nullptr);
  CloseHandle(handle);
  if (!ok) return {host_error()};
  if (!a[1]) return {0, done};
  if (a[2] < done) return {kErange};
  return space::copy_out(a[1], value.data(), done) ? Result{0, done} : Result{kEfault};
}

int write_attribute(const path::Resolved& r, const std::string& name, const void* value, size_t size, uint32_t options) {
  constexpr uint32_t kCreateOnly = 2, kReplaceOnly = 4;
  std::wstring stream;
  if (const int error = check_writable(r)) return error;
  if (const int error = stream_of(r, name, &stream)) return error;
  if (GetFileAttributesW(r.host.c_str()) == INVALID_FILE_ATTRIBUTES) return host_error();
  const HANDLE handle = CreateFileW(stream.c_str(), GENERIC_WRITE, kShareAll, nullptr,
                                    options & kCreateOnly    ? CREATE_NEW
                                    : options & kReplaceOnly ? TRUNCATE_EXISTING
                                                             : CREATE_ALWAYS,
                                    0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return options & kReplaceOnly ? kEnoattr : host_error();
  DWORD done;
  const bool ok = WriteFile(handle, value, static_cast<DWORD>(size), &done, nullptr);
  const int error = ok ? 0 : host_error();
  CloseHandle(handle);
  return error;
}

int set_attribute(const path::Resolved& r, const uint64_t* a) {  // name, value, size, position, options
  std::string name;
  if (const int error = copy_string(a[0], &name)) return error;
  if (a[2] > 16 << 20) return 7;  // E2BIG
  std::vector<uint8_t> value(a[2]);
  if (a[2] && !space::copy_in(value.data(), a[1], a[2])) return kEfault;
  return write_attribute(r, name, value.data(), value.size(), static_cast<uint32_t>(a[4]));
}

int remove_attribute(const path::Resolved& r, uint64_t name) {
  std::wstring stream;
  if (const int error = check_writable(r)) return error;
  if (const int error = stream_of(r, name, &stream)) return error;
  if (GetFileAttributesW(r.host.c_str()) == INVALID_FILE_ATTRIBUTES) return host_error();
  return DeleteFileW(stream.c_str()) ? 0 : GetLastError() == ERROR_FILE_NOT_FOUND ? kEnoattr : host_error();
}

Result list_extended(const path::Resolved& r, uint64_t buffer, uint64_t size) {
  std::string names;
  WIN32_FIND_STREAM_DATA stream;
  const HANDLE find = FindFirstStreamW(r.host.c_str(), FindStreamInfoStandard, &stream, 0);
  if (find == INVALID_HANDLE_VALUE) {
    if (GetLastError() != ERROR_HANDLE_EOF) return {host_error()};
  } else {
    do {
      const std::wstring name = stream.cStreamName;  // ":NAME:$DATA"
      if (name.compare(0, kPrefixLength, kStreamPrefix)) continue;
      names += path::guest_name(name.data() + kPrefixLength, name.rfind(L':') - kPrefixLength);
      names += '\0';
    } while (FindNextStreamW(find, &stream));
    FindClose(find);
  }
  if (!buffer) return {0, names.size()};
  if (size < names.size()) return {kErange};
  return names.empty() || space::copy_out(buffer, names.data(), names.size()) ? Result{0, names.size()} : Result{kEfault};
}

// ---- locks ----

int lock_whole(uint64_t fd, uint32_t operation) {
  constexpr uint32_t kShared = 1, kAlone = 2, kNoWait = 4, kUnlock = 8;
  const FileRef file = file_of(fd);
  if (!file) return kEbadf;
  if (file->kind != Kind::kFile && file->kind != Kind::kDirectory) return kEnotsup;
  using file_locks::Type;
  if (operation & kUnlock) return file_locks::set_whole(*file, Type::kNone, false);
  if (!(operation & (kShared | kAlone))) return kEinval;
  return file_locks::set_whole(*file, operation & kAlone ? Type::kExclusive : Type::kShared, !(operation & kNoWait));
}

// F_GETLK, F_SETLK, F_SETLKW and F_SETLKWTIMEOUT, and the same for open files from 90 on.
int lock_record(File& file, uint32_t command, uint64_t address) {
  constexpr int16_t kRead = 1, kUnlocked = 2, kWrite = 3;
  constexpr uint32_t kQuery = 7, kWait = 9, kWaitFor = 10, kOpenQuery = 92, kOpenWait = 91, kOpenWaitFor = 93;
  struct {
    int64_t start, length;
    int32_t pid;
    int16_t type, whence;
  } lock;
  if (!space::copy_in(&lock, address, sizeof lock)) return kEfault;
  if (file.kind != Kind::kFile) return kEbadf;
  LARGE_INTEGER base{}, zero{};
  if (lock.whence == 1 && !SetFilePointerEx(file.handle, zero, &base, FILE_CURRENT)) return host_error();
  if (lock.whence == 2 && !GetFileSizeEx(file.handle, &base)) return host_error();
  int64_t start = base.QuadPart + lock.start, length = lock.length;
  if (length < 0) start += length, length = -length;
  if (start < 0) return kEinval;
  file_locks::Range range;
  range.first = static_cast<uint64_t>(start);
  if (length) range.last = range.first + static_cast<uint64_t>(length) - 1;
  if (range.last > INT64_MAX) return kEoverflow;

  using file_locks::Type;
  const bool of_open_file = command >= 90;
  if (lock.type != kRead && lock.type != kWrite && lock.type != kUnlocked) return kEinval;
  const Type type = lock.type == kUnlocked ? Type::kNone : lock.type == kWrite ? Type::kExclusive : Type::kShared;
  if (command == kQuery || command == kOpenQuery) {
    if (type == Type::kNone) return kEinval;
    const file_locks::Conflict other = file_locks::find(file, of_open_file, type, range);
    lock.type = other.type == Type::kNone ? kUnlocked : other.type == Type::kExclusive ? kWrite : kRead;
    if (other.type != Type::kNone) {
      lock.start = static_cast<int64_t>(other.range.first);
      lock.length = other.range.last == INT64_MAX ? 0 : static_cast<int64_t>(other.range.last - other.range.first + 1);
      lock.pid = other.pid;
      lock.whence = 0;
    }
    return space::copy_out(address, &lock, sizeof lock) ? 0 : kEfault;
  }
  const uint32_t mode = file.flags & kAccessMode;
  if ((type == Type::kExclusive && !mode) || (type == Type::kShared && mode == kWriteOnly)) return kEbadf;
  int64_t wait = file_locks::kNoWait;
  if (command == kWait || command == kOpenWait) wait = file_locks::kForever;
  if (command == kWaitFor || command == kOpenWaitFor) {
    FileTime time;
    if (!space::copy_in(&time, address + sizeof lock, sizeof time)) return kEfault;
    if (time.seconds < 0 || time.nanoseconds < 0 || time.nanoseconds >= 1000000000) return kEinval;
    wait = std::min<int64_t>(time.seconds, 1 << 30) * 1000000000 + time.nanoseconds;
  }
  return file_locks::set(file, of_open_file, type, range, wait);
}
// ---- fcntl, ioctl, fsctl ----

Result control(uint64_t fd, uint32_t command, uint64_t argument) {
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  Result channel_result;
  if (file->kind == Kind::kChannel && sockets::file_control(*file, command, argument, &channel_result)) return channel_result;
  switch (command) {
    case 0: case 67:  // F_DUPFD, F_DUPFD_CLOEXEC
      if (argument >= kMaxFiles) return {kEinval};
      return install(file, command == 67, static_cast<uint32_t>(argument));
    case 1: return {0, close_on_exec(fd)};
    case 2: set_close_on_exec(fd, argument & 1); return {};
    case 3: return {0, file->flags};
    case 4:
      file->flags = (file->flags & kAccessMode) | (static_cast<uint32_t>(argument) & kStatusFlags & ~kAccessMode);
      return {};
    case 7: case 8: case 9: case 10: case 90: case 91: case 92: case 93:
      return {lock_record(*file, command, argument)};
    case 50: case 102: {  // F_GETPATH, F_GETPATH_NOFIRMLINK
      std::string guest = file->guest_path;
      if ((file->kind == Kind::kFile || file->kind == Kind::kDirectory) && file->device != Device::kDisk)
        path::path_of_handle(file->handle, &guest);
      if (guest.empty()) return {kEbadf};
      return {space::copy_out(argument, guest.c_str(), guest.size() + 1) ? 0 : kEfault};
    }
    case 44: case 45: case 48: case 51: case 53: case 54: case 59: case 61: case 62: case 64: case 68: case 73:
    case 76: case 85: case 95: case 98: case 101: case 104:
      // Hints, signatures and protection classes: taken, with nothing to do.
      if (command == 51 || command == 85) FlushFileBuffers(file->handle);
      return {};
    case 42: {  // F_PREALLOCATE: fstore_t with the bytes allocated at the end
      uint64_t length;
      if (!space::copy_in(&length, argument + 16, 8) || !space::copy_out(argument + 24, &length, 8)) return {kEfault};
      return {};
    }
    case 63: return {0, 4};  // F_GETPROTECTIONCLASS: class D
    case 74: case 96: return {};
    case 97: {  // F_ADDFILESIGS_RETURN: the signature covers the whole file
      LARGE_INTEGER size;
      if (!GetFileSizeEx(file->handle, &size)) return {host_error()};
      return {space::copy_out(argument, &size, sizeof size) ? 0 : kEfault};
    }
    case 99: {  // F_PUNCHHOLE
      struct {
        uint32_t flags, reserved;
        int64_t offset, length;
      } hole;
      if (!space::copy_in(&hole, argument, sizeof hole)) return {kEfault};
      if (!(file->flags & kAccessMode)) return {kEperm};
      if ((hole.offset | hole.length) & 4095 || hole.offset < 0 || hole.length < 0) return {kEinval};
      FILE_ZERO_DATA_INFORMATION zero;
      zero.FileOffset.QuadPart = hole.offset;
      zero.BeyondFinalZero.QuadPart = hole.offset + hole.length;
      DWORD n;
      return {DeviceIoControl(file->handle, FSCTL_SET_ZERO_DATA, &zero, sizeof zero, nullptr, 0, &n, nullptr) ? 0 : host_error()};
    }
    default:
      logf("ikernel: missing fcntl command %u", command);
      return {kEinval};
  }
}

// <sys/disk.h>
Result disk_control(const File& file, uint32_t request, uint64_t argument) {
  constexpr uint32_t kBlock = 4096;
  const auto give = [&](auto value) { return Result{space::copy_out(argument, &value, sizeof value) ? 0 : kEfault}; };
  switch (request) {
    case 0x40046418:  // DKIOCGETBLOCKSIZE
    case 0x4004644D:  // DKIOCGETPHYSICALBLOCKSIZE
      return give(kBlock);
    case 0x40086419: {  // DKIOCGETBLOCKCOUNT
      LARGE_INTEGER size{};
      GetFileSizeEx(file.handle, &size);
      return give(static_cast<uint64_t>(size.QuadPart) / kBlock);
    }
    case 0x20006416: return FlushFileBuffers(file.handle) ? Result{} : Result{host_error()};  // DKIOCSYNCHRONIZECACHE
    case 0x4004644C: return give(uint32_t{0x10});  // DKIOCGETFEATURES: it takes unmaps
    case 0x4004644F: return give(uint32_t{1});     // DKIOCISSOLIDSTATE
    case 0x8010641F: {  // DKIOCUNMAP: these blocks read as zeros
      struct {
        uint64_t extents;
        uint32_t count, options;
      } unmap;
      if (!space::copy_in(&unmap, argument, sizeof unmap)) return {kEfault};
      for (uint32_t i = 0; i < unmap.count; ++i) {
        uint64_t extent[2];
        if (!space::copy_in(extent, unmap.extents + uint64_t{16} * i, sizeof extent)) return {kEfault};
        FILE_ZERO_DATA_INFORMATION zeros;
        zeros.FileOffset.QuadPart = static_cast<int64_t>(extent[0]);
        zeros.BeyondFinalZero.QuadPart = static_cast<int64_t>(extent[0] + extent[1]);
        DWORD done;
        if (!DeviceIoControl(file.handle, FSCTL_SET_ZERO_DATA, &zeros, sizeof zeros, nullptr, 0, &done, nullptr))
          return {host_error()};
      }
      return {};
    }
    default: logf("ikernel: missing ioctl %#x of %s", request, file.guest_path.c_str()); return {kEnotty};
  }
}

// /dev/fsevents, and the watchers that are made with it (ikernel/file_events.h).
Result watch_files(File& file, uint32_t request, uint64_t argument) {
  if (file.kind == Kind::kDevice) {
    if (request != 0x80187301) return {kEnotty};  // FSEVENTS_CLONE
    struct {
      uint64_t wanted;
      int32_t count, depth;
      uint64_t descriptor_at;
    } a;
    if (!space::copy_in(&a, argument, sizeof a)) return {kEfault};
    if (a.count <= 0 || a.count > 4096) return {kEinval};
    std::vector<int8_t> kinds(static_cast<size_t>(a.count));
    if (!space::copy_in(kinds.data(), a.wanted, kinds.size())) return {kEfault};
    uint32_t wanted = 0;
    for (size_t i = 0; i < std::min<size_t>(kinds.size(), 32); ++i) wanted |= uint32_t{kinds[i] == 1} << i;  // FSE_REPORT
    FileRef watcher;
    if (const int error = sockets::open_silent(&watcher)) return {error};
    if (const int error = file_events::add(watcher->channel, wanted)) return {error};
    watcher->device = Device::kFileEvents;
    watcher->guest_path = file.guest_path;
    const Result made = install(std::move(watcher), false);
    if (made.error) return made;
    const auto descriptor = static_cast<int32_t>(made.value);
    if (space::copy_out(a.descriptor_at, &descriptor, sizeof descriptor)) return {};
    close_file(made.value);
    return {kEfault};
  }
  switch (request) {
    case 0x20007365: file_events::want_compact(file.channel); return {};  // FSEVENTS_WANT_COMPACT_EVENTS
    case 0x80107364:           // FSEVENTS_DEVICE_FILTER
    case 0x20007366: return {};  // FSEVENTS_WANT_EXTENDED_INFO
    case 0x40087367: {         // FSEVENTS_GET_CURRENT_ID: of the last event
      const uint64_t last = file_events::last_event(file.channel);
      return {space::copy_out(argument, &last, sizeof last) ? 0 : kEfault};
    }
    default: return sockets::device_control(file, request, argument);
  }
}

Result device_control(uint64_t fd, uint32_t request, uint64_t argument) {
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  switch (request) {
    case 0x20006601: set_close_on_exec(fd, true); return {};   // FIOCLEX
    case 0x20006602: set_close_on_exec(fd, false); return {};  // FIONCLEX
    default: break;
  }
  if (file->device == Device::kFileEvents) return watch_files(*file, request, argument);
  if (file->kind == Kind::kChannel) return sockets::device_control(*file, request, argument);
  if (file->device == Device::kDisk && (request & 0xFF00) == ('d' << 8)) return disk_control(*file, request, argument);
  switch (request) {
    case 0x8004667E: {                                         // FIONBIO
      int32_t on;
      if (!space::copy_in(&on, argument, sizeof on)) return {kEfault};
      if (on) file->flags |= kNonBlock;
      else file->flags &= ~kNonBlock;
      return {};
    }
    case 0x4004667F: {  // FIONREAD
      int32_t ready = 0;
      if (file->kind == Kind::kPipe) {
        DWORD n = 0;
        PeekNamedPipe(file->handle, nullptr, 0, nullptr, &n, nullptr);
        ready = static_cast<int32_t>(n);
      } else if (file->kind == Kind::kFile) {
        LARGE_INTEGER zero{}, at{}, size{};
        SetFilePointerEx(file->handle, zero, &at, FILE_CURRENT);
        GetFileSizeEx(file->handle, &size);
        ready = static_cast<int32_t>(std::clamp<int64_t>(size.QuadPart - at.QuadPart, 0, INT32_MAX));
      }
      return {space::copy_out(argument, &ready, sizeof ready) ? 0 : kEfault};
    }
    case 0x4004667A: {  // FIODTYPE: no terminal, not even launchd's console
      if (file->kind != Kind::kDevice) return {kEnotty};
      const int32_t type = 0;
      return {space::copy_out(argument, &type, sizeof type) ? 0 : kEfault};
    }
    case 0x40487413:  // TIOCGETA: not a terminal (those are channels: ikernel/tty.h)
    case 0x40087468:  // TIOCGWINSZ
      return {kEnotty};
    default:
      if (file->kind == Kind::kDevice) logf("ikernel: missing ioctl %#x of %s", request, file->guest_path.c_str());
      return {kEnotty};
  }
}

// APFSIOC_DIR_STATS_OP: what a directory holds, for the sizes in Settings.
int directory_statistics(const path::Resolved& file, uint64_t data) {
  struct {
    uint32_t operation, pad;
    uint64_t flags;
    uint32_t attributes, pad2[3];
    uint64_t inode, unused[2], entries, bytes, cloned, purgeable, rest[23];
  } s;
  static_assert(sizeof s == 272 && offsetof(decltype(s), inode) == 0x20 && offsetof(decltype(s), entries) == 0x38);
  constexpr uint32_t kQuery = 3, kCountsAll = 0xB;
  constexpr uint64_t kWhole = 0x4, kIncomplete = 0x10;
  if (!data) return kEinval;
  if (!space::copy_in(&s, data, sizeof s)) return kEfault;
  if (s.operation != kQuery) return kEnotsup;
  FileInfo info;
  if (const int error = file_info(file, &info)) return error;
  if ((info.mode & kModeType) != kModeDirectory) return kEnotdir;
  s.flags = kWhole | (volumes::measure_tree(file.host, &s.entries, &s.bytes) ? 0 : kIncomplete);
  s.attributes = kCountsAll;
  s.inode = info.inode;
  s.cloned = s.purgeable = 0;
  return space::copy_out(data, &s, sizeof s) ? 0 : kEfault;
}

// fsctl(path, request, data, options) once the path is known.
Result volume_control(const path::Resolved& file, uint32_t request, uint64_t data) {
  const std::string& guest = file.guest;
  if (request == 0xC1104A71) return {directory_statistics(file, data)};
  if (request == 0x40024A6C) {  // APFSIOC_GET_VOLUME_ROLE
    const uint16_t role = volumes::of(guest).role;
    return {space::copy_out(data, &role, sizeof role) ? 0 : kEfault};
  }
  if (request == 0xC0684A87 || request == 0xC0F84A7E || request == 0xC0044A75 || request == 0xC0184A76)
    return {kEnotsup};  // clone groups, telemetry and attribution tags
  logf("ikernel: missing fsctl %#x of %s: zeros", request, guest.c_str());
  constexpr uint32_t kReads = 0x40000000;
  const std::vector<uint8_t> zeros((request >> 16) & 0x1FFF);
  if ((request & kReads) && data && !zeros.empty() && !space::copy_out(data, zeros.data(), zeros.size())) return {kEfault};
  return {};
}

Result duplicate_to(uint64_t from, uint64_t to) {
  FileRef file = file_of(from);
  if (!file) return {kEbadf};
  if (static_cast<uint32_t>(from) == static_cast<uint32_t>(to)) return {0, static_cast<uint32_t>(to)};
  return install_at(static_cast<uint32_t>(to), std::move(file));
}

int change_directory_to(uint64_t fd, bool of_thread = false) {
  FileRef file;
  if (const int error = open_directory(fd, &file)) return error;
  return path::change_directory(file->guest_path, of_thread);
}

// ---- POSIX shared memory: files of a directory that is emptied when the system starts ----

// Not below the root: the guest empties its directories for such files while it starts.
constexpr char kSharedDirectory[] = "/private/var/run/idw-shm";  // as descriptors tell it
std::wstring shared_directory() { return path::beside_root(L"shm"); }

int shared_place(uint64_t name_address, path::Resolved* out) {
  std::string name;
  if (const int error = copy_string(name_address, &name)) return error;
  if (name.empty()) return kEinval;
  std::replace(name.begin(), name.end(), '/', '_');
  std::wstring host;
  if (!path::host_name("shm" + name, &host)) return kEinval;
  out->host = shared_directory() + L"\\" + host;
  out->guest = std::string(kSharedDirectory) + "/shm" + name;
  return 0;
}

// `f` is a call on a resolved path, or on the file of a descriptor.
template <typename F>
Result on_path(const Place& place, F f) {
  path::Resolved r;
  if (const int error = resolve(place, &r)) return {error};
  return Result{f(r)};
}
template <typename F>
Result on_open(uint64_t fd, F f) {
  const FileRef file = file_of(fd);
  if (!file) return {kEbadf};
  path::Resolved r;
  if (const int error = resolve_open(*file, &r)) return {error};
  return Result{f(r)};
}

}  // namespace

int open_from(const std::string& base, const std::string& path, uint32_t flags, uint32_t mode, FileRef* out) {
  path::Resolved r;
  if (const int error = path::resolve(path, follows(flags), &r, &base, flags & kNoFollowAny)) return error;
  return open_object(r, flags, mode, out);
}
int make_node(const std::string& path, uint16_t type, uint16_t mode, FileInfo* info) {
  path::Resolved r;
  if (const int error = path::resolve(path, false, &r)) return error;
  if (const int error = check_writable(r)) return error;
  const HANDLE handle = CreateFileW(r.host.c_str(), GENERIC_WRITE | FILE_READ_EA | FILE_WRITE_EA | FILE_READ_ATTRIBUTES,
                                    kShareAll, nullptr, CREATE_NEW, 0, nullptr);
  if (handle == INVALID_HANDLE_VALUE) return host_error();
  Ownership ownership = of_creator(mode);
  ownership.type = type;
  int error = set_ownership(handle, r.guest, ownership);
  if (!error) error = file_info(handle, r.guest, info);
  CloseHandle(handle);
  return error;
}
uint32_t creation_mask() { return g_umask; }
void set_creation_mask(uint32_t mask) { g_umask = mask; }

namespace {
// From an earlier session.
void clear_shared_memory() {
  const std::wstring directory = shared_directory();
  CreateDirectoryW(directory.c_str(), nullptr);
  WIN32_FIND_DATAW entry;
  const HANDLE find = FindFirstFileW((directory + L"\\shm*").c_str(), &entry);
  if (find == INVALID_HANDLE_VALUE) return;
  do DeleteFileW((directory + L"\\" + entry.cFileName).c_str());
  while (FindNextFileW(find, &entry));
  FindClose(find);
}
}  // namespace

bool path_of(uint64_t fd, std::string* guest) {
  const FileRef file = file_of(fd);
  path::Resolved now;
  if (!file || resolve_open(*file, &now)) return false;
  *guest = now.guest;
  return true;
}

int set_attribute(uint64_t fd, const std::string& name, const std::string& value) {
  return on_open(fd, [&](const path::Resolved& r) { return write_attribute(r, name, value.data(), value.size(), 0); }).error;
}

void init() {
  const DWORD standard[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
  for (int i = 0; i < 3; ++i) {
    const HANDLE handle = GetStdHandle(standard[i]);
    if (!handle || handle == INVALID_HANDLE_VALUE) continue;
    SetHandleInformation(handle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    auto file = std::make_shared<File>();
    // A copy, as the guest may close it while our own log still uses the original.
    if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &file->handle, 0, TRUE,
                         DUPLICATE_SAME_ACCESS))
      continue;
    file->flags = i ? kWriteOnly : 0;
    const DWORD type = GetFileType(handle);
    file->kind = type == FILE_TYPE_DISK ? Kind::kFile : Kind::kPipe;
    install_at(i, std::move(file));
  }
  if (path::sealed()) clear_shared_memory();
}

namespace {

bool g_print_messages;
void print_message(uint64_t text, uint64_t size) {
  if (idroid::vm::range_in_guest(text, size)) logf("%.*s", static_cast<int>(size), reinterpret_cast<const char*>(text));
}

}  // namespace
void print_messages() { g_print_messages = true; }

bool call(int number, const uint64_t* a, Result* result) {
  auto done = [&](Result r) {
    *result = r;
    return true;
  };
  const uint32_t w1 = static_cast<uint32_t>(a[1]), w2 = static_cast<uint32_t>(a[2]), w3 = static_cast<uint32_t>(a[3]),
                 w4 = static_cast<uint32_t>(a[4]);
  switch (number) {
    case B_read: case B_read_nocancel: return done(transfer(a[0], a[1], a[2], false));
    case B_write: case B_write_nocancel:
      if (g_print_messages && a[0] == 2) print_message(a[1], a[2]);
      return done(transfer(a[0], a[1], a[2], true));
    case B_pread: case B_pread_nocancel: return done(transfer(a[0], a[1], a[2], false, &a[3]));
    case B_pwrite: case B_pwrite_nocancel: return done(transfer(a[0], a[1], a[2], true, &a[3]));
    case B_readv: case B_readv_nocancel: return done(transfer_pieces(a[0], a[1], w2, false));
    case B_writev: case B_writev_nocancel:
      if (g_print_messages && a[0] == 2)
        for (uint32_t i = 0; i < w2; ++i) {
          const uint64_t* piece = reinterpret_cast<const uint64_t*>(a[1]) + size_t{i} * 2;
          print_message(piece[0], piece[1]);
        }
      return done(transfer_pieces(a[0], a[1], w2, true));
    case B_preadv: case B_preadv_nocancel: return done(transfer_pieces(a[0], a[1], w2, false, &a[3]));
    case B_pwritev: case B_pwritev_nocancel: return done(transfer_pieces(a[0], a[1], w2, true, &a[3]));
    case B_guarded_write_np: return done(transfer(a[0], a[2], a[3], true));
    case B_guarded_pwrite_np: return done(transfer(a[0], a[2], a[3], true, &a[4]));
    case B_guarded_writev_np: return done(transfer_pieces(a[0], a[2], w3, true));

    case B_open: case B_open_nocancel: return done(open_file({a[0]}, w1, w2));
    case B_openat: case B_openat_nocancel: return done(open_file(place_at(a[0], a[1]), w2, w3));
    case B_open_extended: return done(open_file({a[0]}, w1, w4));  // (path, flags, uid, gid, mode, list)
    case B_open_dprotected_np: return done(open_file({a[0]}, w1, w4));
    case B_openat_dprotected_np: return done(open_file(place_at(a[0], a[1]), w2, static_cast<uint32_t>(a[5])));
    case B_guarded_open_np: return done(open_file({a[0]}, w3, w4));
    case B_guarded_open_dprotected_np: return done(open_file({a[0]}, w3, static_cast<uint32_t>(a[6])));
    case B_openbyid_np: return done(open_by_inode(a[0], a[1], w2));
    case B_close: case B_close_nocancel: case B_guarded_close_np: return done(close_file(a[0]));
    case B_change_fdguard_np: return done({file_of(a[0]) ? 0 : kEbadf});
    case B_dup: {
      FileRef file = file_of(a[0]);
      return done(file ? install(std::move(file), false) : Result{kEbadf});
    }
    case B_dup2: return done(duplicate_to(a[0], a[1]));
    case B_dup3: {
      if (static_cast<uint32_t>(a[0]) == w1) return done({kEinval});
      const Result r = duplicate_to(a[0], a[1]);
      if (!r.error && (w2 & kCloseOnExec)) set_close_on_exec(a[1], true);
      return done(r);
    }
    case B_lseek: return done(seek(a[0], a[1], w2));
    case B_fcntl: case B_fcntl_nocancel: return done(control(a[0], w1, a[2]));
    case B_ioctl: return done(device_control(a[0], w1, a[2]));
    case B_fsctl: return done(on_path({a[0], kCurrentDirectory, !(a[3] & 1)}, [&](const path::Resolved& r) {
      return volume_control(r, w1, a[2]);
    }));
    case B_ffsctl: return done(on_open(a[0], [&](const path::Resolved& r) { return volume_control(r, w1, a[2]); }));
    case B_flock: return done({lock_whole(a[0], w1)});
    case B_fsync: case B_fsync_nocancel: case B_fdatasync: {
      const FileRef file = file_of(a[0]);
      if (file && file->kind == Kind::kFile) FlushFileBuffers(file->handle);
      return done({file ? 0 : kEbadf});
    }
    case B_sync: return done({});
    case B_truncate: return done(on_path({a[0]}, [&](const path::Resolved& r) {
      if (const int error = check_writable(r)) return error;
      const HANDLE handle = CreateFileW(r.host.c_str(), GENERIC_WRITE, kShareAll, nullptr, OPEN_EXISTING, 0, nullptr);
      if (handle == INVALID_HANDLE_VALUE) return host_error();
      const int error = set_size(handle, a[1]);
      CloseHandle(handle);
      return error;
    }));
    case B_ftruncate: {
      const FileRef file = file_of(a[0]);
      if (!file) return done({kEbadf});
      return done({file->kind != Kind::kFile || !(file->flags & kAccessMode) ? kEinval : set_size(file->handle, a[1])});
    }

    case B_stat64: return done({stat_path({a[0]}, a[1])});
    case B_lstat64: return done({stat_path({a[0], kCurrentDirectory, false}, a[1])});
    case B_fstat64: return done({stat_open(a[0], a[1])});
    case B_fstatat64: return done({stat_path(place_at(a[0], a[1], w3), a[2])});
    // The extended forms also give an access control list: there is none.
    case B_stat64_extended: case B_lstat64_extended: case B_fstat64_extended: {
      const uint64_t none = 0;
      if (a[3] && !space::copy_out(a[3], &none, sizeof none)) return done({kEfault});
      return done({number == B_fstat64_extended ? stat_open(a[0], a[1])
                                                : stat_path({a[0], kCurrentDirectory, number == B_stat64_extended}, a[1])});
    }
    case B_access: return done({check_exists({a[0]})});  // root may do anything with what exists
    case B_access_extended: return done({check_many(a[0], a[1], a[2])});
    case B_faccessat: return done({check_exists(place_at(a[0], a[1], w3))});
    case B_statfs64: return done(on_path({a[0]}, [&](const path::Resolved& r) { return give_statfs(r.guest, a[1]); }));
    case B_fstatfs64: {
      const FileRef file = file_of(a[0]);
      return done({file ? give_statfs(file->guest_path, a[1]) : kEbadf});
    }
    case B_getfsstat64: return done(list_volumes(a[0], a[1]));
    case B_unmount: {  // the eject of a disk image
      std::string on;
      if (const int error = copy_string(a[0], &on)) return done({error});
      return done({disk_images::detach(on)});
    }
    case B_fsgetpath: case B_fsgetpath_ext: return done(path_of_id(a[0], a[1], a[2], a[3]));
    case B_pathconf: case B_fpathconf: return done(path_limit(w1));

    case B_getattrlist: return done(attributes_of_path({a[0]}, a[1], a[2], a[3], a[4]));
    case B_getattrlistat: return done(attributes_of_path(place_at(a[0], a[1]), a[2], a[3], a[4], a[5]));
    case B_fgetattrlist: return done(attributes_of_open(a[0], a[1], a[2], a[3], a[4]));
    case B_getattrlistbulk: return done(list_attributes(a[0], a[1], a[2], a[3], a[4]));
    case B_getdirentries64: return done(list_directory(a[0], a[1], a[2], a[3]));
    case B_setattrlist: return done(on_path({a[0], kCurrentDirectory, !(a[4] & attributes::kNoFollow)},
        [&](const path::Resolved& r) { return set_attributes(r, a[1], a[2], a[3]); }));
    case B_setattrlistat: {
      Place place = place_at(a[0], a[1]);
      place.follow = !(a[5] & attributes::kNoFollow);
      return done(on_path(place, [&](const path::Resolved& r) { return set_attributes(r, a[2], a[3], a[4]); }));
    }
    case B_fsetattrlist: return done(on_open(a[0], [&](const path::Resolved& r) { return set_attributes(r, a[1], a[2], a[3]); }));
    case B_utimes: return done(on_path({a[0]}, [&](const path::Resolved& r) { return use_times(r, a[1]); }));
    case B_futimes: return done(on_open(a[0], [&](const path::Resolved& r) { return use_times(r, a[1]); }));

    case B_unlink: return done({remove_name({a[0], kCurrentDirectory, false}, false)});
    case B_rmdir: return done({remove_name({a[0], kCurrentDirectory, false}, true)});
    case B_unlinkat: {
      Place place = place_at(a[0], a[1]);
      place.follow = false;
      // 0x100, AT_REMOVEDIR_DATALESS: a directory's too, which is how a Mac's rm removes one.
      return done({remove_name(place, w2 & (kAtRemoveDirectory | 0x100))});
    }
    case B_mkdir: return done({make_directory({a[0], kCurrentDirectory, false}, w1)});
    case B_mkdir_extended: return done({make_directory({a[0], kCurrentDirectory, false}, w3)});
    case B_mkfifo: case B_mkfifo_extended: {
      path::Resolved r;
      FileInfo info;
      const int error = resolve({a[0], kCurrentDirectory, false}, &r);
      return done({error ? error : make_node(r.guest, kModeFifo, static_cast<uint16_t>(number == B_mkfifo ? w1 : w3), &info)});
    }
    case B_mkdirat: {
      Place place = place_at(a[0], a[1]);
      place.follow = false;
      return done({make_directory(place, w2)});
    }
    case B_rename: return done({rename_file({a[0]}, {a[1]}, 0)});
    case B_renameat: return done({rename_file(place_at(a[0], a[1]), place_at(a[2], a[3]), 0)});
    case B_renameatx_np: return done({rename_file(place_at(a[0], a[1]), place_at(a[2], a[3]), w4)});
    case B_link: return done({link_file({a[0]}, {a[1]})});
    case B_linkat: {
      Place from = place_at(a[0], a[1]);
      from.follow = w4 & kAtFollow;
      return done({link_file(from, place_at(a[2], a[3]))});
    }
    case B_clonefileat: {
      path::Resolved from;
      const int error = resolve(place_at(a[0], a[1], w4 & 1 ? kAtNoFollow : 0), &from);
      return done({error ? error : clone_file(from, place_at(a[2], a[3]))});
    }
    case B_fclonefileat: return done({clone_open_file(file_of(a[0]), place_at(a[1], a[2]))});
    case B_symlink: return done({make_link(a[0], {a[1]})});
    case B_symlinkat: return done({make_link(a[0], place_at(a[1], a[2]))});
    case B_readlink: return done(read_link({a[0], kCurrentDirectory, false}, a[1], a[2]));
    case B_readlinkat: return done(read_link(place_at(a[0], a[1], kAtNoFollow), a[2], a[3]));
    case B_chdir: case B___pthread_chdir: {
      std::string guest;
      const int error = copy_string(a[0], &guest);
      return done({error ? error : path::change_directory(guest, number == B___pthread_chdir)});
    }
    case B___pthread_fchdir:
      if (static_cast<int32_t>(a[0]) != -1) return done({change_directory_to(a[0], true)});
      path::forget_thread_directory();
      return done({});
    case B_fchdir: return done({change_directory_to(a[0])});

    case B_umask: case B_umask_extended: return done({0, g_umask.exchange(static_cast<uint32_t>(a[0]) & 0777)});
    case B_chmod: return done({change_ownership(Place{a[0]}, permissions(a[1]))});
    case B_fchmod: return done({change_ownership(a[0], permissions(a[1]))});
    case B_fchmodat: return done({change_ownership(place_at(a[0], a[1], w3), permissions(a[2]))});
    case B_chown: return done({change_ownership(Place{a[0]}, owner(a[1], a[2]))});
    case B_lchown: return done({change_ownership(Place{a[0], kCurrentDirectory, false}, owner(a[1], a[2]))});
    case B_fchown: return done({change_ownership(a[0], owner(a[1], a[2]))});
    case B_fchownat: return done({change_ownership(place_at(a[0], a[1], w4), owner(a[2], a[3]))});
    // (path, uid, gid, mode, access control list)
    case B_chmod_extended: return done({change_ownership(Place{a[0]}, w3 == ~0u ? owner(a[1], a[2]) : permissions(a[3]))});
    case B_fchmod_extended: return done({change_ownership(a[0], w3 == ~0u ? owner(a[1], a[2]) : permissions(a[3]))});
    case B_chflags: return done({change_ownership(Place{a[0]}, flags_of(a[1]))});
    case B_fchflags: return done({change_ownership(a[0], flags_of(a[1]))});

    case B_getxattr: return done(on_path({a[0], kCurrentDirectory, !(a[5] & 1)}, [&](const path::Resolved& r) { return get_attribute(r, a + 1); }));
    case B_fgetxattr: return done(on_open(a[0], [&](const path::Resolved& r) { return get_attribute(r, a + 1); }));
    case B_setxattr: return done(on_path({a[0], kCurrentDirectory, !(a[5] & 1)}, [&](const path::Resolved& r) { return set_attribute(r, a + 1); }));
    case B_fsetxattr: return done(on_open(a[0], [&](const path::Resolved& r) { return set_attribute(r, a + 1); }));
    case B_removexattr: return done(on_path({a[0], kCurrentDirectory, !(a[2] & 1)}, [&](const path::Resolved& r) { return remove_attribute(r, a[1]); }));
    case B_fremovexattr: return done(on_open(a[0], [&](const path::Resolved& r) { return remove_attribute(r, a[1]); }));
    case B_listxattr: return done(on_path({a[0], kCurrentDirectory, !(a[3] & 1)}, [&](const path::Resolved& r) { return list_extended(r, a[1], a[2]); }));
    case B_flistxattr: return done(on_open(a[0], [&](const path::Resolved& r) { return list_extended(r, a[1], a[2]); }));

    case B_shm_open: {
      path::Resolved r;
      const int error = shared_place(a[0], &r);
      return done(error ? Result{error} : open_resolved(r, w1 | kCloseOnExec, w2));
    }
    case B_shm_unlink: {
      path::Resolved r;
      const int error = shared_place(a[0], &r);
      return done({error ? error : DeleteFileW(r.host.c_str()) ? 0 : host_error()});
    }
    default: return false;
  }
}

Result map(uint64_t address, uint64_t size, uint32_t prot, uint64_t flags, int fd, uint64_t offset) {
  constexpr uint64_t kShared = 1, kFixed = 0x10;
  const FileRef file = file_of(static_cast<uint32_t>(fd));
  if (!file) return {kEbadf};
  if (file->kind != Kind::kFile || !size || (offset & (space::kPage - 1))) return {kEinval};
  const uint32_t mode = file->flags & kAccessMode;
  if (mode == kWriteOnly || (!mode && (flags & kShared) && (prot & space::kWrite))) return {kEacces};
  const bool fixed = flags & kFixed;
  if (fixed && (address & (space::kPage - 1))) return {kEinval};
  const uint64_t at = space::map_file(address, size, prot & 7, fixed, flags & kShared, file->handle, offset);
  if (!at) return {kEnomem};
  if (fixed) GuestCpu::invalidate_all(at, space::round_up(size));
  return {0, at};
}

}  // namespace idw::ikernel::files
