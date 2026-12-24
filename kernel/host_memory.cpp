// SPDX-License-Identifier: GPL-3.0-or-later
#include "host_memory.h"

#if defined(__OHOS__)
#include <cerrno>
#include <cstdint>
#else
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace idroid {

#if defined(__OHOS__)
extern "C" size_t idroid_copy_local_bytes(void*, const void*, size_t);
extern "C" const char idroid_copy_load64[], idroid_copy_store64[];
extern "C" const char idroid_copy_load[], idroid_copy_store[], idroid_copy_return[];

bool recover_local_copy(mcontext_t& cpu) {
  if (cpu.pc != reinterpret_cast<uintptr_t>(idroid_copy_load64) &&
      cpu.pc != reinterpret_cast<uintptr_t>(idroid_copy_store64) &&
      cpu.pc != reinterpret_cast<uintptr_t>(idroid_copy_load) &&
      cpu.pc != reinterpret_cast<uintptr_t>(idroid_copy_store))
    return false;
  cpu.pc = reinterpret_cast<uintptr_t>(idroid_copy_return);
  return true;
}
#endif

ssize_t copy_local(void* out, const void* in, size_t size) {
#if defined(__OHOS__)
  if (!size) return 0;
  const size_t copied = idroid_copy_local_bytes(out, in, size);
  if (copied) return static_cast<ssize_t>(copied);
  errno = EFAULT;
  return -1;
#else
  iovec local{out, size}, remote{const_cast<void*>(in), size};
  return process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
#endif
}

}  // namespace idroid
