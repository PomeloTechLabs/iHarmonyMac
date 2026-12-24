"""Supply a build-local Go arm64 TLS backend without changing the Go SDK."""
import json
from pathlib import Path
import sys

runtime = Path(sys.argv[1]) / 'src/runtime'
out = Path(sys.argv[2])
asm = '#include "textflag.h"\n'
go = 'package cgo\n\nimport _ "unsafe"\n'
for symbol in ('load_g', 'save_g'):
    asm += f"""
TEXT runtime·{symbol}(SB),NOSPLIT|NOFRAME,$0
    MOVD _mine_{symbol}(SB), R0
    JMP (R0)
"""
    go += f"""
//go:cgo_import_static mine_{symbol}
//go:linkname mine_{symbol} mine_{symbol}
//go:linkname _mine_{symbol} _mine_{symbol}
var mine_{symbol} byte
var _mine_{symbol} = &mine_{symbol}
"""
(out / 'tls_arm64.s').write_text(asm, encoding='utf8')
(out / 'mine_tls.go').write_text(go, encoding='utf8')
# musl calls ELF constructors as void(void). Linux Go's c-shared entry
# normally assumes the glibc argc/argv/envp/auxv block is in x0/x1. Supply
# a private, terminated argument block and let Go read auxv from /proc.
start = (runtime / 'rt0_linux_arm64.s').read_text(encoding='utf8')
entry = 'JMP\t_rt0_arm64_lib(SB)'
if start.count(entry) != 1:
    raise ValueError('Check the Go arm64 shared-library entry for this SDK')
start = start.replace(entry, '''MOVD $1, R0
    MOVD $restoreArgs<>(SB), R1
    JMP _rt0_arm64_lib(SB)

DATA restoreName<>+0(SB)/8, $"restore"
GLOBL restoreName<>(SB), RODATA, $8
DATA restoreDNS<>+0(SB)/24, $"GODEBUG=netdns=cgo"
GLOBL restoreDNS<>(SB), RODATA, $24
DATA restoreArgs<>+0(SB)/8, $restoreName<>(SB)
DATA restoreArgs<>+16(SB)/8, $restoreDNS<>(SB)
GLOBL restoreArgs<>(SB), NOPTR, $48''')
(out / 'rt0_linux_arm64.s').write_text(start, encoding='utf8')
(out / 'overlay.json').write_text(json.dumps({'Replace': {
    str(runtime / 'tls_arm64.s'): str(out / 'tls_arm64.s'),
    str(runtime / 'rt0_linux_arm64.s'): str(out / 'rt0_linux_arm64.s'),
    str(runtime / 'cgo/mine_tls.go'): str(out / 'mine_tls.go'),
}}), encoding='utf8')
