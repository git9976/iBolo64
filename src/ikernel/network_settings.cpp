// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/network_settings.h"

#include <windows.h>

#include <string>

#include "base/log.h"
#include "ikernel/internet.h"
#include "ikernel/path.h"
#include "xnu/identity.h"

namespace idw::ikernel::network_settings {
namespace {

constexpr char kFolder[] = "/private/var/preferences/SystemConfiguration";
constexpr char kMacFolder[] = "/Library/Preferences/SystemConfiguration";  // as iDroid's tools/fwprep/macnet.go
constexpr wchar_t kFile[] = L"\\preferences.plist";
constexpr char kService[] = "7C1B6B0E-5B0A-4E0C-9D39-4B1D5D6E0A01", kSet[] = "7C1B6B0E-5B0A-4E0C-9D39-4B1D5D6E0A02";

std::string text_of(uint32_t ip) {
  return std::to_string(ip >> 24) + "." + std::to_string(ip >> 16 & 255) + "." + std::to_string(ip >> 8 & 255) + "." +
         std::to_string(ip & 255);
}
std::string key(const std::string& name, const std::string& value) { return "<key>" + name + "</key>" + value; }
std::string word(const std::string& value) { return "<string>" + value + "</string>"; }
std::string list(const std::string& value) { return "<array>" + value + "</array>"; }
std::string dictionary(const std::string& value) { return "<dict>" + value + "</dict>"; }

std::string settings() {
  using namespace internet;
  const std::string service = kService, set = kSet;
  const std::string ethernet =
      key("DNS", dictionary(key("ServerAddresses", list(word(text_of(kResolver)))))) +
      key("IPv4", dictionary(key("Addresses", list(word(text_of(kSelf)))) + key("ConfigMethod", word("Manual")) +
                             key("Router", word(text_of(kRouter))) + key("SubnetMasks", list(word(text_of(kMask)))))) +
      key("Interface", dictionary(key("DeviceName", word("en0")) + key("Hardware", word("Ethernet")) + key("Type", word("Ethernet")) +
                                  key("UserDefinedName", word("Ethernet")))) +
      key("Proxies", dictionary(key("ExceptionsList", list(word("*.local") + word("169.254/16"))) + key("FTPPassive", "<integer>1</integer>"))) +
      key("UserDefinedName", word("Ethernet"));
  const std::string network =
      key("Global", dictionary(key("IPv4", dictionary(key("ServiceOrder", list(word(service))))))) +
      key("Service", dictionary(key(service, dictionary(key("__LINK__", word("/NetworkServices/" + service))))));
  return "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
         "<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" \"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n"
         "<plist version=\"1.0\">" +
         dictionary(key("CurrentSet", word("/Sets/" + set)) + key("Model", word(idroid::identity::mac() ? idroid::identity::get().machine : idroid::identity::get().board)) +
                    key("NetworkServices", dictionary(key(service, dictionary(ethernet)))) +
                    key("Sets", dictionary(key(set, dictionary(key("Network", dictionary(network)) + key("UserDefinedName", word("Automatic"))))))) +
         "</plist>\n";
}

}  // namespace

void prepare() {
  path::Resolved r;
  if (path::resolve(idroid::identity::mac() ? kMacFolder : kFolder, true, &r)) return;
  // A system that has not been started yet has no such folder.
  CreateDirectoryW(r.host.c_str(), nullptr);
  // Written over, not replaced: its owner and mode stay.
  const HANDLE file = CreateFileW((r.host + kFile).c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return;
  LARGE_INTEGER size;
  std::string now;
  DWORD done = 0;
  if (GetFileSizeEx(file, &size) && size.QuadPart > 0 && size.QuadPart < 1 << 20) {
    now.resize(static_cast<size_t>(size.QuadPart));
    if (!ReadFile(file, now.data(), static_cast<DWORD>(now.size()), &done, nullptr)) now.clear();
  }
  // Both kinds of property lists have such text as it is. What somebody has entered by hand stays.
  if (now.empty() || now.find("DHCP") != std::string::npos) {
    const std::string next = settings();
    const LARGE_INTEGER start{};
    if (!SetFilePointerEx(file, start, nullptr, FILE_BEGIN) ||
        !WriteFile(file, next.data(), static_cast<DWORD>(next.size()), &done, nullptr) || !SetEndOfFile(file))
      logf("ikernel: cannot enter the network settings (error %lu)", GetLastError());
  }
  CloseHandle(file);
}

}  // namespace idw::ikernel::network_settings
