/* SPDX-License-Identifier: 0BSD */

#pragma once

#include <cstddef>

#include <windows.h>

namespace Dynarmic::Backend::X64 {

// Windows may refuse memory for the moment, while it makes its page file larger.
inline bool CommitMemory(void* start, std::size_t size, DWORD protection) {
    if (VirtualAlloc(start, size, MEM_COMMIT, protection)) {
        return true;
    }
    const ULONGLONG began = GetTickCount64();
    while (GetLastError() == ERROR_COMMITMENT_LIMIT && GetTickCount64() - began < 10000) {
        Sleep(20);
        if (VirtualAlloc(start, size, MEM_COMMIT, protection)) {
            return true;
        }
    }
    return false;
}

}  // namespace Dynarmic::Backend::X64