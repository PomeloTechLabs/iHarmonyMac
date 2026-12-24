// SPDX-License-Identifier: GPL-3.0-or-later
// Shared by the C/ObjC guest modules and the C++ image loader.
// Keep the classifier independent of SDK structs and of the host CPU.
#pragma once
#include <stdint.h>
#define MINE_CPU_SUBTYPE_BITS 0x00ffffffu
enum MineMachABI { MineMachUnknown, MineMachArm64, MineMachArm64e };
#ifdef __cplusplus
#define MINE_ABI_INLINE static constexpr
#else
#define MINE_ABI_INLINE static inline
#endif
MINE_ABI_INLINE enum MineMachABI mine_arm64_abi(uint32_t subtype) {
    switch (subtype & MINE_CPU_SUBTYPE_BITS) {
    case 0: case 1: return MineMachArm64; // ARM64_ALL and ARM64_V8
    case 2: return MineMachArm64e;
    default: return MineMachUnknown;
    }
}
MINE_ABI_INLINE enum MineMachABI mine_macho_abi(uint32_t magic, uint32_t cpu,
                                              uint32_t subtype, uint32_t type) {
    if (magic != 0xfeedfacfu || cpu != 0x0100000cu ||
        (type != 2 && type != 6 && type != 8)) return MineMachUnknown;
    return mine_arm64_abi(subtype);
}
// One complete aligned instruction inside __TEXT,__text. Use subtraction
// for both endpoints so an oversized image cannot wrap the interval.
MINE_ABI_INLINE int mine_arm64_instruction(uint64_t pc, uint64_t first, uint64_t bytes) {
    return first && !(first & 3) && !(pc & 3) && bytes >= 4 && bytes <= UINT64_MAX - first &&
           pc >= first && pc - first <= bytes - 4;
}
#undef MINE_ABI_INLINE
