// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <sys/ucontext.h>

namespace idroid::isa_compat {

void init();
void use_rewritten_pauth();
void use_native_pauth();
bool uses_native_pauth();
bool uses_rewritten_pauth();
bool emulate(ucontext_t* uc);

}  // namespace idroid::isa_compat
