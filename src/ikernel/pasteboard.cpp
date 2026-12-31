// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/pasteboard.h"

#define _CRT_RAND_S  // rand_s()
#include <cstdlib>

#include <windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <bit>
#include <iterator>
#include <cstdint>
#include <cstring>
#include <string_view>
#include <utility>
#include <vector>

#include "base/log.h"
#include "ikernel/commpage.h"
#include "ikernel/mac_pasteboard.h"
#include "ikernel/path.h"
#include "ikernel/sysctl.h"
#include "kernel/ipc.h"
#include "xnu/identity.h"
#include "xnu/proc.h"

namespace idw::ikernel::pasteboard {
namespace {

constexpr char kFolder[] = "/private/var/mobile/Library/Caches/com.apple.Pasteboard";
constexpr char kGeneral[] = "com.apple.UIKit.pboard.general";
constexpr char kChanged[] = "com.apple.pasteboard.notify.changed";
constexpr char kDaemon[] = "/Pasteboard.framework/Support/pasted";
constexpr char kHomeScreen[] = "/SpringBoard";
constexpr char kText[] = "public.utf8-plain-text";
constexpr const char* kTexts[] = {kText, "public.text", "public.plain-text", "public.url"};
constexpr size_t kMostText = 16 << 20;

using Bytes = std::string;

std::string hexadecimal(const uint8_t* data, size_t size, const char* digits) {
  std::string out;
  for (size_t i = 0; i < size; ++i) {
    out += digits[data[i] >> 4];
    out += digits[data[i] & 15];
  }
  return out;
}
std::string sha1(const std::string& text) {
  uint8_t digest[20] = {};
  BCryptHash(BCRYPT_SHA1_ALG_HANDLE, nullptr, 0, reinterpret_cast<PUCHAR>(const_cast<char*>(text.data())),
             static_cast<ULONG>(text.size()), digest, sizeof digest);
  return hexadecimal(digest, sizeof digest, "0123456789abcdef");
}
std::string uuid_text(const Bytes& bytes) {
  std::string out = hexadecimal(reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size(), "0123456789ABCDEF");
  for (const size_t at : {8, 13, 18, 23}) out.insert(at, 1, '-');
  return out;
}
Bytes uuid_bytes(const std::string& text) {
  Bytes out;
  std::string digits;
  std::copy_if(text.begin(), text.end(), std::back_inserter(digits), [](char c) { return c != '-'; });
  for (size_t i = 0; i + 1 < digits.size(); i += 2) out += static_cast<char>(strtoul(digits.substr(i, 2).c_str(), nullptr, 16));
  return out;
}
Bytes new_uuid() {
  Bytes out;
  for (int i = 0; i < 4; ++i) {
    unsigned word = 0;
    rand_s(&word);
    out.append(reinterpret_cast<const char*>(&word), sizeof word);
  }
  out[6] = static_cast<char>((out[6] & 0x0F) | 0x40);
  out[8] = static_cast<char>((out[8] & 0x3F) | 0x80);
  return out;
}

std::wstring general_folder() {
  const std::string name = sha1(kGeneral);
  return folder() + L"\\" + std::wstring(name.begin(), name.end());
}
std::wstring data_file(const Bytes& item, const std::string& type) {
  const std::string name = sha1(uuid_text(item) + "-" + type);
  return general_folder() + L"\\" + std::wstring(name.begin(), name.end());
}

bool read_file(const std::wstring& path, Bytes* out) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_EXISTING, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  LARGE_INTEGER size;
  DWORD done = 0;
  bool ok = GetFileSizeEx(file, &size) && size.QuadPart <= static_cast<LONGLONG>(kMostText);
  if (ok) {
    out->resize(static_cast<size_t>(size.QuadPart));
    ok = ReadFile(file, out->data(), static_cast<DWORD>(out->size()), &done, nullptr) && done == out->size();
  }
  CloseHandle(file);
  return ok;
}
// Written over, not replaced: its owner and mode stay.
bool write_file(const std::wstring& path, const Bytes& data) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                  OPEN_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD done = 0;
  const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &done, nullptr) && SetEndOfFile(file);
  CloseHandle(file);
  return ok;
}

// Binary property lists.

enum Kind : uint8_t { kSimple = 0, kInteger = 1, kReal = 2, kData = 4, kAscii = 5, kUid = 8, kArray = 10, kDictionary = 13 };

