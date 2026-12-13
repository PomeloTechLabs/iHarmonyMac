#!/usr/bin/env python3
"""Stage unmodified 26B131 inputs for the isolated Pro S ARM64e ABI run."""
import argparse
import hashlib
from pathlib import Path
import re
import struct
import subprocess
import time

BASE = Path(__file__).resolve().parents[2] / "build/macos-container"
FILES = "data/storage/el2/base/haps/entry/files"
PKG = "com.pomelotech.iharmony.probe"
OVERLAY = FILES + "/macos-pac"
CACHE = FILES + "/macos-full-import/System/Volumes/Preboot/Cryptexes/OS/System/Library/dyld"
NAME = "dyld_shared_cache_arm64e"


def digest(path):
    with path.open("rb") as stream:
        return hashlib.file_digest(stream, "sha256").hexdigest()


def arm64e(data):
    magic, count = struct.unpack_from(">II", data)
    if magic != 0xcafebabe or count > 64:
        raise ValueError("expected universal dyld")
    for i in range(count):
        cpu, sub, start, size, _ = struct.unpack_from(">IIIII", data, 8 + i * 20)
        if cpu == 0x100000c and sub & 0xffffff == 2 and size >= 32 and start + size <= len(data):
            if struct.unpack_from("<4I", data, start) == (0xfeedfacf, cpu, sub, 7):
                return data[start:start + size]
    raise ValueError("missing arm64e dyld")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True)
    args = parser.parse_args()
    cmd = ["hdc", "-t", args.target]

    def shell(*words):
        return subprocess.check_output([*cmd, "shell", "-b", PKG, *words],
                                       text=True, timeout=100).strip()

    def matches(remote, sha):
        for delay in (0, .5, 2):
            if delay:
                time.sleep(delay)
            result = shell("sha256sum", remote)
            if [sha, remote] in [line.split() for line in result.splitlines()]:
                return True
        return False

    def send(path, expected):
        subprocess.run([*cmd, "file", "send", "-b", PKG, path.name, OVERLAY],
                       cwd=path.parent, check=True, timeout=150)
        if not matches(OVERLAY + "/" + path.name, expected):
            raise RuntimeError("transfer did not verify: " + path.name)

    original = BASE / "original/dyld-cache"
    files = sorted(p for p in original.glob(NAME + "*")
                   if re.fullmatch(NAME + r"(?:\.\d+(?:\.dyld[a-z]+)?)?", p.name))
    if len(files) != 82 or digest(files[0]) != "15e90b22e9d43a8dfaab3aeb52f66cf5a4fff4772c18ea998ea73ae346dfa7d8":
        raise ValueError("wrong cache set")
    shell("mkdir", "-p", OVERLAY)
    if not matches(CACHE + "/" + NAME, digest(files[0])):
        raise ValueError("wrong active cache")
    local = BASE / "native-dyld"
    local.mkdir(exist_ok=True)
    dyld = local / "dyld"
    dyld.write_bytes(arm64e((BASE / "original/usr/lib/dyld/dyld").read_bytes()))
    existing = set(shell("ls", "-a", OVERLAY).split())
    total = 0
    manifest = []
    for p in [dyld, *files]:
        sha = digest(p)
        use_base = (p != dyld and p.name not in existing and
                    digest(BASE / "macos-root/System/Library/dyld" / p.name) == sha and
                    matches(CACHE + "/" + p.name, sha))
        if not use_base and (p.name not in existing or not matches(OVERLAY + "/" + p.name, sha)):
            send(p, sha)
            total += p.stat().st_size
        manifest.append(f"{'base' if use_base else 'original'} {p.name} {p.stat().st_size} {sha}\n")
        print(f"verified {len(manifest)} of 83, transferred {total} bytes", flush=True)
    result = local / "inputs.txt"
    result.write_text("".join(manifest), encoding="ascii", newline="\n")
    send(result, digest(result))


if __name__ == "__main__":
    main()
