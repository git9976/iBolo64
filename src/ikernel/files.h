// SPDX-License-Identifier: GPL-3.0-or-later

// The system calls on files.
#pragma once
#include <cstdint>
#include <string>

namespace idw::ikernel::files {

struct Result {
  int error = 0;  // Darwin errno
  uint64_t value = 0;
  uint64_t second = 0;
};

// For the first program: descriptors 0 to 2 become the host's standard handles.
void init();
void print_messages();  // from now on, what the program writes to its standard error is in the log
// An extended attribute of an open file. 0 or a Darwin errno.
int set_attribute(uint64_t fd, const std::string& name, const std::string& value);
// The guest path of the file or directory a descriptor has open. False without one.
bool path_of(uint64_t fd, std::string* guest);

// Runs a file system call. False when `number` is none of them.
bool call(int number, const uint64_t* a, Result* result);

// mmap() of a file: `size` bytes from `offset`, at the address and with the flags given.
Result map(uint64_t address, uint64_t size, uint32_t prot, uint64_t flags, int fd, uint64_t offset);

}  // namespace idw::ikernel::files
