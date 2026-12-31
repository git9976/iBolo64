// SPDX-License-Identifier: GPL-3.0-or-later

// The guest's mounted volumes. All of them are directories of the one root on the host.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace idw::ikernel::volumes {

struct Volume {
  const char* on;
  const char* type;
  const char* from;
  uint32_t flags;
  int32_t device;  // st_dev, and the first word of the fsid
  uint16_t role;   // APFS volume role
};
// The volumes of the system that runs, a phone's or a Mac's; the first is that of "/".
const Volume* table(int* count);

const Volume& of(const std::string& guest);
bool is_root(const Volume& volume, const std::string& guest);
const Volume* by_device(int32_t device);

// A Mac's disk images that are attached: each a directory, mostly /Volumes/NAME, listed in a file
// beside the root for every process to see. `directory` is the number Windows gives the directory
// that was unpacked: only that one may be removed again.
void init();  // in every process, in the session's order
bool add_image(const std::string& on, const std::string& image, uint64_t directory);
bool remove_image(const std::string& on);
bool is_image(const std::string& on);                // the mount point of one
std::string image_mounted(const std::string& image);  // where, or nothing
uint64_t image_directory(const std::string& on);
std::string image_node(const std::string& on);      // "/dev/diskNs1"
std::string image_at_node(const std::string& node);  // of "/dev/diskN" or "/dev/diskNs1", or nothing
struct Attached {
  std::string on;
  uint64_t directory;
};
std::vector<Attached> forget_images(const std::wstring& root);  // at a start: what was attached

inline constexpr uint64_t kRootInode = 2;
inline constexpr uint32_t kTypeApfs = 0x1A, kTypeOther = 0x13;
uint32_t type_number(const Volume& volume);

struct Space {
  uint64_t total, free, available;  // bytes
};
Space space_of(const Volume& volume);
// What a directory of the host holds: the entries below it and the bytes they take, a file with
// several names only once. False when a part could not be read.
bool measure_tree(const std::wstring& top, uint64_t* entries, uint64_t* bytes);
// The bytes a volume takes by itself. iOS adds up those of the system's volumes.
uint64_t used_by(const Volume& volume);

// Darwin's struct statfs with 64-bit inode numbers.
inline constexpr uint32_t kStatfsSize = 2168;
void fill_statfs(const Volume& volume, uint8_t out[kStatfsSize]);

}  // namespace idw::ikernel::volumes
