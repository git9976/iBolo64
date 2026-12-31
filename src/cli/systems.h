// SPDX-License-Identifier: GPL-3.0-or-later

// The unpacked systems of this computer. Each has a directory of its own, with the root, the disk
// and all that belongs to it. They are in one folder: "instances" in the home (Places::home), or the
// one that the user has named.
#pragma once
#include <windows.h>

#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "cli/session.h"

namespace idw::systems {

struct System {
  std::wstring name;
  std::filesystem::path directory;
  std::string version, build;  // of iOS or macOS
  bool mac = false;            // macOS, not iOS
  bool complete = false;       // false: its import was cut off, or still goes on
  std::filesystem::path root() const { return directory / L"root"; }
};

std::filesystem::path folder(const std::filesystem::path& home);
// Another folder from now on; empty: the usual one again. With `move` the systems go along, which
// they can within one drive while none of them runs; else they stay where they are.
bool set_folder(const std::filesystem::path& home, const std::filesystem::path& to, bool move, std::string* wrong);
bool same_drive(const std::filesystem::path& a, const std::filesystem::path& b);

std::vector<System> all(const std::filesystem::path& home);

// The one that commands are for when they name none.
std::wstring current(const std::filesystem::path& home);
bool use(const std::filesystem::path& home, const std::wstring& name, std::string* wrong);

// Deletes the temporary files that earlier starts of iOS have set aside. Not while it runs: some may
// still be in use then. `*freed`: how many bytes that gave.
bool clean(const std::filesystem::path& root, uint64_t* freed);

// Whether a session of it is there.
bool runs(const System& system);

// Whether the system of this root is a Mac's.
bool is_mac(const std::filesystem::path& root);
// Prepares a Mac before each start: its programs and the chosen screen size, following iDroid's
// app. `*wrong` says what did not work.
bool prepare_mac(const Places& places, std::string* wrong);

// Where the keys that open the firmware stay after an import, so that another one needs no network.
std::filesystem::path keys(const std::filesystem::path& home);
bool has_keys(const std::filesystem::path& home);

// Told of each step ("system", "cryptex", "cache", "registry", "data", "graphics", "disk"), and how
// far it is, 0 to 1.
using Progress = std::function<void(const std::string& step, double share)>;
// Makes a system out of an IPSW, or of a directory with the files of one that are
// needed. Empty `name`: one that fits. What it makes is gone again when it fails. The firmware's keys
// are taken from keys(), from beside `source`, or else from Apple.
bool import(const Places& places, const std::filesystem::path& source, std::wstring* name, const Progress& progress,
            std::string* wrong);
// Deletes a system for good, unless it runs or is being imported. When it was the current one, another becomes that.
bool erase(const std::filesystem::path& home, const std::wstring& name, std::string* wrong);
// Takes away what the import of a process that was ended has left.
void discard(const std::filesystem::path& home, DWORD process);

}  // namespace idw::systems
