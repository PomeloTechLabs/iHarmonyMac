// SPDX-License-Identifier: GPL-3.0-or-later
// Preserve the original message and return convention, including x8, d0-d7
// and stack parameters. Only the selected plain import sees this entry.
// A static slot contains an entry point. Dynamically learned XPC selectors
// only publish the selector word, never a function pointer.
.text
.p2align 2
#ifdef MINE_NOTICE_CALL
.globl _mine_original_message
_mine_original_message:
    b _objc_msgSend
.globl _mine_original_retain
_mine_original_retain:
    b _objc_retain
.globl _mine_original_release
_mine_original_release:
    b _objc_release
#else
.globl _objc_msgSend
_objc_msgSend:
    lsr x9, x1, #4
    eor x9, x9, x1, lsr #12
    and x9, x9, #0xff
    adrp x16, _mine_sel_ht@PAGE
    add x16, x16, _mine_sel_ht@PAGEOFF
1:
    add x10, x16, x9, lsl #4
    ldp x11, x17, [x10]
    cbz x11, 2f
    cmp x11, x1
    b.eq 3f
    add x9, x9, #1
    and x9, x9, #0xff
    b 1b
2:
    b _mine_original_message
3:
    cbz x17, 4f
    br x17
4:
    // The receiver may be unrelated and share only the selector. Preserve
    // all argument registers until its protocol and the reply are verified.
    stp x29, x30, [sp, #-224]!
    mov x29, sp
    stp x0, x1, [sp, #16]
    stp x2, x3, [sp, #32]
    stp x4, x5, [sp, #48]
    stp x6, x7, [sp, #64]
    str x8, [sp, #80]
    stp q0, q1, [sp, #96]
    stp q2, q3, [sp, #128]
    stp q4, q5, [sp, #160]
    stp q6, q7, [sp, #192]
    bl _mine_xpc_try_reply
    cbnz w0, 5f
    ldp q6, q7, [sp, #192]
    ldp q4, q5, [sp, #160]
    ldp q2, q3, [sp, #128]
    ldp q0, q1, [sp, #96]
    ldr x8, [sp, #80]
    ldp x6, x7, [sp, #64]
    ldp x4, x5, [sp, #48]
    ldp x2, x3, [sp, #32]
    ldp x0, x1, [sp, #16]
    ldp x29, x30, [sp], #224
    b _mine_original_message
5:
    ldp x29, x30, [sp], #224
    ret
#endif
