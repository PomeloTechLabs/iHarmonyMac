#!/usr/bin/env python3
"""Build a separate, read-only ARM64 image set for an imported System volume."""
import argparse
import hashlib
import io
from pathlib import Path, PurePosixPath
import tarfile

from pack_full_volume import ARM64, PREBOOT, added_file, prepare_executable


def source_path(restore, name):
    path = PurePosixPath(name)
    if (path.is_absolute() or not path.parts or ".." in path.parts
            or str(path) != name or any(c in name for c in "\t\n\r\0")):
        raise ValueError(f"invalid imported path {name!r}")
    if name == "sbin/mount_bindfs" or name.startswith("System/Volumes/Data/"):
        return None  # Local mount helper and mutable data are outside this layer.
    for suffix, directory in (("OS", "Cryptex"), ("App", "AppCryptex")):
        prefix = f"{PREBOOT}/{suffix}/"
        if name.startswith(prefix):
            return restore / directory / name[len(prefix):]
    return restore / "System" / name


def pack(restore, names, fwprep, output, scratch):
    entries = []
    checksums = []
    total = 0
    temporary = scratch / "native-image-slice"
    temporary.unlink(missing_ok=True)
    with tarfile.open(output, "w:gz", compresslevel=1) as archive:
        for name in sorted(set(names)):
            original = source_path(restore, name)
            if original is None:
                continue
            volume = restore / original.relative_to(restore).parts[0]
            if original.is_symlink() or not original.resolve().is_relative_to(volume.resolve()):
                raise ValueError(f"unexpected link {name}")
            with original.open("rb") as stream:
                header = stream.read(8)
            if (header[:4] not in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf")
                    and header != b"\xcf\xfa\xed\xfe" + ARM64):
                continue
            try:
                prepare_executable(fwprep, original, temporary, keep_original=True)
                data = temporary.read_bytes()
            except RuntimeError as error:
                if "cannot prepare encrypted code" in str(error) or "has no ARM64 slice" in str(error):
                    print(f"original import preserved: {name}", flush=True)
                    continue
                raise
            finally:
                temporary.unlink(missing_ok=True)
            item = tarfile.TarInfo(f"image{len(entries)}")
            item.size = len(data)
            item.mode = 0o555
            archive.addfile(item, io.BytesIO(data))
            total += item.size
            entries.append(f"{item.size}\t/{name}\n")
            checksums.append(f"{hashlib.sha256(data).hexdigest()}  {item.name}\n")
            if len(entries) % 500 == 0:
                print(len(entries), total, flush=True)
        manifest = (f"{len(entries)}\n" + "".join(entries)).encode()
        added_file(archive, "images.txt", manifest)
        checksums.append(f"{hashlib.sha256(manifest).hexdigest()}  images.txt\n")
        added_file(archive, "checksums", "".join(checksums).encode())
    print(f"{len(entries)} original slices, {total} bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("restore", "executables", "fwprep", "output", "scratch"):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    pack(args.restore, args.executables.read_text().splitlines(), args.fwprep,
         args.output, args.scratch)
