// SPDX-License-Identifier: GPL-3.0-or-later
//
// Requests for memory that Windows may refuse for the moment: it makes its page file larger only
// when it is needed, and programs out of sight end meanwhile (see xnu/jetsam.cpp).

#pragma once

#include <windows.h>

#include <new>

namespace idw {

// Calls request(), which tells whether it got what it wanted, again until it did. Only a refusal
// for want of promises is worth waiting for.
template <typename F>
bool when_promised(F request) {
  constexpr DWORD kStepMs = 20, kMostMs = 10000;
  if (request()) return true;
  for (const ULONGLONG began = GetTickCount64();;) {
    const DWORD error = GetLastError();
    if (error != ERROR_COMMITMENT_LIMIT || GetTickCount64() - began >= kMostMs) {
      SetLastError(error);
      return false;
    }
    Sleep(kStepMs);
    if (request()) return true;
  }
}

// The same for what the program itself allocates with new.
inline void wait_in_new() {
  std::set_new_handler([] {
    constexpr DWORD kStepMs = 20, kMostMs = 10000;
    thread_local ULONGLONG began = 0, last = 0;
    const ULONGLONG now = GetTickCount64();
    if (now - last > 1000) began = now;  // another shortage than the last
    last = now;
    if (now - began >= kMostMs) throw std::bad_alloc();
    Sleep(kStepMs);
  });
}

}  // namespace idw