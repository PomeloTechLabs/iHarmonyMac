// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
// The Linux host tests dispatch directly, outside the ARM64 trap handler.
// Supply the register fields its headers expect on an x86-64 test host.
// Neither test enters the context switcher or executes guest instructions.
#include <signal.h>
#include <ucontext.h>
#if defined(__x86_64__)
struct ArmMContext { unsigned long fault, regs[31], sp, pc, pstate; };
struct ArmUContext { char pad[176]; ArmMContext uc_mcontext; };
#define mcontext_t ArmMContext
#define ucontext_t ArmUContext
#endif
