#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Generate the 26B131 on-demand plan. Only paths, hashes and edit ranges leave the build host.

Use the original system restore and tiann/iDroid b9e3324f or e3aeb396.
The runtime needs neither the checkout nor Python. It verifies both sides of each edit.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
from hashlib import sha256
from pathlib import Path, PurePosixPath
import plistlib
import re
import struct
from xml.parsers import expat

from audit_builtin_services import Firmware, visibility

CACHE = "/System/Library/xpc/launchd.plist"
CACHE_HASH = "4b1277b303b8dcdc47980a8071f244e1b2d67fbca672ca8cb7fa834167de52ef"
# mac-18 restores the already passive replayd. Neither the 124 edits
# nor the optional update job change. Keep older checkouts reproducible.
IDROID_HASHES = {
    "b469c0ca42bea7b5410f90f2c7cb68372cc0dcc0c513b00bd19932907a454967": "e3aeb396",
    "c2a2c1cfffe0f8e25b34810314a0c94cdb996a9209a63962db62a8deceb7a93e": "b9e3324f",
}
# Preserve HSM's identity, security, storage and network bootstrap. Those
# components have different owners/dependencies from the Android runtime.
PRESERVE = frozenset("""
accountsd akd appleaccounttransparencyd appleidsetupd cdpd identityservicesd
idsfoundation.IDSRemoteURLConnectionAgent mobileactivationd filevaultd tccd.system
ctkbind secd security.cloudkeychainproxy3 securityuploadd security.syspolicy
ValidUpdater applekeystored protectedcloudstorage.protectedcloudkeysyncing
lockdownmoded online-auth-agent.xpc fseventsd storagekitd storage.spinandd
nehelper nesessionmanager networkserviceproxy xpc.smd
""".split())
SETTINGS = {"com.apple.assistantd", "com.apple.intelligenceplatformd", "com.apple.contextstored"}
UPDATE = "/System/Library/LaunchDaemons/com.apple.softwareupdated.plist"
UPDATE_PORTS = {"com.apple.softwareupdated", "com.apple.softwareupdated.OSUpdate",
                "com.apple.sumaccontroller"}


def upstream(source):
    data = source.read_bytes().replace(b"\r\n", b"\n")
    if sha256(data).hexdigest() not in IDROID_HASHES:
        raise ValueError("review tools/fwprep/macos.go before updating the pinned iDroid policy")

    def names(key):
        table = data.decode().split("var mac" + key + " = map[string]bool{", 1)[1].split("\n}", 1)[0]
        return set(re.findall(r'^\s*"([^"]+)":\s+true,', table, re.M))

    # Both pruneMacLaunchd and pruneMacLaunchDir must retain the job
    # without automatic triggers. The directory path checks both lists.
    return {domain: names("Core" + domain) | names("DisabledAgents") | names("DisabledDaemons")
            for domain in ("Agents", "Daemons")}


def eligible(path, job, excluded):
    name = PurePosixPath(path)
    label = job.get("Label", "")
    if (name.parent.as_posix() not in ("/System/Library/LaunchAgents", "/System/Library/LaunchDaemons")
            or not re.fullmatch(r"com\.apple\.[A-Za-z0-9_.-]+\.plist", name.name)
            or not label.startswith("com.apple.") or label.startswith(("com.apple.XProtect", "com.apple.Xprotect"))
            or label in SETTINGS or job.get("Disabled") or not job.get("MachServices")
            or not job.get("LaunchEvents")):
        return False
    if any(job.get(k) for k in ("RunAtLoad", "KeepAlive", "StartInterval", "StartCalendarInterval")):
        return False
    omit = excluded[name.parent.name.removeprefix("Launch")]
    return all(key not in omit and key.removeprefix("com.apple.") not in PRESERVE
               for key in (name.stem, label))


def binary_edit(data, keys, root=None):
    """Locate a top-level key or a cache entry via the serialized object references."""
    off_size, width, count, ref, table = struct.unpack(">6xBBQQQ", data[-32:])

    def integer(pos, n):
        return int.from_bytes(data[pos:pos+n], "big")

    doc = plistlib.loads(data) if root is None else root
    for key in keys:
        if ref >= count:
            raise ValueError("invalid plist reference")
        at = integer(table + ref * off_size, off_size)
        n = len(doc)
        if data[at] != 0xd0 + min(n, 15):
            raise ValueError("unexpected dictionary")
        start = at + 1
        if n >= 15:
            size = 1 << (data[start] & 15)
            if data[start] >> 4 != 1 or integer(start+1, size) != n:
                raise ValueError("unexpected extended count")
            start += size + 1
        slot = list(doc).index(key)
        if key == "LaunchEvents":
            if n >= 15 or width not in (1, 2, 4):
                raise ValueError("unsupported job dictionary")
            return at, slot, n, width
        ref = integer(start + (n + slot) * width, width)
        doc = doc[key]
    raise ValueError("missing edit")


