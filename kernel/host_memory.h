// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <sys/types.h>
#if defined(__OHOS__)
#include <sys/ucontext.h>
#endif

namespace idroid {

// Copies the accessible prefix between two addresses in this process. Returns
// -1 with errno if the first byte faults and leaves the inaccessible part alone.
ssize_t copy_local(void* out, const void* in, size_t size);
#if defined(__OHOS__)
bool recover_local_copy(mcontext_t& cpu);
#endif

}  // namespace idroid
