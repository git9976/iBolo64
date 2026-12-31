// SPDX-License-Identifier: GPL-3.0-or-later
//
// The attributes and their order follow iDroid's kernel/bsd_fs.cpp (GPL-3.0-or-later).

#include "ikernel/attributes.h"

#include <windows.h>

#include <cstring>

#include "base/log.h"
#include "ikernel/volumes.h"

namespace idw::ikernel::attributes {
namespace {

constexpr int kEinval = 22;
constexpr uint32_t kError = 0x20000000;
constexpr uint32_t kKnownCommon = 0x7FFFFFFF, kKnownDirectory = 0x3F, kKnownFile = 0x37FF & ~0x800u,
                   kKnownVolume = 0xF0FFFFFF, kValidFork = 0x3, kValidExtended = 0x1FFC;
// The extended common attributes, in the place of the fork ones.
constexpr uint32_t kRelativePath = 0x4, kLinkId = 0x10, kNoFirmlinkPath = 0x20, kRealDevice = 0x40,
                   kRealFsid = 0x80, kKnownExtended = kRelativePath | kLinkId | kNoFirmlinkPath | kRealDevice | kRealFsid;

class Packer {
 public:
  void put(const void* from, size_t size) {
    const auto* bytes = static_cast<const uint8_t*>(from);
    fixed_.insert(fixed_.end(), bytes, bytes + size);
    fixed_.resize((fixed_.size() + 3) & ~size_t{3});
  }
  void put32(uint32_t v) { put(&v, 4); }
  void put64(uint64_t v) { put(&v, 8); }
  void put(const FileTime& t) { put(&t, sizeof t); }
  void put_zeros(size_t size) { fixed_.resize(fixed_.size() + size); }
  // Data after all the fixed parts, with its place from here and its length.
  void put_text(const char* text) { put_data(text, strlen(text) + 1); }
  void put_data(const void* from, size_t size) {
    references_.push_back({fixed_.size(), data_.size()});
    const uint32_t pair[2] = {0, static_cast<uint32_t>(size)};
    put(pair, sizeof pair);
    const auto* bytes = static_cast<const uint8_t*>(from);
    data_.insert(data_.end(), bytes, bytes + size);
    data_.resize((data_.size() + 3) & ~size_t{3});
  }
  std::vector<uint8_t> finish() {
    for (const Reference& r : references_) {
      const int32_t offset = static_cast<int32_t>(fixed_.size() + r.data - r.at);
      memcpy(fixed_.data() + r.at, &offset, 4);
    }
    fixed_.insert(fixed_.end(), data_.begin(), data_.end());
    const auto size = static_cast<uint32_t>(fixed_.size());
    memcpy(fixed_.data(), &size, 4);
    return std::move(fixed_);
  }

