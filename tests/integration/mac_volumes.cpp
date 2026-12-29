// SPDX-License-Identifier: GPL-3.0-or-later
// Compile the actual mount table and file ID cache as a separate translation unit.
#include "guest_context.h"
#include "bsd_fs.cpp"

// Keep the production filesystem handlers in their original translation
// unit. The open fixture supplies the matching guest address space.
namespace idroid::trap {
Sys test_node(int n,const uint64_t* a) { return create_node(n,a); }
Sys test_fd_attributes(const uint64_t* a) { return change_fd_attributes(a); }
Sys test_creation_mask(int n,const uint64_t* a) { return creation_mask(n,a); }
}
