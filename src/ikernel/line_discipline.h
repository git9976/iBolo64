// SPDX-License-Identifier: GPL-3.0-or-later

// What a terminal does with what is typed and written: echo, editing a line, the keys that send
// signals. Darwin's termios.
#pragma once
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace idw::ikernel::line_discipline {

// Darwin's struct termios.
struct Termios {
  uint64_t input, output, control, local;  // c_iflag, c_oflag, c_cflag, c_lflag
  uint8_t cc[20];
  uint64_t input_speed, output_speed;
};
static_assert(sizeof(Termios) == 72);

// c_iflag, c_oflag, c_lflag
inline constexpr uint64_t kStrip = 0x20, kNewlineToReturn = 0x40, kIgnoreReturn = 0x80, kReturnToNewline = 0x100,
                          kFlowControl = 0x200, kUtf8 = 0x4000;
inline constexpr uint64_t kProcess = 0x1, kNewlineAsBoth = 0x2, kOutputReturnToNewline = 0x10;
inline constexpr uint64_t kEraseShows = 0x2, kEcho = 0x8, kEchoNewline = 0x10, kEchoControl = 0x40, kSignals = 0x80,
                          kCanonical = 0x100, kExtended = 0x400, kNoFlush = 0x80000000;
// c_cc
inline constexpr int kEndOfFile = 0, kEndOfLine = 1, kEndOfLine2 = 2, kErase = 3, kWordErase = 4, kKill = 5,
                     kInterrupt = 8, kQuit = 9, kSuspend = 10, kStart = 12, kStop = 13, kMinimum = 16, kTime = 17;
inline constexpr uint8_t kDisabled = 0xFF;

inline Termios defaults() {
  Termios t{};
  t.input = 0x2B02;    // BRKINT ICRNL IXON IXANY IMAXBEL
  t.output = 0x3;      // OPOST ONLCR
  t.control = 0x4B00;  // CS8 CREAD HUPCL
  t.local = 0x5CB;     // ECHOKE ECHOE ECHOK ECHO ECHOCTL ISIG ICANON IEXTEN
  constexpr uint8_t kKeys[20] = {4, 0xFF, 0xFF, 127, 23, 21, 18, 0, 3, 28, 26, 25, 17, 19, 22, 15, 1, 0, 20, 0};
  for (int i = 0; i < 20; ++i) t.cc[i] = kKeys[i];
  t.input_speed = t.output_speed = 9600;
  return t;
}

// The line that is being typed, in canonical mode.
struct Line {
  uint32_t size = 0;
  char bytes[4096];
};

struct Action {
  enum Kind { kForProgram, kEndOfInput, kEcho, kSignal } kind;
  std::string bytes;
  int signal = 0;
};

// What a program writes, as the terminal gets it.
inline std::string output(const Termios& t, std::string_view written) {
  if (!(t.output & kProcess)) return std::string(written);
  std::string out;
  out.reserve(written.size());
  for (const char c : written) {
    if (c == '\n' && (t.output & kNewlineAsBoth)) out += "\r\n";
    else if (c == '\r' && (t.output & kOutputReturnToNewline)) out += '\n';
    else out += c;
  }
  return out;
}

// What the keys typed lead to, in order.
inline std::vector<Action> type(const Termios& t, Line& line, std::string_view typed) {
  std::vector<Action> out;
  const auto add = [&](Action::Kind kind, std::string_view bytes) {
    if (out.empty() || out.back().kind != kind) out.push_back({kind, {}});
    out.back().bytes += bytes;
  };
  const auto shown_as_two = [&](uint8_t c) {
    return (t.local & kEchoControl) && (c < 32 || c == 127) && c != '\n' && c != '\t';
  };
  const auto echo = [&](uint8_t c) {
    const bool newline = c == '\n' && (t.local & kEchoNewline) && (t.local & kCanonical);
    if (!(t.local & kEcho) && !newline) return;
    std::string shown(1, static_cast<char>(c));
    if (shown_as_two(c)) shown = {'^', static_cast<char>(c ^ 0x40)};
    add(Action::kEcho, output(t, shown));
  };
  const auto erase = [&] {
    if (!line.size) return;
    if (t.input & kUtf8)
      while (line.size > 1 && (line.bytes[line.size - 1] & 0xC0) == 0x80) --line.size;
    const auto c = static_cast<uint8_t>(line.bytes[--line.size]);
    if (!(t.local & kEcho) || !(t.local & kEraseShows)) return;
    for (int i = shown_as_two(c) ? 2 : 1; i; --i) add(Action::kEcho, "\b \b");
  };
  const auto is = [&](uint8_t c, int key) { return t.cc[key] != kDisabled && c == t.cc[key]; };
  const auto give_line = [&] {
    add(Action::kForProgram, {line.bytes, line.size});
    line.size = 0;
  };
  for (const char byte : typed) {
    auto c = static_cast<uint8_t>(byte);
    if (t.input & kStrip) c &= 0x7F;
    if (c == '\r') {
      if (t.input & kIgnoreReturn) continue;
      if (t.input & kReturnToNewline) c = '\n';
    } else if (c == '\n' && (t.input & kNewlineToReturn)) {
      c = '\r';
    }
    if (t.local & kSignals) {
      constexpr int kSigint = 2, kSigquit = 3, kSigtstp = 18;
      const int signal = is(c, kInterrupt) ? kSigint : is(c, kQuit) ? kSigquit : is(c, kSuspend) ? kSigtstp : 0;
      if (signal) {
        if (!(t.local & kNoFlush)) line.size = 0;
        echo(c);
        out.push_back({Action::kSignal, {}, signal});
        continue;
      }
    }
    if ((t.input & kFlowControl) && (is(c, kStart) || is(c, kStop))) continue;
    if (!(t.local & kCanonical)) {
      const char one = static_cast<char>(c);
      add(Action::kForProgram, {&one, 1});
      echo(c);
      continue;
    }
    if (is(c, kErase)) {
      erase();
    } else if (is(c, kKill)) {
      while (line.size) erase();
    } else if ((t.local & kExtended) && is(c, kWordErase)) {
      while (line.size && line.bytes[line.size - 1] == ' ') erase();
      while (line.size && line.bytes[line.size - 1] != ' ') erase();
    } else if (is(c, kEndOfFile)) {
      if (line.size) give_line();
      else out.push_back({Action::kEndOfInput, {}});
    } else {
      // The last place is for the end of the line.
      if (line.size + 1 >= sizeof line.bytes && c != '\n') continue;
      line.bytes[line.size++] = static_cast<char>(c);
      echo(c);
      if (c == '\n' || is(c, kEndOfLine) || is(c, kEndOfLine2)) give_line();
    }
  }
  return out;
}

}  // namespace idw::ikernel::line_discipline
