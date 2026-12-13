#!/usr/bin/env python3
"""Read-only Pro S check before a macOS Finder boot. No account database reads."""
import argparse
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shlex
import struct
import subprocess

from pack_full_volume import NATIVE_SYSTEM_TOOLS, BT_AUDIO_HAL, PREBOOT
from prepare_boot import DATA_VOLUME, METAL_PLUGIN
from prepare_finder_account import DATABASE, UID, USER

BASE = "data/storage/el2/base/haps/entry/files"
ROOT = f"{BASE}/macos-full-import"
TEST = f"{BASE}/macos-test-profile"
PKG = "com.pomelotech.iharmony.probe"


def restore_hash(path):
    """Compare the actual arm64e slice, not the enclosing universal binary."""
    data = path.read_bytes()
    if data[:4] == bytes.fromhex("cafebabe"):
        count = int.from_bytes(data[4:8], "big")
        if count > 64 or len(data) < 8 + 20 * count:
            raise ValueError(f"invalid FAT table in {path}")
        for cpu, sub, offset, size, _ in struct.iter_unpack(">IIIII", data[8:8+20*count]):
            if cpu == 0x100000c and sub & 0xffffff == 2 and offset + size <= len(data):
                data = data[offset:offset+size]
                break
    if len(data) < 32 or data[:8] != bytes.fromhex("cffaedfe0c000001"):
        raise ValueError(f"missing ARM64 slice in {path}")
    return hashlib.sha256(data).hexdigest()


def select_data(record, active, inactive):
    ids = [int(n) for n in record.split()]
    if len(ids) != 2 or min(ids) <= 0 or ids[0] == ids[1] or set(ids) != {active, inactive}:
        raise ValueError("Data pair differs from volume-inodes")
    return active == ids[1]


def verify(target, expected):
    if set(expected) != NATIVE_SYSTEM_TOOLS or not all(
            re.fullmatch("[0-9a-f]{64}", sha) for sha in expected.values()):
        raise ValueError("regenerate the restore manifest with the current packer")
    hdc = ["hdc", "-t", target]

    def shell(cmd):
        return subprocess.check_output([*hdc, "shell", "-b", PKG, cmd], timeout=25,
                                       encoding="utf-8", errors="replace").strip()

    def inode(path):
        return int(shell("stat -c %i " + shlex.quote(path)))

    def exists(path, test="-f"):
        if test == "-x":
            # Harmony mounts application data noexec. iKernel maps the image
            # itself. Check its stored permissions, not host access(X_OK).
            mode = shell("stat -c %a " + shlex.quote(path))
            return bool(re.fullmatch("[0-7]{3,4}", mode) and int(mode, 8) & 0o100)
        return shell(f"test {test} {shlex.quote(path)} && echo yes") == "yes"

    active, inactive = [f"{prefix}/{DATA_VOLUME}" for prefix in (ROOT, TEST)]
    pair = (inode(active), inode(inactive))
    is_active = select_data(shell(f"cat {TEST}/volume-inodes"), *pair)
    finder = active if is_active else inactive
    print("Finder Data", "active" if is_active else "inactive", "inode", pair[0 if is_active else 1])
    errors = []
    for path, kind in [
        (f"{finder}/private/var/db/.AppleSetupDone", "-f"),
        (f"{finder}/{DATABASE.as_posix()}/users/{USER}.plist", "-f"),
        (f"{finder}/Users/{USER}/.skipbuddy", "-f"),
        (f"{finder}/Users/{USER}/Library/Preferences/com.apple.SetupAssistant.plist", "-f"),
        (f"{finder}/{METAL_PLUGIN}", "-s"),
        (f"{ROOT}/{PREBOOT}/OS/System/Library/dyld/dyld_shared_cache_arm64e", "-s"),
        (f"{ROOT}/sbin/launchd", "-x"),
    ]:
        if not exists(path, kind):
            errors.append(f"missing or unsuitable {path}")

    # Login preferences only. Never copy a user record or the login credentials.
    prefs = f"{finder}/Library/Preferences/com.apple.loginwindow.plist"
    dest = Path(__file__).resolve().parents[2] / "build/macos-container/check-login-preferences.plist"
    dest.parent.mkdir(parents=True, exist_ok=True)
    with dest.open("xb"):
        pass
    try:
        subprocess.run([*hdc, "file", "recv", "-b", PKG, prefs, str(dest)],
                       stdout=subprocess.DEVNULL, check=True, timeout=15)
        login = plistlib.loads(dest.read_bytes())
        if login.get("autoLoginUser") != USER or login.get("autoLoginUserUID") != UID:
            errors.append("test login preferences differ from the requested UID")
    finally:
        dest.unlink(missing_ok=True)

    absent = exists(f"{BASE}/macos-no-wireless-hardware")
    print("Guest wireless hardware", "absent" if absent else "configured")
    for item in (BT_AUDIO_HAL, "System/Library/LaunchDaemons/com.apple.airportd.plist"):
        present = exists(f"{ROOT}/{item}", "-e")
        saved = exists(f"{BASE}/macos-session/{item.split('/')[-1]}", "-e")
        if (absent and present) or (not absent and (saved or not present)):
            errors.append(f"wireless profile pending or inconsistent for {item}")
    matches = 0
    for name, sha in sorted(expected.items()):
        file = shlex.quote(f"{ROOT}/{name}")
        result = shell(f"sha256sum {file}").split()
        if result and result[0] == sha and exists(f"{ROOT}/{name}", "-x"):
            matches += 1
        else:
            errors.append(f"restore slice mismatch or non-executable {name}")
    print(f"Restore tools matched {matches}/{len(expected)}")
    if pair != (inode(active), inode(inactive)):
        errors.append("Data moved during check")
    for message in errors:
        print("FAIL", message)
    return int(bool(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--restore", type=Path, help="generate manifest from restore root")
    source.add_argument("--target", help="verify the installed profile on this HDC target")
    args = parser.parse_args()
    if args.restore:
        hashes = {name: restore_hash(args.restore / "System" / name)
                  for name in sorted(NATIVE_SYSTEM_TOOLS)}
        args.manifest.write_text(json.dumps(hashes, indent=2) + "\n", encoding="utf-8")
        return 0
    return verify(args.target, json.loads(args.manifest.read_text(encoding="utf-8")))


if __name__ == "__main__":
    raise SystemExit(main())
