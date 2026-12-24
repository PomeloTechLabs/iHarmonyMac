// SPDX-License-Identifier: GPL-3.0-or-later
// Public dyld metadata for the guest adapters. Do not modify the target
// or try a different ABI if the image or instruction cannot be identified.
#pragma once
#include <dlfcn.h>
#include <mach-o/getsect.h>
#include "../kernel/mac_macho_abi.h"

static inline const struct mach_header_64 *mine_plain_image(const void *address, const void *expected) {
    if (!address || ((uintptr_t)address >> 48)) return NULL;
    Dl_info info;
    if (!dladdr(address, &info) || !info.dli_fbase ||
        (expected && info.dli_fbase != expected)) return NULL;
    const struct mach_header_64 *h = (const struct mach_header_64 *)info.dli_fbase;
    return mine_macho_abi(h->magic, h->cputype, h->cpusubtype, h->filetype) == MineMachArm64 ? h : NULL;
}

static inline int mine_plain_callback(const void *address, const void *expected) {
    if ((uintptr_t)address & 3) return 0;
    const struct mach_header_64 *h = mine_plain_image(address, expected);
    if (!h) return 0;
    unsigned long bytes = 0;
    uintptr_t first = (uintptr_t)getsectiondata(h, "__TEXT", "__text", &bytes);
    return mine_arm64_instruction((uintptr_t)address, first, bytes);
}
