// SPDX-License-Identifier: GPL-3.0-or-later

// Programs replacing programs: execve() and posix_spawn(). A program always begins in a fresh
// Windows process. For execve() that process takes over the guest process, its ports and its
// open files, and the old one ends.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

#include "ikernel/files.h"
#include "ikernel/trap.h"

namespace idw::ikernel::exec {

// What a program starts with, in shared memory. The new process waits until it is complete.
struct Start;

// For the session's host.
Start* first_program(int32_t pid, const std::vector<std::string>& arguments);
void go(Start* start);

// In the new process: runs the program.
[[noreturn]] void enter(Process& process, Start* start);

// execve() and posix_spawn(). False when `number` is neither.
bool call(int number, const uint64_t* a, files::Result* result);

// The calling program gives its place to `program`, as with execve(). Returns when it cannot.
void run_instead(const std::string& program, const std::vector<std::string>& arguments);

}  // namespace idw::ikernel::exec