class Reader {
 public:
  explicit Reader(const Bytes& list) : list_(list) {
    constexpr size_t kTrailer = 32;
    if (!list.starts_with("bplist00") || list.size() < 8 + kTrailer) return;
    const size_t t = list.size() - kTrailer;
    offset_size_ = static_cast<uint8_t>(list[t + 6]);
    ref_size_ = static_cast<uint8_t>(list[t + 7]);
    count_ = number(t + 8, 8);
    top_ = number(t + 16, 8);
    table_ = number(t + 24, 8);
    if (!offset_size_ || offset_size_ > 8 || !ref_size_ || ref_size_ > 8 || count_ > list.size() || table_ > t ||
        count_ * offset_size_ > t - table_)
      count_ = 0;
    objects_ = in(top_, "$objects");
  }
  // The object that a keyed archive names `key` in `object`.
  uint64_t get(uint64_t object, std::string_view key) const { return follow(in(object, key)); }
  uint64_t root() const { return get(in(top_, "$top"), "root"); }
  std::vector<uint64_t> elements(uint64_t object) const {
    std::vector<uint64_t> out;
    const uint64_t list = in(object, "NS.objects");
    const Head h = head(list);
    if (h.kind == kArray)
      for (uint64_t i = 0; i < h.size; ++i) out.push_back(follow(number(h.at + i * ref_size_, ref_size_)));
    return out;
  }
  // The value that an archived dictionary has for a string.
  uint64_t value(uint64_t dictionary, std::string_view key) const {
    const Head keys = head(in(dictionary, "NS.keys"));
    const std::vector<uint64_t> values = elements(dictionary);
    for (uint64_t i = 0; keys.kind == kArray && i < keys.size && i < values.size(); ++i)
      if (bytes(follow(number(keys.at + i * ref_size_, ref_size_))) == key) return values[i];
    return kNone;
  }
  Bytes bytes(uint64_t object) const {
    const Head h = head(object);
    return h.kind == kData || h.kind == kAscii ? list_.substr(h.at, h.size) : Bytes{};
  }
  Bytes uuid(uint64_t object) const {
    const Bytes out = bytes(in(object, "NS.uuidbytes"));
    return out.size() == 16 ? out : Bytes{};
  }
  uint64_t integer(uint64_t object) const {
    const Head h = head(object);
    return h.kind == kInteger ? number(h.at, h.size) : 0;
  }

 private:
  static constexpr uint64_t kNone = ~uint64_t{0};
  struct Head {
    uint8_t kind = 0xFF;
    uint64_t at = 0, size = 0;
  };
  uint64_t number(uint64_t at, uint64_t size) const {
    if (at > list_.size() || size > list_.size() - at) return kNone;
    uint64_t out = 0;
    for (uint64_t i = 0; i < size; ++i) out = out << 8 | static_cast<uint8_t>(list_[at + i]);
    return out;
  }
  Head head(uint64_t object) const {
    if (object >= count_) return {};
    const uint64_t at = number(table_ + object * offset_size_, offset_size_);
    if (at >= list_.size()) return {};
    const uint8_t mark = static_cast<uint8_t>(list_[at]);
    Head h{static_cast<uint8_t>(mark >> 4), at + 1, mark & uint64_t{15}};
    if (h.kind == kInteger || h.kind == kReal) h.size = uint64_t{1} << std::min<uint64_t>(h.size, 4);
    else if (h.kind == kUid) h.size += 1;
    else if (h.kind != kSimple && h.size == 15) {
      const uint64_t wide = uint64_t{1} << (number(h.at, 1) & 3);
      h.size = number(h.at + 1, wide);
      h.at += 1 + wide;
    }
    const uint64_t each = h.kind == kArray ? ref_size_ : h.kind == kDictionary ? 2 * ref_size_ : 1;
    if (h.at > list_.size() || h.size > (list_.size() - h.at) / each) return {};
    return h;
  }
  uint64_t in(uint64_t object, std::string_view key) const {
    const Head h = head(object);
    if (h.kind != kDictionary) return kNone;
    for (uint64_t i = 0; i < h.size; ++i)
      if (bytes(number(h.at + i * ref_size_, ref_size_)) == key) return number(h.at + (h.size + i) * ref_size_, ref_size_);
    return kNone;
  }
  // Where a UID leads: into the archive's list of objects.
  uint64_t follow(uint64_t object) const {
    const Head h = head(object), all = head(objects_);
    if (h.kind != kUid) return object;
    const uint64_t which = number(h.at, h.size);
    return all.kind == kArray && which < all.size ? number(all.at + which * ref_size_, ref_size_) : kNone;
  }

  const Bytes& list_;
  uint64_t offset_size_ = 0, ref_size_ = 0, count_ = 0, top_ = 0, table_ = 0, objects_ = kNone;
};

// Makes a keyed archive of less than 256 values.
class Writer {
 public:
  struct Ref {
    uint8_t at;  // among the values of the list
  };
  using Fields = std::vector<std::pair<std::string, Ref>>;

  Writer() { keep(text("$null")); }

