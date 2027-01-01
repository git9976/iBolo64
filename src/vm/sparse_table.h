// SPDX-License-Identifier: GPL-3.0-or-later
//
// Large zero-filled tables of a process. Windows promises only the parts that were touched: with
// some 180 processes the rest would add up to gigabytes.

#pragma once

#include <cstddef>

namespace idw::sparse_table {

void* create(size_t size);            // nullptr: no address space
bool clear(void* table, size_t size);  // zero again, and promised no more

}  // namespace idw::sparse_table