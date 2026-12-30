// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/crash_report.h"

#include <windows.h>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "base/log.h"
#include "devtools/crash_store.h"
#include "wrappers/guest_cpu.h"
#include "vm/guest_space.h"
#include "xnu/proc.h"

namespace idw::ikernel::crash_report {
namespace {

namespace space = guest_space;

constexpr uint32_t kMagic = 0xFEEDFACF, kSegment64 = 0x19, kSymbolTable = 2;
constexpr int kMaxFrames = 24;
constexpr uint64_t kAddressBits = 0x7FFFFFFFFFull;  // without a pointer's signature

struct Image {
  uint64_t base = 0, end = 0;  // of the code
  int64_t slide = 0;
  std::string name;
  uint64_t crash_info = 0;
  uint64_t symbols = 0, strings = 0;
  uint32_t symbol_count = 0;
};

template <typename T>
bool get(uint64_t from, T* out) { return space::copy_in(out, from, sizeof *out); }

std::string text_at(uint64_t address, size_t limit = 700) {
  std::string out;
  char c;
  while (address && out.size() < limit && get(address + out.size(), &c) && c) out += c == '\n' ? ' ' : c;
  return out;
}

bool read_image(Image& image) {
  struct Header {
    uint32_t magic, cpu, subtype, type, count, size, flags, reserved;
  } header;
  struct Segment {
    uint32_t command, size;
    char name[16];
    uint64_t address, length, offset, file_size;
    uint32_t protections[2], sections, flags;
  };
  struct Section {
    char name[16], segment[16];
    uint64_t address, size;
    uint32_t rest[8];
  };
  if (!get(image.base, &header) || header.magic != kMagic || header.size > 1 << 20) return false;
  uint64_t at = image.base + sizeof header, crash_info = 0, linkedit = 0;
  uint32_t table[4] = {};  // symbols, count, strings, size
  for (uint32_t i = 0; i < header.count; ++i) {
    uint32_t command[2];
    if (!get(at, &command) || command[1] < 8) break;
    Segment s;
    if (command[0] == kSegment64 && get(at, &s)) {
      if (!strncmp(s.name, "__TEXT", 16)) {
        image.slide = static_cast<int64_t>(image.base - s.address);
        image.end = image.base + s.length;
      }
      if (!strncmp(s.name, "__LINKEDIT", 16)) linkedit = s.address - s.offset;
      for (uint32_t n = 0; n < s.sections; ++n) {
        Section section;
        if (get(at + sizeof s + n * sizeof section, &section) && !strncmp(section.name, "__crash_info", 16))
          crash_info = section.address;
      }
    }
    if (command[0] == kSymbolTable) get(at + 8, &table);
    at += command[1];
  }
  const auto slide = static_cast<uint64_t>(image.slide);
  if (crash_info) image.crash_info = crash_info + slide;
  if (linkedit && table[1]) {
    image.symbols = linkedit + slide + table[0];
    image.strings = linkedit + slide + table[2];
    image.symbol_count = table[1];
  }
  return image.end != 0;
}

std::vector<Image> images() {
  std::vector<Image> out;
  uint64_t address = 0, size = 0, list = 0;
  uint32_t count = 0;
  if (!idroid::proc::dyld_info_of_pid(idroid::proc::self_pid(), &address, &size) || !address) return out;
  get(address + 4, &count);
  get(address + 8, &list);
  for (uint32_t i = 0; list && i < std::min(count, 5000u); ++i) {
    uint64_t entry[3];
    if (!get(list + i * sizeof entry, &entry)) break;
    Image image;
    image.base = entry[0];
    image.name = text_at(entry[1]);
    image.name.erase(0, image.name.rfind('/') + 1);
    if (read_image(image)) out.push_back(std::move(image));
  }
  return out;
}

std::string place(const std::vector<Image>& all, uint64_t address) {
  char text[64];
  for (const Image& image : all) {
    if (address < image.base || address >= image.end) continue;
    snprintf(text, sizeof text, "+%llu", static_cast<unsigned long long>(address - image.base));
    std::string out = image.name + text;
    struct Symbol {
      uint32_t name;
      uint8_t type, section;
      uint16_t description;
      uint64_t value;
    } symbol, best{};
    for (uint32_t i = 0; i < image.symbol_count && get(image.symbols + i * sizeof symbol, &symbol); ++i) {
      constexpr uint8_t kDebug = 0xE0, kKind = 0x0E, kInSection = 0x0E;
      if ((symbol.type & kDebug) || (symbol.type & kKind) != kInSection) continue;
      if (symbol.value + static_cast<uint64_t>(image.slide) <= address && symbol.value > best.value) best = symbol;
    }
    if (!best.value) return out;
    snprintf(text, sizeof text, "+%llu)", static_cast<unsigned long long>(address - image.slide - best.value));
    return out + " (" + text_at(image.strings + best.name, 120) + text;
  }
  snprintf(text, sizeof text, "%#llx", static_cast<unsigned long long>(address));
  return text;
}

void write_stack(const std::vector<Image>& all, uint64_t pc, uint64_t link, uint64_t frame,
                 std::vector<std::string>* frames_out) {
  const std::string top = place(all, pc);
  logf("ikernel:   at %s", top.c_str());
  if (frames_out) frames_out->push_back(top);
  link &= kAddressBits;
  for (int i = 0; i < kMaxFrames && link; ++i) {
    const std::string cur = place(all, link - 4);
    logf("ikernel:   from %s", cur.c_str());
    if (frames_out) frames_out->push_back(cur);
    uint64_t next[2];
    if (!frame || !get(frame, &next) || next[0] <= frame) break;
    frame = next[0];
    link = next[1] & kAddressBits;
  }
}

}  // namespace

void write(GuestCpu& cpu) {
  const std::vector<Image> all = images();
  devtools::crash_store::Report report;
  report.pid = idroid::proc::self_pid();
  report.process_path = idroid::proc::path_of_pid(report.pid);
  report.pc = cpu.pc();
  report.lr = cpu.x(30);
  report.fp = cpu.x(29);
  for (const Image& image : all) {
    // struct crashreporter_annotations_t: version, message, signature, backtrace, message2
    uint64_t info[5];
    if (!image.crash_info || !get(image.crash_info, &info)) continue;
    for (const uint64_t message : {info[1], info[4]})
      if (const std::string text = text_at(message); !text.empty()) {
        logf("ikernel:   %s: %s", image.name.c_str(), text.c_str());
        report.messages.push_back(image.name + ": " + text);
      }
  }
  write_stack(all, report.pc, report.lr, report.fp, &report.frames);
  devtools::crash_store::save(report);
}

}  // namespace idw::ikernel::crash_report
