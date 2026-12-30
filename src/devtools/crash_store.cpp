// SPDX-License-Identifier: GPL-3.0-or-later

#include "devtools/crash_store.h"

#include <windows.h>

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "devtools/json.h"
#include "ikernel/path.h"

namespace idw::devtools::crash_store {

void save(const Report& report) {
  const std::wstring dir_str = ikernel::path::beside_root(L"crashes");
  if (dir_str.empty()) return;
  std::error_code ec;
  const std::filesystem::path dir(dir_str);
  std::filesystem::create_directories(dir, ec);
  if (ec) return;

  SYSTEMTIME st{};
  GetSystemTime(&st);
  char name[128];
  snprintf(name, sizeof name, "%04u%02u%02u-%02u%02u%02u-%03u-pid%d.json",
           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds, report.pid);
  char iso[64];
  snprintf(iso, sizeof iso, "%04u-%02u-%02uT%02u:%02u:%02u.%03uZ",
           st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, st.wMilliseconds);

  std::string out = "{\n";
  out += "  \"timestamp\": " + json::quote(iso) + ",\n";
  out += "  \"pid\": " + std::to_string(report.pid) + ",\n";
  out += "  \"process\": " + json::quote(report.process_path) + ",\n";
  out += "  \"pc\": " + json::hex64(report.pc) + ",\n";
  out += "  \"lr\": " + json::hex64(report.lr) + ",\n";
  out += "  \"fp\": " + json::hex64(report.fp) + ",\n";
  out += "  \"messages\": [";
  for (size_t i = 0; i < report.messages.size(); ++i) {
    if (i) out += ", ";
    out += json::quote(report.messages[i]);
  }
  out += "],\n  \"frames\": [";
  for (size_t i = 0; i < report.frames.size(); ++i) {
    if (i) out += ",\n    ";
    else out += "\n    ";
    out += json::quote(report.frames[i]);
  }
  if (!report.frames.empty()) out += "\n  ";
  out += "]\n}\n";

  std::ofstream file(dir / name, std::ios::binary | std::ios::trunc);
  if (file) file.write(out.data(), static_cast<std::streamsize>(out.size()));
}

}  // namespace idw::devtools::crash_store