  Ref boolean(bool on) { return add(Bytes(1, on ? '\x09' : '\x08')); }
  Ref integer(uint64_t value) { return add('\x13' + big(value, 8)); }
  Ref real(double value) { return add('\x23' + big(std::bit_cast<uint64_t>(value), 8)); }
  Ref text(const std::string& value) { return add(mark(kAscii, value.size()) + value); }
  Ref data(const Bytes& value) { return add(mark(kData, value.size()) + value); }

  // Of the archive's objects; what these give stands for the object elsewhere.
  Ref keep(Ref object) {
    const auto it = std::find(kept_.begin(), kept_.end(), object.at);
    const size_t which = static_cast<size_t>(it - kept_.begin());
    if (it == kept_.end()) kept_.push_back(object.at);
    return add('\x80' + big(which, 1));
  }
  Ref null() { return add(Bytes("\x80\x00", 2)); }
  Ref object(const std::string& kind, Fields fields) {
    fields.emplace_back("$class", keep(dictionary({{"$classname", text(kind)}, {"$classes", array({text(kind), text("NSObject")})}})));
    return keep(dictionary(fields));
  }
  Ref list(const std::vector<Ref>& elements) { return object("NSArray", {{"NS.objects", array(elements)}}); }
  Ref map(const Fields& entries) {
    std::vector<Ref> keys, values;
    for (const auto& [key, value] : entries) {
      keys.push_back(keep(text(key)));
      values.push_back(value);
    }
    return object("NSDictionary", {{"NS.keys", array(keys)}, {"NS.objects", array(values)}});
  }
  Ref uuid(const Bytes& bytes) { return object("NSUUID", {{"NS.uuidbytes", data(bytes)}}); }
  Ref date(double since_2001) { return object("NSDate", {{"NS.time", real(since_2001)}}); }

  Bytes finish(Ref root) {
    std::vector<Ref> kept;
    for (const uint8_t at : kept_) kept.push_back({at});
    const Ref top = dictionary({{"$version", integer(100000)}, {"$archiver", text("NSKeyedArchiver")},
                                {"$top", dictionary({{"root", root}})}, {"$objects", array(kept)}});
    Bytes out = "bplist00", table;
    for (const Bytes& value : values_) {
      table += big(out.size(), 4);
      out += value;
    }
    const size_t at = out.size();
    out += table + Bytes(6, '\0') + '\x04' + '\x01' + big(values_.size(), 8) + big(top.at, 8) + big(at, 8);
    return out;
  }

 private:
  static Bytes big(uint64_t value, int size) {
    Bytes out;
    for (int i = size; i--;) out += static_cast<char>(value >> 8 * i);
    return out;
  }
  static Bytes mark(Kind kind, size_t size) {
    if (size < 15) return Bytes(1, static_cast<char>(kind << 4 | size));
    return static_cast<char>(kind << 4 | 15) + ('\x12' + big(size, 4));
  }
  Ref add(const Bytes& value) {
    const auto it = std::find(values_.begin(), values_.end(), value);
    const size_t at = static_cast<size_t>(it - values_.begin());
    if (it == values_.end()) values_.push_back(value);
    return {static_cast<uint8_t>(at)};
  }
  Ref array(const std::vector<Ref>& elements) {
    Bytes out = mark(kArray, elements.size());
    for (const Ref r : elements) out += static_cast<char>(r.at);
    return add(out);
  }
  Ref dictionary(const Fields& fields) {
    Bytes keys, values;
    for (const auto& [key, value] : fields) {
      keys += static_cast<char>(text(key).at);
      values += static_cast<char>(value.at);
    }
    return add(mark(kDictionary, fields.size()) + keys + values);
  }

  std::vector<Bytes> values_;
  std::vector<uint8_t> kept_;
};

double seconds_since_2001() {
  FILETIME now;
  GetSystemTimePreciseAsFileTime(&now);
  constexpr double kFrom1601 = 12622780800.0;
  return static_cast<double>(uint64_t{now.dwHighDateTime} << 32 | now.dwLowDateTime) / 1e7 - kFrom1601;
}

