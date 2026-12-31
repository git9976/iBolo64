// SPDX-License-Identifier: GPL-3.0-or-later

// The system calls on pipes and sockets (ikernel/channels.h), and files in Mach ports.
#pragma once
#include "ikernel/file_info.h"
#include "ikernel/file_table.h"

namespace idw::ikernel::sockets {

// False when `number` is none of them.
bool call(int number, const uint64_t* a, files::Result* result);

// Opens /dev/bpf<number>.
int open_packets(uint32_t flags, files::FileRef* out);

// Opens /dev/idroid-camera-*stream, a lens for iOS's camera service.
int open_camera(uint32_t flags, files::FileRef* out);
// Opens /dev/ibolo64-requests, for our helper in iOS (wrappers/helper_host.h).
int open_requests(uint32_t flags, files::FileRef* out);

// Makes a descriptor that never has anything to read.
int open_silent(files::FileRef* out);

// What files.cpp asks of a descriptor that is a channel.
files::Result transfer(files::File& file, void* memory, uint32_t size, bool write);
bool file_control(files::File& file, uint32_t command, uint64_t argument, files::Result* result);  // fcntl()
files::Result device_control(files::File& file, uint32_t request, uint64_t argument);              // ioctl()
void describe(const files::File& file, FileInfo* out);

}  // namespace idw::ikernel::sockets
