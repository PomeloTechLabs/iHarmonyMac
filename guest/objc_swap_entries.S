// SPDX-License-Identifier: GPL-3.0-or-later
// AAPCS64 method tail calls. Preserve x0-x8, all vector arguments, LR and
// stacked arguments. The destination is local to the same compilation ABI.
.text
.p2align 2
.macro method_entry name, number
.globl \name
\name:
    adrp x16, _mine_imp_table@PAGE
    add x16, x16, _mine_imp_table@PAGEOFF
    add x16, x16, #(8*\number)
    ldar x16, [x16]
#if defined(__arm64e__)
    braaz x16
#else
    br x16
#endif
.endm
#if defined(__arm64e__)
#define SLOT(i) method_entry _mine_native_entry_##i, i
#else
#define SLOT(i) method_entry _mine_plain_entry_##i, i
#endif
#include "swap_slots.inc"
