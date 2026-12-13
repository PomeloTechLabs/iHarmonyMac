#!/usr/bin/env python3
"""Stream an extracted macOS restore volume in the iHarmony import format."""

import argparse
from io import BytesIO
import os
from pathlib import Path
import stat
import struct
import subprocess
import sys
import tarfile

from prepare_boot import DATA_VOLUME, METAL_BUNDLE, METAL_PLUGIN, SETUP_RESOLVER_JOB


LINK_MAGIC = b"HSLLINK1\n"
PREBOOT = "System/Volumes/Preboot/Cryptexes"
CACHE = "System/Library/dyld"
BT_AUDIO_HAL = "System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver"
DATA_TEMPLATE = "System/Library/Templates/Data"
LINK_RECORD = struct.Struct("<BII")
ARM64 = b"\x0c\x00\x00\x01"
# Keep the signed pages of login services and their clients intact. Select
# the slice from the restore image even when a prepared overlay exists.
NATIVE_SYSTEM_TOOLS = {
    "usr/bin/true", "usr/bin/sw_vers", "usr/libexec/storagekitd",
    "usr/libexec/diskimagesiod",
    "System/Library/PrivateFrameworks/DiskImages2.framework/Versions/A/XPCServices/diskimagescontroller.xpc/Contents/MacOS/diskimagescontroller",
    "System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow",
    "System/Library/CoreServices/Installer Progress.app/Contents/MacOS/Installer Progress",
    "System/Library/CoreServices/Finder.app/Contents/MacOS/Finder",
    "System/Library/CoreServices/Software Update.app/Contents/Resources/suhelperd",
    "System/Library/CoreServices/Setup Assistant.app/Contents/MacOS/Setup Assistant",
    "System/Library/CoreServices/Setup Assistant.app/Contents/SharedSupport/SetupAssistantSpringboard",
    "System/Library/CoreServices/Setup Assistant.app/Contents/Resources/mbsystemadministration",
    "System/Library/PrivateFrameworks/SystemAdministration.framework/XPCServices/writeconfig.xpc/Contents/MacOS/writeconfig",
    "System/Library/Frameworks/Security.framework/Versions/A/XPCServices/authd.xpc/Contents/MacOS/authd",
    "System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/MacOS/SecurityAgent",
}


def read_links(index):
    payload = index.read_bytes()
    if not payload.startswith(LINK_MAGIC):
        raise ValueError(f"invalid link index: {index}")
    links = {}
    offset = len(LINK_MAGIC)
    while offset < len(payload):
        kind, name_length, target_length = LINK_RECORD.unpack_from(payload, offset)
        offset += LINK_RECORD.size
        separator = offset + name_length
        end = separator + target_length
        if kind != 3 or not name_length or not target_length or end > len(payload):
            raise ValueError(f"incomplete link entry: {index}")
        links[os.fsdecode(payload[offset:separator])] = os.fsdecode(payload[separator:end])
        offset = end
    return links


def visit(root, skip=()):
    for parent, directories, files in os.walk(root):
        for name in sorted(directories + files):
            path = Path(parent) / name
            relative = path.relative_to(root).as_posix()
            if relative in skip:
                if name in directories:
                    directories.remove(name)
                continue
            yield relative, path


def archive_path(prefix, name):
    return f"{prefix}/{name}" if prefix else name


def added_file(archive, name, data):
    info = tarfile.TarInfo(name)
    info.mode = 0o600
    info.size = len(data)
    archive.addfile(info, BytesIO(data))


