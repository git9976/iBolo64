// SPDX-License-Identifier: GPL-3.0-or-later

// The apps of a running iOS. Those that return false say in `*wrong` why.
#pragma once
#include <string>
#include <vector>

#include "cli/session.h"

namespace idw::apps {

struct App {
  std::string id, name, program;  // program: its path in iOS
  bool user = false;              // not the system's
  bool runs = false;
  std::string process() const { return program.substr(program.rfind('/') + 1); }
};

// The user's first, by name.
bool all(Session& session, std::vector<App>* out, std::string* wrong);
bool find(Session& session, const std::string& id, App* out, std::string* wrong);
bool launch(Session& session, const std::string& id, std::string* wrong);
// Waits until it is gone. One that does not run is closed.
bool close(Session& session, const App& app, std::string* wrong);

}  // namespace idw::apps
