// SPDX-License-Identifier: GPL-3.0-or-later

// What a terminal makes of what is typed and written (src/ikernel/line_discipline.h).
#include <cstdio>
#include <string>

#include "ikernel/line_discipline.h"

namespace {

namespace discipline = idw::ikernel::line_discipline;
using discipline::Action;

int g_failed;

// Each action as text: P(rogram), E(nd of input), S(hown), K(ill, with the signal).
std::string typed(const discipline::Termios& t, discipline::Line& line, const std::string& keys) {
  std::string out;
  for (const Action& a : discipline::type(t, line, keys)) {
    if (a.kind == Action::kForProgram) out += "P[" + a.bytes + "]";
    if (a.kind == Action::kEndOfInput) out += "E";
    if (a.kind == Action::kEcho) out += "S[" + a.bytes + "]";
    if (a.kind == Action::kSignal) out += "K" + std::to_string(a.signal);
  }
  return out;
}

void same(const char* what, const std::string& got, const std::string& expected) {
  if (got == expected) return;
  ++g_failed;
  printf("%s: got \"%s\", expected \"%s\"\n", what, got.c_str(), expected.c_str());
}

}  // namespace

int main() {
  const discipline::Termios cooked = discipline::defaults();
  discipline::Line line;

  same("a line waits for its end", typed(cooked, line, "ls"), "S[ls]");
  same("return ends it", typed(cooked, line, "\r"), "S[\r\n]P[ls\n]");
  same("delete erases", typed(cooked, line, "ab\x7f"), "S[ab\b \b]");
  same("the rest of the line", typed(cooked, line, "c\n"), "S[c\r\n]P[ac\n]");
  discipline::Termios utf8 = cooked;  // as Terminal sets it
  utf8.input |= discipline::kUtf8;
  same("a letter of two bytes goes at once", typed(utf8, line, "\xc3\xa9\x7f\n"), "S[\xc3\xa9\b \b\r\n]P[\n]");
  same("control-U takes the line", typed(cooked, line, "ab\x15\n"), "S[ab\b \b\b \b\r\n]P[\n]");
  same("control-W takes a word", typed(cooked, line, "ab cd\x17\n"), "S[ab cd\b \b\b \b\r\n]P[ab \n]");
  same("control-D on a line gives it", typed(cooked, line, "ab\x04"), "S[ab]P[ab]");
  same("control-D alone ends the input", typed(cooked, line, "\x04"), "E");
  same("control-C interrupts and drops the line", typed(cooked, line, "ab\x03\n"), "S[ab^C]K2S[\r\n]P[\n]");
  same("control-Z suspends", typed(cooked, line, "\x1a"), "S[^Z]K18");

  discipline::Termios raw = cooked;
  raw.local &= ~(discipline::kCanonical | discipline::kEcho | discipline::kSignals);
  raw.input &= ~discipline::kReturnToNewline;
  same("raw passes everything", typed(raw, line, "a\x7f\x03\r"), "P[a\x7f\x03\r]");

  same("output gets returns", discipline::output(cooked, "a\nb"), "a\r\nb");
  discipline::Termios plain = cooked;
  plain.output &= ~discipline::kProcess;
  same("unprocessed output", discipline::output(plain, "a\nb"), "a\nb");

  if (!g_failed) printf("line discipline: all as expected\n");
  return g_failed ? 1 : 0;
}