Bytes describe(const Bytes& identity, const Bytes& item, uint64_t changes) {
  constexpr double kKept = 7 * 24 * 3600;
  Writer w;
  const std::string session = sysctl::boot_session();
  const Writer::Ref no = w.keep(w.boolean(false)), zero = w.keep(w.integer(0));
  const double now = seconds_since_2001();
  const Writer::Ref one = w.object("PBItem", {{"UUID", w.uuid(item)},
                                              {"typeOrder", w.list({w.keep(w.text(kText))})},
                                              {"dataAvailability", w.map({{kText, no}})},
                                              {"preferredRepresentation", w.map({{kText, zero}})},
                                              {"visibility", w.map({{kText, zero}})},
                                              {"metadata", w.map({})},
                                              {"isStoredOnServer", w.boolean(true)}});
  const Writer::Ref metadata = w.map({{"localOnly", no},
                                      {"expirationDate", w.date(now + kKept)},
                                      {"name", w.keep(w.text(kGeneral))},
                                      {"changeCount", w.keep(w.integer(changes))}});
  return w.finish(w.object("PBItemCollection",
                           {{"UUID", w.uuid(identity)},
                            {"items", w.list({one})},
                            {"metadata", metadata},
                            {"privateMetadata", w.map({{"persistedBootSession", w.keep(w.text(session))}})},
                            {"saveBootSession", w.uuid(uuid_bytes(session))},
                            {"saveTimestamp", w.integer(commpage::absolute_time())},
                            {"creationDate", w.date(now)},
                            {"localizedName", w.keep(w.text("Windows"))},
                            {"bundleIdentifier", w.null()},
                            {"teamIdentifier", w.null()},
                            {"persistentIdentifier", w.null()},
                            {"originatorDataOwner", w.integer(1)},
                            {"deviceLocked", no},
                            {"allowedToCopyOnPaste", w.boolean(false)},
                            {"isOrWasRemote", w.boolean(false)}}));
}

// The daemon keeps what it has read. iOS starts it again when somebody asks for it.
void end_daemon() {
  constexpr int kLooks = 50;
  constexpr DWORD kBetween = 20;
  for (int look = 0; look < kLooks; ++look) {
    bool runs = false;
    for (const auto& p : idroid::proc::work())
      if (p.path.ends_with(kDaemon)) {
        runs = true;
        if (!look) idroid::proc::end_for_memory(p.pid, true);
      }
    if (!runs) return;
    Sleep(kBetween);
  }
}

}  // namespace

std::wstring folder() {
  if (idroid::identity::mac()) return mac_pasteboard::folder();
  path::Resolved r;
  return path::resolve(kFolder, true, &r) ? std::wstring{} : r.host;
}

bool read(Content* out) {
  if (idroid::identity::mac()) return mac_pasteboard::read(out);
  *out = {};
  Bytes list;
  if (!read_file(general_folder() + L"\\Manifest.plist", &list)) return GetLastError() == ERROR_FILE_NOT_FOUND || GetLastError() == ERROR_PATH_NOT_FOUND;
  const Reader r(list);
  const uint64_t root = r.root();
  const Bytes identity = r.uuid(r.get(root, "UUID"));
  if (identity.empty()) return false;
  for (const uint64_t item : r.elements(r.get(root, "items"))) {
    std::vector<Bytes> types;
    for (const uint64_t type : r.elements(r.get(item, "typeOrder"))) types.push_back(r.bytes(type));
    for (const char* type : kTexts) {
      if (std::find(types.begin(), types.end(), type) == types.end()) continue;
      if (!read_file(data_file(r.uuid(r.get(item, "UUID")), type), &out->text)) return false;
      if (out->text.starts_with("bplist")) out->text.clear();
      if (!out->text.empty()) break;
    }
    if (!out->text.empty()) break;
  }
  out->identity = uuid_text(identity);
  return true;
}

std::string write(const std::string& text) {
  if (idroid::identity::mac()) return mac_pasteboard::write(text);
  if (text.empty() || text.size() > kMostText || folder().empty()) return {};
  const std::wstring place = general_folder(), manifest = place + L"\\Manifest.plist";
  Bytes before;
  uint64_t changes = 1;
  if (read_file(manifest, &before)) {
    const Reader r(before);
    changes = r.integer(r.value(r.get(r.root(), "metadata"), "changeCount")) + 1;
  }
  const Bytes identity = new_uuid(), item = new_uuid();
  const std::wstring data = data_file(item, kText);
  CreateDirectoryW(folder().c_str(), nullptr);
  CreateDirectoryW(place.c_str(), nullptr);
  if (!write_file(data, text) || !write_file(manifest, describe(identity, item, changes))) {
    logf("ikernel: cannot put a text on the pasteboard (error %lu)", GetLastError());
    return {};
  }
  // What was there before.
  WIN32_FIND_DATAW found;
  const HANDLE all = FindFirstFileW((place + L"\\*").c_str(), &found);
  if (all != INVALID_HANDLE_VALUE) {
    constexpr size_t kNameLength = 40;
    do {
      const std::wstring name = found.cFileName;
      if (name.size() == kNameLength && !data.ends_with(name)) DeleteFileW((place + L"\\" + name).c_str());
    } while (FindNextFileW(all, &found));
    FindClose(all);
  }
  end_daemon();
  // The apps look again only when the state is another one. The daemon counts it up from a random number.
  uint64_t state = 0;
  std::memcpy(&state, identity.data(), sizeof state);
  for (const auto& p : idroid::proc::work())
    if (p.path.ends_with(kHomeScreen)) idroid::ipc::post_notification(p.pid, kChanged, state);
  return uuid_text(identity);
}

}  // namespace idw::ikernel::pasteboard
