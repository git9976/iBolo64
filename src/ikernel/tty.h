// SPDX-License-Identifier: GPL-3.0-or-later

// Pseudo-terminals: /dev/ptmx, /dev/ttysNNN and /dev/tty. A terminal is a pair of connected ends
// (ikernel/channels.h), the master's and the slave's, with a line discipline on what goes through.
#pragma once
#include <string>

#include "ikernel/file_info.h"
#include "ikernel/file_table.h"

namespace idw::ikernel::tty {

// In every process, in the session's order.
void init();
void boot(const std::wstring& root);  // once, at a system's start: takes away the names that an earlier run left in /dev

struct Node {
  uint32_t number;  // st_rdev
  uint32_t uid, gid;
  uint16_t permissions;
};
// What a name in /dev stands for. False: none of these, or no such terminal.
bool node(const std::string& path, Node* out);
int open(const std::string& path, uint32_t flags, files::FileRef* out);  // 0 or a Darwin errno

// Of an open end. Each returns false when the file is no terminal, or the request is not one of a
// terminal's own.
bool transfer(files::File& file, void* memory, uint32_t size, bool write, files::Result* result);
bool control(files::File& file, uint32_t request, uint64_t argument, files::Result* result);  // ioctl()
bool describe(const files::File& file, FileInfo* out);

// The controlling terminal of a session, for who asks about processes: its st_rdev and the group in front.
bool controlling(int32_t session, uint32_t* number, int32_t* group);

// The last holder of a master's end is gone (ikernel/channels.cpp).
void master_closed(uint32_t terminal);

}  // namespace idw::ikernel::tty
