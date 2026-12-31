// SPDX-License-Identifier: GPL-3.0-or-later

// What the guest sees of a file. Owner and mode are kept in the extended attributes that WSL
// uses for them ($LXUID, $LXGID, $LXMOD), only where they differ from the usual ones. The BSD
// flags (chflags) take the place of the device number ($LXDEV), which no file here needs.
#pragma once
#include <cstdint>
#include <optional>
#include <string>

#include "ikernel/path.h"

namespace idw::ikernel {

inline constexpr uint16_t kModeType = 0170000, kModeFifo = 0010000, kModeCharacter = 0020000,
                          kModeDirectory = 0040000, kModeBlock = 0060000, kModeRegular = 0100000, kModeLink = 0120000,
                          kModeSocket = 0140000;

struct FileTime {
  int64_t seconds, nanoseconds;
};
FileTime file_time(int64_t host);       // from 100 ns units since 1601
int64_t host_time(const FileTime& t);

struct FileInfo {
  int32_t device = 0;
  int32_t special = 0;  // st_rdev
  uint16_t mode = 0;
  uint32_t links = 1;
  uint64_t inode = 0;
  uint32_t uid = 0, gid = 0;
  uint32_t flags = 0;  // UF_HIDDEN, UF_DATAVAULT and so on; kept, not enforced
  FileTime accessed{}, modified{}, changed{}, born{};
  int64_t size = 0, allocated = 0;
};

// Whether SIP protects this guest path of a Mac (its SF_RESTRICTED files).
bool restricted(const std::string& guest);

// 0 or a Darwin errno. `guest` is the file's guest path, `handle` a host handle to it.
int file_info(void* handle, const std::string& guest, FileInfo* out);
// The file itself when it is a link.
int file_info(const path::Resolved& file, FileInfo* out);

struct Ownership {
  std::optional<uint32_t> uid, gid;

  std::optional<uint16_t> mode;  // permission bits
  uint16_t type = 0;             // with a mode: of a new socket or fifo, which the host knows as a file
  std::optional<uint32_t> flags;
};
int set_ownership(const path::Resolved& file, const Ownership& ownership);
int set_ownership(void* handle, const std::string& guest, const Ownership& ownership);

// VNON, VREG, VDIR and so on.
uint32_t vnode_type(uint16_t mode);
// DT_REG, DT_DIR and so on.
inline uint8_t directory_type(uint16_t mode) { return static_cast<uint8_t>(mode >> 12); }

// Darwin's struct stat with 64-bit inode numbers.
inline constexpr uint32_t kStatSize = 144;
void fill_stat(const FileInfo& info, uint8_t out[kStatSize]);

}  // namespace idw::ikernel
