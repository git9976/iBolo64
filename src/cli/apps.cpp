// SPDX-License-Identifier: GPL-3.0-or-later

#include "cli/apps.h"

#include <algorithm>
#include <set>
#include <sstream>
#include <tuple>

namespace idw::apps {
namespace {

// The programs that run.
bool running(Session& session, std::set<std::string>* out, std::string* wrong) {
  std::string text, line;
  if (!session.ask({"ps"}, &text)) return *wrong = text, false;
  out->clear();
  for (std::istringstream lines(text); std::getline(lines, line);) out->insert(line.substr(line.rfind('\t') + 1));
  return true;
}

}  // namespace

bool all(Session& session, std::vector<App>* out, std::string* wrong) {
  std::set<std::string> programs;
  std::string text, line;
  if (!session.ask({"apps"}, &text)) return *wrong = text, false;
  if (!running(session, &programs, wrong)) return false;
  out->clear();
  for (std::istringstream lines(text); std::getline(lines, line);) {
    App app;
    std::string kind;
    std::istringstream fields(line);
    std::getline(fields, app.id, '\t');
    std::getline(fields, kind, '\t');
    std::getline(fields, app.program, '\t');
    std::getline(fields, app.name);
    app.user = kind == "User";
    app.runs = programs.count(app.program);
    if (!app.program.empty()) out->push_back(std::move(app));
  }
  std::sort(out->begin(), out->end(), [](const App& a, const App& b) { return std::tie(b.user, a.name, a.id) < std::tie(a.user, b.name, b.id); });
  return true;
}

bool find(Session& session, const std::string& id, App* out, std::string* wrong) {
  std::vector<App> apps;
  if (!all(session, &apps, wrong)) return false;
  const auto found = std::find_if(apps.begin(), apps.end(), [&](const App& a) { return !_stricmp(a.id.c_str(), id.c_str()); });
  if (found == apps.end()) return *wrong = "no such app: " + id + " (ibolo64 apps lists them)", false;
  *out = *found;
  return true;
}

bool launch(Session& session, const std::string& id, std::string* wrong) {
  App app;
  return find(session, id, &app, wrong) && session.ask({"launch", app.id}, wrong);
}

bool close(Session& session, const App& app, std::string* wrong) {
  constexpr int kLooks = 100;
  constexpr DWORD kBetween = 100;
  std::set<std::string> programs;
  for (int i = 0; i < kLooks; ++i) {
    if (!running(session, &programs, wrong)) return false;
    if (!programs.count(app.program)) return true;
    if (!i) session.ask({"close", app.program}, wrong);
    Sleep(kBetween);
  }
  return *wrong = "it does not end", false;
}

}  // namespace idw::apps