 private:
  struct Reference { size_t at, data; };
  std::vector<uint8_t> fixed_ = std::vector<uint8_t>(4), data_;
  std::vector<Reference> references_;
};

std::string directory_of(const std::string& guest) {
  const size_t slash = guest.rfind('/');
  return slash == 0 || slash == std::string::npos ? "/" : guest.substr(0, slash);
}

uint64_t parent_inode(const std::string& guest) {
  path::Resolved parent;
  FileInfo info;
  if (path::resolve(directory_of(guest), true, &parent) || file_info(parent, &info)) return volumes::kRootInode;
  return info.inode;
}

uint32_t count_entries(const std::wstring& host) {
  WIN32_FIND_DATAW entry;
  const HANDLE find = FindFirstFileExW((host + L"\\*").c_str(), FindExInfoBasic, &entry, FindExSearchNameMatch,
                                       nullptr, FIND_FIRST_EX_LARGE_FETCH);
  if (find == INVALID_HANDLE_VALUE) return 0;
  uint32_t count = 0;
  do {
    if (wcscmp(entry.cFileName, L".") && wcscmp(entry.cFileName, L"..")) ++count;
  } while (FindNextFileW(find, &entry));
  FindClose(find);
  return count;
}

void pack_common(Packer& p, uint32_t set, const path::Resolved& file, const FileInfo& info,
                 const volumes::Volume& volume, const char* name, bool volume_root) {
  const uint64_t parent = !(set & 0x4000080) ? 0 : volume_root ? 1 : parent_inode(file.guest);
  for (uint32_t bit = 1; bit < kReturned; bit <<= 1) {
    if (!(set & bit)) continue;
    switch (bit) {
      case kName: p.put_text(name); break;
      case 0x2: p.put32(volume.device); break;
      case 0x4: p.put32(volume.device), p.put32(volumes::type_number(volume)); break;
      case 0x8: p.put32(vnode_type(info.mode)); break;
      case 0x10: p.put32(29); break;  // VT_APFS
      case 0x20: case 0x40: case 0x2000000: p.put64(info.inode); break;
      case 0x80: case 0x4000000: p.put64(parent); break;
      case 0x40000: p.put32(info.flags); break;
      case 0x100: case 0x80000: case 0x100000: p.put32(0); break;
      case 0x200: p.put(info.born); break;
      case 0x400: p.put(info.modified); break;
      case 0x800: case 0x10000000: p.put(info.changed); break;
      case 0x1000: p.put(info.accessed); break;
      case 0x2000: p.put_zeros(16); break;
      case 0x4000: p.put_zeros(32); break;
      case 0x8000: p.put32(info.uid); break;
      case 0x10000: p.put32(info.gid); break;
      case 0x20000: p.put32(info.mode); break;
      case 0x200000: p.put32(7); break;  // the user may read, write and execute
      case 0x400000: p.put_data("", 0); break;
      case 0x800000: case 0x1000000: p.put_zeros(16); break;
      case 0x8000000: p.put_text(file.guest.c_str()); break;
      case kError: break;  // placed before the others
      case 0x40000000: p.put32(4); break;  // data protection class D
    }
  }
}

void pack_volume(Packer& p, uint32_t set, const volumes::Volume& volume) {
  const volumes::Space space = volumes::space_of(volume);
  // Not in the order of their bits.
  constexpr uint8_t kOrder[] = {0,  1,  2,  3,  4,  23, 5,  6,  7,  8,  9,  10, 11, 12,
                                13, 14, 15, 16, 17, 18, 19, 28, 29, 30, 20, 22, 21};
  for (const int index : kOrder) {
    const uint32_t bit = 1u << index;
    if (!(set & bit)) continue;
    switch (bit) {
      case 0x1: p.put32(volumes::type_number(volume)); break;
      case 0x2: p.put32(0x4244); break;
      case 0x4: p.put64(space.total); break;
      case 0x8: p.put64(space.free); break;
      case 0x10: p.put64(space.available); break;
      case 0x20: case 0x40: p.put64(4096); break;
      case 0x80: p.put32(1 << 20); break;
      case 0x100: case 0x200: case 0x400: case 0x800: p.put32(0); break;
      case 0x1000: p.put_text(volume.on); break;
      case 0x2000:
        // A disk image has its own name, the last part of where it is mounted.
        if (volumes::is_image(volume.on)) p.put_text(std::strrchr(volume.on, '/') + 1);
        else p.put_text(volume.role == 0x0140 ? "Hardware" : volume.role == 1 ? "System" : "Data");
        break;
      case 0x4000: p.put32(volume.flags); break;
      case 0x8000: p.put_text(volume.from); break;
      case 0x10000: p.put64(0); break;
      case 0x20000: {
        // Formats, interfaces and two reserved words: what there is, then which bits are valid.
        // Persistent ids, links, sparse files, case-sensitive and -preserving names, fast statfs,
        // large files, hidden files, compression, 64-bit ids, paths from ids, clones.
        const uint32_t formats = 0x1 | 0x2 | 0x4 | 0x40 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x2000 | 0x4000 |
                                 0x10000 | 0x20000 | 0x04000000;
        const uint32_t interfaces = 0x2 | 0x8 | 0x80 | 0x100 | 0x200 | 0x400 | 0x800 | 0x4000 | 0x10000 | 0x40000 |
                                    0x80000;
        const uint32_t words[8] = {formats, interfaces, 0, 0, ~0u, ~0u, 0, 0};
        p.put(words, sizeof words);
        break;
      }
      case 0x40000: {
        const uint8_t uuid[16] = {static_cast<uint8_t>(volume.device)};
        p.put(uuid, sizeof uuid);
        break;
      }
      case 0x80000: case 0x200000: case 0x400000: p.put32(0); break;
      case 0x100000: p.put_text(volume.type); break;
      case 0x800000: p.put64(volumes::used_by(volume)); break;
      case 0x10000000: case 0x20000000: p.put64(0); break;
      case 0x40000000: {
        const uint32_t sets[10] = {kKnownCommon, kKnownVolume, kKnownDirectory, kKnownFile, 0,
                                   kKnownCommon, kKnownVolume, kKnownDirectory, kKnownFile, 0};
        p.put(sets, sizeof sets);
        break;
      }
    }
  }
}

}  // namespace

int pack(const path::Resolved& file, const FileInfo& info, const List& list, uint64_t options,
         std::vector<uint8_t>* out) {
  const bool use_extended = options & kExtended, returned = list.common & kReturned;
  if (list.fork & (use_extended ? kValidFork : kValidExtended)) return kEinval;
  const uint32_t extended = use_extended ? list.fork & kKnownExtended : 0;
  const uint32_t unknown[5] = {list.common & ~(kKnownCommon | kReturned), list.volume & ~kKnownVolume,
                               list.directory & ~kKnownDirectory, list.file & ~kKnownFile,
                               use_extended ? list.fork & ~kKnownExtended : 0};
  if (!returned && (unknown[0] | unknown[1] | unknown[2] | unknown[3] | unknown[4])) {
    logf("ikernel: missing attributes %#x %#x %#x %#x %#x of %s", unknown[0], unknown[1], unknown[2], unknown[3],
         unknown[4], file.guest.c_str());
    return kEinval;
  }
  const bool directory = (info.mode & kModeType) == kModeDirectory;
  const uint32_t common = list.common & kKnownCommon, of_volume = list.volume & kKnownVolume,
                 of_directory = directory ? list.directory & kKnownDirectory : 0,
                 of_file = directory ? 0 : list.file & kKnownFile;
  const volumes::Volume& volume = volumes::of(file.guest);
  const bool volume_root = volumes::is_root(volume, file.guest);
  const size_t slash = file.guest.rfind('/');
  const char* const name = file.guest.size() > slash + 1 ? file.guest.c_str() + slash + 1 : file.guest.c_str();

  Packer p;
  // The error comes right after the returned set, and only when that set does not tell enough.
  const bool with_error = (common & kError) && (!returned || (options & kPackInvalid));
  if (returned) {
    const uint32_t set[5] = {(with_error ? common : common & ~kError) | kReturned, of_volume & ~kReturned,
                             of_directory, of_file, extended};
    p.put(set, sizeof set);
  }
  if (with_error) p.put32(0);
  pack_common(p, common, file, info, volume, name, volume_root);
  if (of_volume) pack_volume(p, of_volume, volume);
  if (of_directory & 0x1) p.put32(info.links);
  if (of_directory & 0x2) p.put32(count_entries(file.host));
  if (of_directory & 0x4) p.put32(volume_root);
  if (of_directory & 0x8) p.put64(info.allocated);
  if (of_directory & 0x10) p.put32(4096);
  if (of_directory & 0x20) p.put64(info.size);
  if (of_file & 0x1) p.put32(info.links);
  if (of_file & 0x2) p.put64(info.size);
  if (of_file & 0x4) p.put64(info.allocated);
  if (of_file & 0x8) p.put32(4096);
  if (of_file & 0x10) p.put32(4096);
  if (of_file & 0x20) p.put32(info.special);
  if (of_file & 0x40) p.put32(0);
  if (of_file & 0x80) p.put32(1);
  if (of_file & 0x100) p.put_data("", 0);
  if (of_file & 0x200) p.put64(info.size);
  if (of_file & 0x400) p.put64(info.allocated);
  if (of_file & 0x1000) p.put64(0);
  if (of_file & 0x2000) p.put64(0);
  if (extended & kRelativePath)
    p.put_text(volume_root ? "/" : file.guest.c_str() + (volume.on[1] ? strlen(volume.on) : 0));
  if (extended & kLinkId) p.put64(info.inode);
  if (extended & kNoFirmlinkPath) p.put_text(file.guest.c_str());
  if (extended & kRealDevice) p.put32(volume.device);
  if (extended & kRealFsid) p.put32(volume.device), p.put32(volumes::type_number(volume));
  // Counted even when it is not packed.
  if ((common & kError) && !with_error) p.put_zeros(4);
  *out = p.finish();
  return 0;
}

}  // namespace idw::ikernel::attributes