def layer(component, restore, prepared, *, host_network_only=False, no_bluetooth_audio=False):
    if component == "system":
        # The staged root also contains test state and a second copy of dyld.
        daemon_dir = "System/Library/LaunchDaemons"
        skip = ("etc", "private", "tmp", "System/Volumes", CACHE, METAL_BUNDLE,
                daemon_dir, "System/Library/LaunchAgents")
        overlay = {name: path for name, path in visit(prepared, skip)
                   if not name.startswith(".")}
        # Use restore jobs, including all login agents. Only these three manifests
        # are installed or changed by prepare_setup_services and desktop preparation.
        for name in (SETUP_RESOLVER_JOB, f"{daemon_dir}/com.apple.bootinstalld.plist",
                     f"{daemon_dir}/com.apple.bluetoothd.plist"):
            if (prepared / name).is_file():
                overlay[name] = prepared / name
        # A container with host networking has no Apple Wi-Fi controller.
        # Don't advertise CoreWLAN Mach services whose daemon cannot start.
        # Keep the executable and every other system job in the import.
        for item in overlay_tree(restore / "System", overlay):
            if host_network_only and item[0] == f"{daemon_dir}/com.apple.airportd.plist":
                continue
            # With no guest HCI controller and bluetoothd disabled, this HAL
            # repeatedly reconnects to a missing XPC service in coreaudiod.
            if no_bluetooth_audio and (item[0] == BT_AUDIO_HAL or item[0].startswith(BT_AUDIO_HAL + "/")):
                continue
            yield item
    elif component == "data":
        template = restore / "System" / DATA_TEMPLATE
        # Carry the container's fstab into /private/etc once /etc is a link.
        fstab = prepared / "etc/fstab"
        overlay = {"private/etc/fstab": fstab} if fstab.is_file() else {}
        # /Library is a firmlink. Metal enumerates its Data directory before
        # opening the driver from iHarmony's read-only module resources.
        driver_root = prepared / DATA_VOLUME
        if not (driver_root / METAL_PLUGIN).is_file():
            driver_root = prepared
        bundle = driver_root / METAL_BUNDLE
        if (driver_root / METAL_PLUGIN).is_file():
            overlay[METAL_BUNDLE] = bundle
            overlay.update((archive_path(METAL_BUNDLE, name), path)
                           for name, path in visit(bundle))
        for name, source, original_mode in overlay_tree(template, overlay):
            yield archive_path(DATA_VOLUME, name), source, original_mode
    else:
        original = restore / ("Cryptex" if component == "os" else "AppCryptex")
        target = f"{PREBOOT}/{'App' if component == 'app' else 'OS'}"
        overlay = {}
        if component == "os":
            overlay = {archive_path(CACHE, name): path for name, path in visit(prepared / CACHE)}
        for name, source, original_mode in overlay_tree(original, overlay):
            yield archive_path(target, name), source, original_mode


def overlay_tree(original, overlay):
    links = set()
    for name, path in visit(original):
        replacement = overlay.pop(name, None)
        mode = path.lstat().st_mode
        if stat.S_ISLNK(mode):
            links.add(name)
        if not stat.S_ISREG(mode) or replacement is None:
            yield name, path, mode
        elif replacement.is_file() and not replacement.is_symlink():
            yield name, replacement, mode
        else:
            raise ValueError(f"staged path changes the type of {name}")
    for name, path in overlay.items():
        if any(str(parent) in links for parent in Path(name).parents):
            continue
        yield name, path, None