def xml_edit(data):
    parser = expat.ParserCreate()
    positions = []
    depth = 0

    def start(tag, attrs):
        nonlocal depth
        if depth == 2:
            positions.append(parser.CurrentByteIndex)
        depth += 1

    def end(tag):
        nonlocal depth
        depth -= 1
        if depth == 1:
            positions.append(parser.CurrentByteIndex)

    parser.StartElementHandler, parser.EndElementHandler = start, end
    parser.Parse(data, True)
    i = list(plistlib.loads(data)).index("LaunchEvents") * 2
    first, last = positions[i], positions[i+2]
    if not data[first:last].startswith(b"<key>LaunchEvents</key>"):
        raise ValueError("unexpected XML key")
    return first, last, 0, 0


def apply_edit(data, edit):
    at, slot, count, width = edit
    if not width:
        data[at:slot] = b" " * (slot - at)
        return
    refs = [data[at+1+i*width:at+1+(i+1)*width] for i in range(count*2)]
    data[at] -= 1
    data[at+1:at+1+2*count*width] = b"".join(v for i, v in enumerate(refs)
                                               if i not in (slot, count+slot)) + bytes(2*width)


def generate(firmware, source, *, update_trial=False):
    excluded = upstream(source)
    raw = firmware.regular_bytes(CACHE, 3 << 20)
    if sha256(raw).hexdigest() != CACHE_HASH:
        raise ValueError("expected the unmodified 26B131 cache")
    cache = bytearray(raw)
    doc = plistlib.loads(raw)
    jobs = doc["LaunchDaemons"]
    candidates = sorted(path for path, job in jobs.items() if eligible(path, job, excluded))
    masks = visibility([(PurePosixPath(p).parent.name, PurePosixPath(p).name)
                        for p in candidates], True)
    paths = [p for p, mask in zip(candidates, masks) if all(v for k,v in mask.items() if k.startswith("local"))]
    if update_trial:
        # Project the extra job last so that a failed trial cannot change the
        # verified baseline. Never infer eligibility from an executable name.
        if (UPDATE not in candidates or UPDATE in paths or jobs[UPDATE]["Label"] != "com.apple.softwareupdated"
                or set(jobs[UPDATE]["MachServices"]) != UPDATE_PORTS):
            raise ValueError("unexpected update service or base policy")
        paths.append(UPDATE)

    def read(path):
        job = jobs[path]
        program = job.get("Program") or (job.get("ProgramArguments") or [None])[0]
        if firmware.program(program)["file"] != "executable":
            return None
        data = firmware.regular_bytes(path, 64 << 10)
        if not data or b"<plist version=1.0>" in data or b"<?xml version=1.0" in data:
            return None
        if plistlib.loads(data) != job:
            return None
        return data

    rows = []
    for path, job in jobs.items():
        if job.get("Label") in SETTINGS:
            apply_edit(cache, binary_edit(raw, ("LaunchDaemons", path, "LaunchEvents"), doc))
            del job["LaunchEvents"]
    if sha256(cache).hexdigest() != "b602ae454cd30d1bfe7a93cd80a8ac670fe3a9302e1cf040ccede7a2e721b7c1":
        raise ValueError("settings snapshot baseline changed")

    def fields(values):
        return "{" + ", ".join(map(str, values)) + "}"

    with ThreadPoolExecutor(max_workers=5) as pool:
        for path, data in zip(paths, pool.map(read, paths)):
            if data is None:
                if path == UPDATE:
                    raise ValueError("missing or inconsistent update service")
                continue
            local = binary_edit(data, ("LaunchEvents",)) if data.startswith(b"bplist00") else xml_edit(data)
            shared = binary_edit(raw, ("LaunchDaemons", path, "LaunchEvents"), doc)
            result = bytearray(data)
            apply_edit(result, local)
            apply_edit(cache, shared)
            del jobs[path]["LaunchEvents"]
            if plistlib.loads(result) != jobs[path]:
                raise ValueError(path)
            rows.append(f'    {{"{path}",\n     "{sha256(data).hexdigest()}", "{sha256(result).hexdigest()}",\n'
                        f'     {fields(local)}, {fields(shared)}}},\n')
    if not rows or plistlib.loads(cache) != doc:
        raise ValueError("projected launch cache differs from independent plists")
    header = ("// SPDX-License-Identifier: GPL-3.0-or-later\n"
              "// Generated by tools/macos/generate_launch_events.py for 26B131 and iDroid "
              + " / ".join(IDROID_HASHES.values()) + ".\n")
    if update_trial:
        return (header + f'inline constexpr char update_digest[] = "{sha256(cache).hexdigest()}";\n'
                + "inline constexpr Entry update =\n" + rows[-1].removesuffix(",\n") + ";\n")
    return (header + f'inline constexpr char cache_digest[] = "{sha256(cache).hexdigest()}";\n'
            "inline constexpr Entry entries[] = {\n" + "".join(rows) + "};\n")


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    src = cli.add_mutually_exclusive_group(required=True)
    src.add_argument("--ext4", type=Path)
    src.add_argument("--root", type=Path)
    cli.add_argument("--idroid", required=True, type=Path)
    cli.add_argument("--output", required=True, type=Path)
    cli.add_argument("--update-trial", action="store_true",
                     help="emit just the diagnostic softwareupdated overlay on the verified baseline")
    args = cli.parse_args()
    content = generate(Firmware(root=args.root, ext4=args.ext4), args.idroid / "tools/fwprep/macos.go",
                       update_trial=args.update_trial)
    args.output.write_text(content, encoding="utf-8", newline="\n")
