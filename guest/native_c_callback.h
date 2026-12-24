// SPDX-License-Identifier: GPL-3.0-or-later
// The SDK owns C callback lifetimes. Convert only call targets from a
// validated plain image, at the point of registration, using the declared
// SDK field type. Native clients keep their original registration path.
#pragma once
#if !defined(__arm64e__)
#error This header belongs to the native SDK registrar
#endif
#include "guest_image.h"
#include <ptrauth.h>

#define MINE_REGISTER_C_CALLBACK(field, address, failure) do {                 \
    const uintptr_t mine_target_ = (address);                                \
    if (!mine_target_) {                                                     \
        (field) = NULL;                                                      \
    } else {                                                                 \
        if (!mine_plain_callback((const void *)mine_target_, NULL)) { failure; } \
        (field) = ptrauth_sign_unauthenticated((__typeof__(field))mine_target_, \
                                                ptrauth_key_function_pointer, 0); \
    }                                                                        \
} while (0)
