#!/usr/bin/env python3
"""Read-only Pro S check before a macOS Finder boot. No account database reads."""
import argparse
from dataclasses import dataclass
import hashlib
import json
from pathlib import Path
import plistlib
import re
import shlex
import struct
import subprocess

from pack_full_volume import NATIVE_SYSTEM_TOOLS, BT_AUDIO_HAL, PREBOOT
from prepare_boot import DATA_VOLUME, METAL_BUNDLE
from prepare_finder_account import DATABASE, UID, USER, login_name

BASE = "data/storage/el2/base/haps/entry/files"
ROOT = f"{BASE}/macos-full-import"
TEST = f"{BASE}/macos-test-profile"
PREVIEW = f"{BASE}/macos-preview-profile"
LAB = f"{BASE}/macos-lab-profile"
QA = f"{BASE}/macos-qa-profile"
PKG = "com.pomelotech.iharmony.probe"
NATIVE_GPU = f"data/storage/el1/bundle/entry/resources/resfile/arm64e/{Path(METAL_BUNDLE).name}"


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


@dataclass(frozen=True)
class FinderData:
    profile: str
    path: str
    active: bool
    inode: int
    setup_inode: int


def finder_data(shell):
    """Mirror finder_profile_dir and validate the selected pair before reading preferences."""
    profiles = {"qa": QA, "lab": LAB, "preview": PREVIEW, "test": TEST}
    selection = shell(" || ".join(
        f"{{ test -f {path}/.selected && test ! -L {path}/.selected && echo {key}; }}"
        for key, path in profiles.items() if key != "test") + " || echo test")
    if selection not in profiles:
        raise ValueError("cannot determine selected Finder profile")
    profile = profiles[selection]
    paths = [f"{folder}/{DATA_VOLUME}" for folder in (ROOT, profile)]
    ids = [int(shell(f"stat -c %i {path}")) for path in paths]
    active = select_data(shell(f"cat {profile}/volume-inodes"), *ids)
    index = 0 if active else 1
    return FinderData(profile, paths[index], active, ids[index], ids[1-index])


def verify(target, expected, login_user=None):
    name = USER if login_user is None else login_name(login_user)
    if set(expected) != NATIVE_SYSTEM_TOOLS or not all(
            re.fullmatch("[0-9a-f]{64}", sha) for sha in expected.values()):
        raise ValueError("regenerate the restore manifest with the current packer")
    hdc = ["hdc", "-t", target]

    def shell(cmd):
        return subprocess.check_output([*hdc, "shell", "-b", PKG, cmd], timeout=25,
                                       encoding="utf-8", errors="replace").strip()

    def exists(path, test="-f"):
        if test == "-x":
            # Harmony mounts application data noexec. iKernel maps the image
            # itself. Check its stored permissions, not host access(X_OK).
            mode = shell("stat -c %a " + shlex.quote(path))
            return bool(re.fullmatch("[0-7]{3,4}", mode) and int(mode, 8) & 0o100)
        return shell(f"test {test} {shlex.quote(path)} && echo yes") == "yes"

    volume = finder_data(shell)
    finder = volume.path
    print(volume.profile, "active" if volume.active else "inactive", "inode", volume.inode)
    errors = []
    for path, kind in [
        (f"{finder}/private/var/db/.AppleSetupDone", "-f"),
        (f"{finder}/{DATABASE.as_posix()}/users/{name}.plist", "-f"),
        (f"{finder}/Users/{USER}/.skipbuddy", "-f"),
        (f"{finder}/Users/{USER}/Library/Preferences/com.apple.SetupAssistant.plist", "-f"),
        # Data provides the discovery directory. The native desktop loads
        # its read-only driver from entry's resfile, even for older Data volumes.
        (f"{finder}/{METAL_BUNDLE}", "-d"),
        (f"{NATIVE_GPU}/Contents/Info.plist", "-s"),
        (f"{NATIVE_GPU}/Contents/MacOS/reims-graphics", "-s"),
        (f"{NATIVE_GPU}/Contents/Resources/wire-version-3", "-f"),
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
        if name != USER and exists(f"{finder}/{DATABASE.as_posix()}/users/{USER}.plist"):
            errors.append("old test record is still present")
        if login.get("autoLoginUser") != name or login.get("autoLoginUserUID") != UID:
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
    if volume != finder_data(shell):
        errors.append("Data moved during check")
    for message in errors:
        print("FAIL", message)
    return int(bool(errors))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--manifest", type=Path, required=True)
    parser.add_argument("--login-user", type=login_name, help="expect the named Finder test login")
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--restore", type=Path, help="generate manifest from restore root")
    source.add_argument("--target", help="verify the installed profile on this HDC target")
    args = parser.parse_args()
    if args.restore:
        hashes = {name: restore_hash(args.restore / "System" / name)
                  for name in sorted(NATIVE_SYSTEM_TOOLS)}
        args.manifest.write_text(json.dumps(hashes, indent=2) + "\n", encoding="utf-8")
        return 0
    return verify(args.target, json.loads(args.manifest.read_text(encoding="utf-8")), args.login_user)


if __name__ == "__main__":
    raise SystemExit(main())
