//go:build mine_restore_library

// SPDX-License-Identifier: GPL-3.0-or-later
// HarmonyOS loads the importer into an existing process. AArch64 TLSDESC
// works for late-loaded DSOs, unlike a fixed, initial-exec TP offset.
// Go's arm64 load_g/save_g may only clobber x0 and x27. The descriptor
// resolver preserves the other registers. Keep x1 and LR around the call.
.section .tbss,"awT",%nobits
.p2align 3
.local restore_g
.type restore_g,%tls_object
restore_g:
  .zero 8
.size restore_g,8

.text
.macro restore_tls name, op
.p2align 2
.global \name
.hidden \name
.type \name,%function
\name:
  .cfi_startproc
  hint #34
  stp x1, x30, [sp, #-16]!
  .cfi_def_cfa_offset 16
  .cfi_offset 30, -8
  adrp x0, :tlsdesc:restore_g
  ldr x1, [x0, :tlsdesc_lo12:restore_g]
  add x0, x0, :tlsdesc_lo12:restore_g
  .tlsdesccall restore_g
  blr x1
  ldp x1, x30, [sp], #16
  .cfi_def_cfa_offset 0
  .cfi_restore 30
  mrs x27, tpidr_el0
  \op x28, [x27, x0]
  ret
  .cfi_endproc
.size \name,.-\name
.endm
restore_tls mine_load_g, ldr
restore_tls mine_save_g, str
.section .note.GNU-stack,"",%progbits
