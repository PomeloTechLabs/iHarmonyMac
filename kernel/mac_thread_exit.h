// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <setjmp.h>
#include <signal.h>

namespace idroid::mac_thread_exit {
// Lives on the original pthread stack for the duration of a guest worker.
// The OHOS pthread teardown disables and unmaps its own alternate stack.
// It cannot do that while running on iKernel's alternate signal stack.
struct ReturnPoint {
  sigjmp_buf target;
  stack_t previous{};

  bool restore() const {
    // The caller is back on its normal pthread stack. SS_ONSTACK is
    // read-only. An originally disabled stack has no meaningful bounds.
    stack_t saved = previous;
    saved.ss_flags &= ~SS_ONSTACK;
    if (saved.ss_flags & SS_DISABLE) {
      saved = {};
      saved.ss_flags = SS_DISABLE;
    }
    return sigaltstack(&saved, nullptr) == 0;
  }

  [[noreturn]] void resume() { siglongjmp(target, 1); }
};
}  // namespace idroid::mac_thread_exit
