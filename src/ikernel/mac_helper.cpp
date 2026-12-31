// SPDX-License-Identifier: GPL-3.0-or-later

#include "ikernel/mac_helper.h"

#include <windows.h>

#include <filesystem>

#include "base/log.h"
#include "ikernel/file_info.h"
#include "ikernel/path.h"

namespace idw::ikernel::mac_helper {
namespace {

constexpr uint32_t kUser = 501, kStaff = 20;  // the Mac's user, darwin

// JavaScript for Automation: in macOS as it is. It looks twice a second.
constexpr char kScript[] = R"js(// Written by iBolo64 at every start.
// Keeps the text of the Mac's pasteboard and of the Windows clipboard the same, and gives the
// screen the shape of the PC's window and the chosen size of things.
ObjC.import('AppKit')
ObjC.bindFunction('CGMainDisplayID', ['unsigned int', []])
ObjC.bindFunction('CGDisplayPixelsWide', ['unsigned long', ['unsigned int']])
ObjC.bindFunction('CGDisplayPixelsHigh', ['unsigned long', ['unsigned int']])
ObjC.bindFunction('CGDisplayCopyAllDisplayModes', ['id', ['unsigned int', 'id']])
ObjC.bindFunction('CGDisplayCopyDisplayMode', ['id', ['unsigned int']])
for (const what of ['Width', 'Height', 'PixelWidth', 'PixelHeight'])
  ObjC.bindFunction('CGDisplayModeGet' + what, ['unsigned long', ['id']])
ObjC.bindFunction('CGDisplaySetDisplayMode', ['int', ['unsigned int', 'id', 'id']])

const folder = '/Library/iBolo64/Shared/'
const files = $.NSFileManager.defaultManager
const times = {}

// What is in a file of the folder, if it was written since the last look; otherwise null.
function news(name) {
  const about = files.attributesOfItemAtPathError(folder + name, null)
  const date = about.isNil() ? 0 : about.objectForKey($.NSFileModificationDate).timeIntervalSince1970
  if (date === times[name]) return null
  times[name] = date
  const all = $.NSString.stringWithContentsOfFileEncodingError(folder + name, $.NSUTF8StringEncoding, null)
  return all.isNil() ? null : all.js
}
function say(name, content) {
  $(content).writeToFileAtomicallyEncodingError(folder + name, true, $.NSUTF8StringEncoding, null)
}

// The screen's modes, asked for once: they stay as they are while the Mac runs.
let modes = null, all = null
function list(screen) {
  all = $.CGDisplayCopyAllDisplayModes(screen, $({ kCGDisplayResolution: true }))
  modes = []
  for (let i = 0; i < Number(all.count); i++) {
    const mode = all.objectAtIndex(i)
    modes.push({ mode, wide: $.CGDisplayModeGetPixelWidth(mode), high: $.CGDisplayModeGetPixelHeight(mode),
                 points: $.CGDisplayModeGetWidth(mode), tall: $.CGDisplayModeGetHeight(mode) })
  }
}

// The mode whose shape is the window's and whose width in points, which decides how large things
// are, is near the wanted one, weighed against how much its picture would be enlarged.
function fit(width, height, points) {
  const screen = $.CGMainDisplayID()
  if (!modes) list(screen)
  let full = modes[0]
  for (const mode of modes)
    if (mode.wide * mode.high > full.wide * full.high) full = mode
  let best = null, least = Infinity
  for (const mode of modes) {
    // macOS's windows need the points, and it draws no picture under 800 pixels high.
    if (mode.points < 1024 || mode.tall < 640 || mode.high < 800) continue
    // Up to 1.2 % off is the same shape: a thin edge, for the right size.
    const off = Math.abs(Math.log(mode.wide / mode.high * height / width))
    const enlarged = Math.max(1, Math.min(width, full.wide) / mode.wide)
    const cost = off * (off < 0.012 ? 1 : 1e4) + Math.abs(Math.log(mode.points / points)) +
                 0.5 * Math.log(enlarged) - (mode.wide > mode.points ? 0.001 : 0)
    if (cost < least) { best = mode; least = cost }
  }
  const now = $.CGDisplayCopyDisplayMode(screen)
  const wide = $.CGDisplayModeGetPixelWidth(now), high = $.CGDisplayModeGetPixelHeight(now)
  if (!best || (best.wide === wide && best.high === high && best.points === $.CGDisplayModeGetWidth(now))) return
  // Growing to a size in between, macOS may go on drawing at the old width or height. By way of
  // the largest it does not.
  if ((best.wide > wide || best.high > high) && best !== full) {
    $.CGDisplaySetDisplayMode(screen, full.mode, null)
    delay(1)
  }
  $.CGDisplaySetDisplayMode(screen, best.mode, null)  // for as long as this script runs
}

function run() {
  const board = $.NSPasteboard.generalPasteboard
  let known = '', count = board.changeCount
  let wide = 0, high = 0, size = '', turns = 0
  while (true) {
    // Text from Windows: an identity on the first line, then the text.
    const content = news('text') || ''
    const end = content.indexOf('\n')
    if (end > 0 && content.slice(0, end) !== known) {
      known = content.slice(0, end)
      board.clearContents
      board.setStringForType($(content.slice(end + 1)), $.NSPasteboardTypeString)
      count = board.changeCount
    }
    // Text to Windows. Not what password managers mark as nobody else's to keep.
    if (board.changeCount !== count) {
      count = board.changeCount
      const types = ObjC.deepUnwrap(board.types) || []
      const text = board.stringForType($.NSPasteboardTypeString)
      if (types.indexOf('org.nspasteboard.ConcealedType') < 0 && !text.isNil()) {
        known = 'mac-' + Date.now()
        say('text', known + '\n' + text.js)
      }
    }
    // The window, or how large things are to be, is another: "WIDTHxHEIGHT POINTS".
    const window = news('window')
    if (window) {
      const [width, height, points] = window.split(/[x ]/).map(Number)
      if (width > 0 && height > 0 && points > 0) fit(width, height, points)
    }
    // The size of the screen's picture, said again now and then: the PC forgets it otherwise.
    const screen = $.CGMainDisplayID()
    const w = $.CGDisplayPixelsWide(screen), h = $.CGDisplayPixelsHigh(screen)
    if (w !== wide || h !== high || turns % 10 === 0) {
      wide = w
      high = h
      const mode = $.CGDisplayCopyDisplayMode(screen)
      size = $.CGDisplayModeGetPixelWidth(mode) + 'x' + $.CGDisplayModeGetPixelHeight(mode)
      say('screen', size)
    }
    turns++
    delay(0.5)
    $.NSRunLoop.currentRunLoop.runUntilDate($.NSDate.date)  // to hear of changes of the screen
  }
}
)js";

// Started in the session with the screen, which has the pasteboard.
constexpr char kAgent[] = R"xml(<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0"><dict>
<key>Label</key><string>com.ibolo64.helper</string>
<key>ProgramArguments</key><array>
<string>/usr/bin/osascript</string><string>-l</string><string>JavaScript</string><string>/Library/iBolo64/helper.js</string>
</array>
<key>LimitLoadToSessionType</key><string>Aqua</string>
<key>RunAtLoad</key><true/>
<key>KeepAlive</key><true/>
</dict></plist>
)xml";

