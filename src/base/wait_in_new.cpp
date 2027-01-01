// SPDX-License-Identifier: GPL-3.0-or-later
//
// For a library with an operator new of its own: it waits for memory from the moment it is loaded.

#include "base/promised.h"

namespace {

[[maybe_unused]] const bool g_waits = (idw::wait_in_new(), true);

}  // namespace