def prepare_executable(fwprep, path, temporary, *, keep_original=False):
    with path.open("rb") as handle:
        header = handle.read(8)
    if not (header == b"\xcf\xfa\xed\xfe" + ARM64 or
            header[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf")):
        if keep_original:
            raise ValueError(f"expected an ARM64 Mach-O: {path}")
        return path
    command = "macho-slice" if keep_original else "macho-pauth"
    result = subprocess.run([fwprep, command, path, temporary],
                            stdout=subprocess.DEVNULL, stderr=subprocess.PIPE)
    if result.returncode == 0:
        return temporary
    temporary.unlink(missing_ok=True)
    if not keep_original and any(reason in result.stderr for reason in
           (b"cannot prepare encrypted code", b"has no ARM64 slice")):
        return path
    raise RuntimeError(f"{path}: {os.fsdecode(result.stderr).strip()}")


def pack(args):
    restore_source = {"system": "System", "data": "System",
                      "os": "Cryptex", "app": "AppCryptex"}[args.component]
    if not (args.restore / f"{restore_source}.complete").is_file():
        raise ValueError(f"restore input is unfinished: {restore_source}")
    if args.component == "os" and not (
        (args.prepared / ".macos-cache-prepared").is_file() and
        (args.prepared / CACHE / "dyld_shared_cache_arm64e").is_file()
    ):
        raise ValueError("prepare the macOS cache before packing the OS Cryptex")

    staged_links = read_links(args.prepared / ".hsl-links")
    staged_exec = set((args.prepared / ".iharmony-executables").read_text().splitlines())
    stage_modes = {}
    for line in (args.prepared / ".macos-modes").read_text().splitlines():
        permissions, name = line.split("\t", 1)
        stage_modes[name] = int(permissions, 8)
    links = bytearray(LINK_MAGIC)
    executables = []
    modes = BytesIO()
    temporary = args.scratch / "full-volume-prepared-macho"
    temporary.unlink(missing_ok=True)
    files = 0
    with tarfile.open(fileobj=sys.stdout.buffer, mode="w|", dereference=True) as archive:
        for name, path, original_mode in layer(args.component, args.restore, args.prepared,
                                               host_network_only=args.host_network_only,
                                               no_bluetooth_audio=args.no_bluetooth_audio):
            if name == ".file":
                continue
            mode = path.lstat().st_mode
            target = None
            if stat.S_ISLNK(mode):
                target = os.readlink(path)
            elif stat.S_ISREG(mode) and path.stat().st_size == 0:
                target = staged_links.get(name)
            if target is not None:
                key, value = os.fsencode(name), os.fsencode(target)
                links.extend(LINK_RECORD.pack(3, len(key), len(value)) + key + value)
                added_file(archive, name, b"")
                continue
            if stat.S_ISDIR(mode):
                info = archive.gettarinfo(path, name)
                info.mode = stage_modes.get(name, stat.S_IMODE(original_mode or 0o755))
                archive.addfile(info)
                modes.write(f"{info.mode:04o}\t".encode() + os.fsencode(name) + b"\n")
                continue
            if not stat.S_ISREG(mode):
                continue
            imported_mode = stage_modes.get(name, stat.S_IMODE(original_mode or 0o644))
            needs_prepare = imported_mode & 0o111 and not path.is_relative_to(args.prepared)
            if args.component == "system" and name in NATIVE_SYSTEM_TOOLS:
                original = args.restore / "System" / name
                source = prepare_executable(args.fwprep, original, temporary, keep_original=True)
            else:
                source = prepare_executable(args.fwprep, path, temporary) if needs_prepare else path
            try:
                info = archive.gettarinfo(source, name)
                info.mode = imported_mode
                info.mtime = int(path.stat().st_mtime)
                if imported_mode & 0o111 or name in staged_exec:
                    info.mode |= stat.S_IXUSR
                    executables.append(name)
                with source.open("rb") as handle:
                    archive.addfile(info, handle)
                modes.write(f"{info.mode:04o}\t".encode() + os.fsencode(name) + b"\n")
                files += 1
            finally:
                if source == temporary:
                    temporary.unlink()
        added_file(archive, f".hsl-links.{args.component}", links)
        payload = b"".join(os.fsencode(name) + b"\n" for name in sorted(executables))
        added_file(archive, f".iharmony-executables.{args.component}", payload)
        added_file(archive, f".macos-modes.{args.component}", modes.getvalue())
    print(f"{args.component}: {files} files, {len(executables)} executable entries",
          file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("component", choices=("system", "os", "app", "data"))
    parser.add_argument("restore", type=Path)
    parser.add_argument("prepared", type=Path)
    parser.add_argument("--fwprep", type=Path, required=True)
    parser.add_argument("--scratch", type=Path, required=True)
    parser.add_argument("--host-network-only", action="store_true",
                        help="omit the airportd launch job when importing a fresh system without Wi-Fi hardware")
    parser.add_argument("--no-bluetooth-audio", action="store_true",
                        help="omit the Bluetooth audio HAL on systems with no guest Bluetooth controller")
    args = parser.parse_args()
    if args.no_bluetooth_audio and args.component != "system":
        parser.error("--no-bluetooth-audio applies only to the system component")
    if args.host_network_only and args.component != "system":
        parser.error("--host-network-only applies only to the system component")
    for name in ("restore", "prepared", "fwprep", "scratch"):
        setattr(args, name, getattr(args, name).resolve(strict=True))
    pack(args)


if __name__ == "__main__":
    main()