// Written over, not replaced: its owner and mode stay.
bool put(const std::wstring& path, const std::string& data) {
  const HANDLE file = CreateFileW(path.c_str(), GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_ALWAYS, 0, nullptr);
  if (file == INVALID_HANDLE_VALUE) return false;
  DWORD done = 0;
  const bool ok = WriteFile(file, data.data(), static_cast<DWORD>(data.size()), &done, nullptr) && SetEndOfFile(file);
  CloseHandle(file);
  return ok;
}

}  // namespace

void install(const std::wstring& root) {
  const std::wstring library = root + L"\\Library", own = library + L"\\iBolo64", shared = root + kHostFolder;
  std::error_code error;
  std::filesystem::create_directories(shared, error);
  std::filesystem::create_directories(library + L"\\LaunchAgents", error);
  // What was said in an earlier session is no news.
  for (const wchar_t* name : {L"\\text", L"\\window", L"\\screen"}) DeleteFileW((shared + name).c_str());
  // The user's alone: what is copied may be private.
  if (!put(own + L"\\helper.js", kScript) || !put(library + L"\\LaunchAgents\\com.ibolo64.helper.plist", kAgent) ||
      set_ownership(path::Resolved{shared, kFolder}, {.uid = kUser, .gid = kStaff, .mode = 0700, .flags = {}}))
    logf("ikernel: iBolo64's helper in the Mac cannot be set up (error %lu)", GetLastError());
}

}  // namespace idw::ikernel::mac_helper
