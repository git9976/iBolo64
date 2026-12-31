// SPDX-License-Identifier: GPL-3.0-or-later

// The descriptors of this guest process. Host handles are inheritable, so a cloned process
// shares open files, their positions included, as fork() requires.
#pragma once
#include <windows.h>

#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "ikernel/file_info.h"
#include "ikernel/files.h"

namespace idw::ikernel::necp {
struct State;
}

namespace idw::ikernel::files {

// kPipe: a pipe of the host's, at a standard descriptor. The guest's own are channels.
enum class Kind : uint8_t { kFile, kDirectory, kPipe, kDevice, kQueue, kChannel, kSemaphore, kNetworkPaths };
enum class Device : uint8_t { kNone, kNull, kZero, kRandom, kConsole, kDisk, kFileEvents, kTerminal };

struct DirectoryEntry {
  std::string name;
  uint64_t inode;
  uint8_t type;
};

struct File {
  HANDLE handle = INVALID_HANDLE_VALUE;
  Kind kind = Kind::kFile;
  Device device = Device::kNone;
  std::atomic<uint32_t> flags{0};  // access mode and status flags of open()
  std::string guest_path;          // when it was opened
  int queue = -1;                  // of a kqueue or semaphore
  uint32_t channel = 0;            // the end of a pipe or socket (ikernel/channels.h)
  std::shared_ptr<necp::State> paths;  // ikernel/necp.h
  SRWLOCK position = SRWLOCK_INIT;
  std::vector<DirectoryEntry> entries;  // of a directory, read at its start
  size_t next_entry = 0;
  std::atomic<uint64_t> lock_file{0};  // its number (ikernel/file_locks.h); 0: not asked yet
  uint64_t lock_owner = 0;             // that this open file is; 0: none yet
  File() = default;
  ~File();
  File(const File&) = delete;
};
using FileRef = std::shared_ptr<File>;

struct Guard {
  explicit Guard(SRWLOCK& l) : lock(l) { AcquireSRWLockExclusive(&lock); }
  ~Guard() { ReleaseSRWLockExclusive(&lock); }
  Guard(const Guard&) = delete;
  SRWLOCK& lock;
};

inline constexpr int kMaxFiles = 10240;

FileRef file_of(uint64_t fd);  // null: not open
// The lowest free descriptor from `from` up.
Result install(FileRef file, bool close_on_exec, uint32_t from = 0);
Result install_at(uint32_t fd, FileRef file);
Result close_file(uint64_t fd);
bool close_on_exec(uint64_t fd);
void set_close_on_exec(uint64_t fd, bool on);

struct Descriptor {
  FileRef file;
  bool close_on_exec = false;
};
// The whole table, by descriptor.
std::vector<Descriptor> descriptors();
void adopt(std::vector<Descriptor> table);

// open() of a path that starts in the guest directory `base`, without a descriptor yet.
int open_from(const std::string& base, const std::string& path, uint32_t flags, uint32_t mode, FileRef* out);

// Makes a socket or fifo in the file system.
int make_node(const std::string& path, uint16_t type, uint16_t mode, FileInfo* info);

// The bits that umask() takes from new files.
uint32_t creation_mask();
void set_creation_mask(uint32_t mask);

struct Listed {
  int32_t fd;
  FileRef file;
};
std::vector<Listed> open_files();

}  // namespace idw::ikernel::files
