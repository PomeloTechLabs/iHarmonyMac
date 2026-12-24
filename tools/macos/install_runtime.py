#!/usr/bin/env python3
"""Install only the expected build products into a DevEco checkout."""
import argparse
from pathlib import Path
import shutil
import struct

from verify_preview import runtime_files
from vulkan_profiles import check_renderer


def install(build, root):
    main = root / 'harmony/entry/src/main'
    if not (main / 'cpp/ohos_entry.cpp').is_file() or not (root / 'kernel/mac_boot.h').is_file():
        raise ValueError(f'Expected an iHarmonyMac checkout at {root}')
    resources = main / 'resources/resfile'
    runtime = build / 'runtime'
    gpu = build / 'gpu-ohos'
    renderer = gpu / 'libreims_vgpu.so'
    restore = build / 'restore/libmine_restore.so'
    check_renderer(renderer.read_bytes())
    if b'MinePrepareDesktopIPSW\0' not in restore.read_bytes():
        raise ValueError('Missing desktop restore entry point')
    arm = (runtime / 'arm64e/reims-graphics.bundle/Contents/MacOS/reims-graphics').read_bytes()
    magic, cpu, sub, kind = struct.unpack_from('<4I', arm)
    if (magic, cpu, sub & 0xffffff, kind) != (0xfeedfacf, 0x100000c, 2, 8):
        raise ValueError('Expected a native ARM64e Metal bundle')
    if b'MineMetalHandlersV1\0' not in arm or b'/private/tmp/mine-metal-counts' in arm:
        raise ValueError('Expected the production Metal callback adapter')
    expected = runtime_files()
    extra = {f.relative_to(resources).as_posix() for f in resources.rglob('*') if f.is_file()} - expected
    if extra:
        raise ValueError(f'Unexpected files in resfile, inspect before packaging: {sorted(extra)}')
    pairs = [(runtime / name, resources / name) for name in sorted(expected)]
    pairs.append((restore, main.parents[1] / 'libs/arm64-v8a' / restore.name))
    headers = sorted((gpu / 'include').glob('*.h*'))
    if not {'reims_vgpu.h', 'reims_graphics_wire.h'} <= {p.name for p in headers}:
        raise ValueError('Missing GPU wire headers')
    for source in [renderer, *headers]:
        pairs.append((source, root / 'build/gpu-ohos' / source.relative_to(gpu)))
    for source, target in pairs:
        if not source.is_file() or source.is_symlink():
            raise ValueError(f'Missing or unsafe input {source}')
        if not target.resolve().is_relative_to(root) or target.is_symlink():
            raise ValueError(f'Unexpected target {target}')
    for source, target in pairs:
        if target.exists() and (source.samefile(target) or source.read_bytes() == target.read_bytes()):
            continue
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
    print(f'Installed {len(expected)} guest files, GPU, restore library and {len(headers)} headers')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    here = Path(__file__).resolve().parents[2]
    parser.add_argument('--build', type=Path, default=here / 'build', help='Linux build directory')
    parser.add_argument('--to', type=Path, default=here, help='Target DevEco checkout')
    args = parser.parse_args()
    install(args.build.resolve(), args.to.resolve())
