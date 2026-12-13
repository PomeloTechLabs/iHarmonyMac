// SPDX-License-Identifier: GPL-3.0-or-later
// 26B131 mbsystemadministration, after a failed setup-user RAM disk attachment.
// The original failure path remains available if the directory cannot be opened.
.text
.global setup_directory
setup_directory:
    mov     w16, #25                     // geteuid
    brk     #0x4d54
    cbnz    w0, .Lfailure

    adr     x0, .Lpath
    mov     w1, #0700
    mov     w16, #136                    // mkdir
    brk     #0x4d54
    b.cc    .Lopen
    cmp     w0, #17                      // EEXIST
    b.ne    .Lfailure

.Lopen:
    adr     x0, .Lpath
    mov     w1, #0x100
    movk    w1, #0x110, lsl #16          // O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC
    mov     w2, #0
    mov     w16, #5                      // open
    brk     #0x4d54
    b.cs    .Lfailure
    mov     w28, w0

    mov     w1, #0700
    mov     w16, #124                    // fchmod
    brk     #0x4d54
    b.cs    .Lclose_failure
    mov     w0, w28
    mov     w1, #248                     // _mbsetupuser
    mov     w2, #248
    mov     w16, #123                    // fchown
    brk     #0x4d54
    b.cs    .Lclose_failure
    mov     w0, w28
    mov     w16, #6                      // close
    brk     #0x4d54
    b.cs    .Lfailure

    mov     x0, x22                      // original NSError slot
    mov     x1, #0
    bl      store_error
    b       return_from_attach_failure

.Lclose_failure:
    mov     w0, w28
    mov     w16, #6
    brk     #0x4d54
.Lfailure:
    b       return_from_attach_failure

.Lpath:
    .asciz "/private/var/setup"
