#!/usr/bin/env python3
"""Prepare the macOS 27.2.1 system files exercised by the Pro S startup probes."""

from pathlib import Path, PurePosixPath
import argparse
import hashlib
import os
import plistlib
import re
import shutil
import struct
import subprocess
import zipfile


RESTORE = (
    "https://updates.cdn-apple.com/2026FallFCS/c202a724-db7e-4d56-917b-110aa0226507/"
    "UniversalMac_27.2.1_26B131_Restore.ipsw"
)
SYSTEM_MEMBER = "141-12228-174.dmg.aea"
CRYPTEX_MEMBER = "141-12293-176.dmg.aea"
SYSTEM = f"{RESTORE}!{SYSTEM_MEMBER}"
CRYPTEX = f"{RESTORE}!{CRYPTEX_MEMBER}"
BINARIES = (
    "usr/lib/dyld", "usr/bin/sw_vers", "sbin/launchd", "sbin/fsck", "sbin/mount",
    "sbin/mount_devfs", "sbin/umount", "usr/libexec/cc_fips_test", "usr/libexec/dirs_cleaner",
    "usr/libexec/xpcproxy", "bin/launchctl", "usr/sbin/notifyd", "usr/sbin/syslogd",
    "usr/libexec/logd", "usr/libexec/configd", "usr/libexec/taskgated", "usr/libexec/sandboxd",
)
CORESERVICES = "System/Library/Frameworks/CoreServices.framework"
FSEVENTS = f"{CORESERVICES}/Versions/A/Frameworks/FSEvents.framework"
FSEVENTSD = f"{FSEVENTS}/Versions/A/Support/fseventsd"
CARBONCORE_SERVICE = f"{CORESERVICES}/Versions/A/Frameworks/CarbonCore.framework/Versions/A/Support/coreservicesd"
TCCD = "System/Library/PrivateFrameworks/TCC.framework/Support/tccd"
COLORSYNC_AGENT = "System/Library/Frameworks/ColorSync.framework/Versions/A/XPCServices/com.apple.ColorSyncXPCAgent.xpc"
AMBIENT_DISPLAY_AGENT = "System/Library/PrivateFrameworks/AmbientDisplay.framework/Versions/A/XPCServices/com.apple.AmbientDisplayAgent.xpc"
SECURITY_FRAMEWORK = "System/Library/Frameworks/Security.framework"
SECURITY_RESOURCES = f"{SECURITY_FRAMEWORK}/Versions/A/Resources"
AUTHD = f"{SECURITY_FRAMEWORK}/Versions/A/XPCServices/authd.xpc/Contents"
SETUP_ASSISTANT = "System/Library/CoreServices/Setup Assistant.app/Contents"
SETUP_ADMINISTRATION = f"{SETUP_ASSISTANT}/Resources/mbsystemadministration"
SETUP_SUPPORT_UI = "System/Library/PrivateFrameworks/SetupAssistantSupportUI.framework"
SOFTWARE_UPDATE = "System/Library/CoreServices/Software Update.app/Contents"
DISK_MANAGEMENT = "System/Library/PrivateFrameworks/DiskManagement.framework"
DISK_IMAGES_CONTROLLER = (
    "System/Library/PrivateFrameworks/DiskImages2.framework/Versions/A/"
    "XPCServices/diskimagescontroller.xpc/Contents"
)
CASCADE_SETS = "System/Library/PrivateFrameworks/CascadeSets.framework"
SET_STORE_UPDATE = f"{CASCADE_SETS}/Versions/A/XPCServices/SetStoreUpdateService.xpc/Contents"
CORE_EMOJI = "System/Library/PrivateFrameworks/CoreEmoji.framework"
FONT_SERVICES = "System/Library/PrivateFrameworks/FontServices.framework"
SF_SYMBOLS = "System/Library/PrivateFrameworks/SFSymbols.framework"
RENDER_BOX = "System/Library/PrivateFrameworks/RenderBox.framework"
WRITECONFIG = (
    "System/Library/PrivateFrameworks/SystemAdministration.framework/"
    "XPCServices/writeconfig.xpc/Contents"
)
LANGUAGE_CHOOSER = "System/Library/CoreServices/Language Chooser.app/Contents"
WINDOW_MANAGER = "System/Library/CoreServices/WindowManager.app/Contents"
CORESERVICES_UI_AGENT = "System/Library/CoreServices/CoreServicesUIAgent.app/Contents"
CORESERVICES_UI_PLIST = "System/Library/LaunchAgents/com.apple.coreservices.uiagent.plist"
SETUP_RESOLVER_JOB = "System/Library/LaunchDaemons/dev.mine.setup.CoreServicesUIAgent.plist"
HID_EVENT_PLUGIN = (
    "System/Library/HIDPlugins/ServicePlugins/IOHIDEventServicePlugin.plugin/Contents"
)
SESSION_LAUNCH_AGENTS = (
    "System/Library/LaunchAgents/com.apple.WindowManager.plist",
    CORESERVICES_UI_PLIST,
    "System/Library/LaunchAgents/com.apple.pboard.plist",
)
MANAGED_CLIENT = "System/Library/CoreServices/ManagedClient.app/Contents"
VIEW_BRIDGE_AUXILIARY = (
    "System/Library/PrivateFrameworks/ViewBridge.framework/Versions/A/"
    "XPCServices/ViewBridgeAuxiliary.xpc/Contents"
)
SYSTEM_APPEARANCE = "System/Library/CoreServices/SystemAppearance.bundle/Contents"
SESSION_BINARIES = (
    "System/Library/CoreServices/launchservicesd",
    "System/Library/CoreServices/logind",
    "System/Library/CoreServices/iconservicesagent",
    "System/Library/CoreServices/iconservicesd",
    "System/Library/CoreServices/appleeventsd",
    "System/Library/Frameworks/AudioToolbox.framework/AudioComponentRegistrar",
    "System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow",
    "System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources/WindowServer",
    "usr/sbin/distnoted",
    "usr/libexec/opendirectoryd",
    "usr/libexec/runningboardd",
    "usr/libexec/lsd",
    "usr/libexec/diskarbitrationd",
    "usr/libexec/storagekitd",
    "usr/libexec/bootinstalld",
    "usr/libexec/dirhelper",
    "usr/libexec/airportd",
    "usr/sbin/bluetoothd",
    "usr/libexec/containermanagerd_system",
    "usr/libexec/trustd",
    "usr/libexec/trustdFileHelper",
    "usr/libexec/clocksyncd",
    "usr/libexec/colorsyncd",
    "usr/libexec/colorsync.displayservices",
    "usr/libexec/secinitd",
    "usr/libexec/eligibilityd",
    "usr/libexec/powerexperienced",
    f"{AUTHD}/MacOS/authd",
    f"{SOFTWARE_UPDATE}/Resources/suhelperd",
    f"{WRITECONFIG}/MacOS/writeconfig",
    f"{SETUP_ASSISTANT}/MacOS/Setup Assistant",
    f"{SETUP_ASSISTANT}/SharedSupport/SetupAssistantSpringboard",
    f"{SETUP_ASSISTANT}/SharedSupport/MiniLauncher",
    SETUP_ADMINISTRATION,
    f"{DISK_IMAGES_CONTROLLER}/MacOS/diskimagescontroller",
    f"{SET_STORE_UPDATE}/MacOS/SetStoreUpdateService",
    f"{LANGUAGE_CHOOSER}/MacOS/Language Chooser",
    f"{WINDOW_MANAGER}/MacOS/WindowManager",
    f"{CORESERVICES_UI_AGENT}/MacOS/CoreServicesUIAgent",
    "usr/libexec/pboard",
    f"{MANAGED_CLIENT}/MacOS/ManagedClient",
    f"{VIEW_BRIDGE_AUXILIARY}/MacOS/ViewBridgeAuxiliary",
    f"{SYSTEM_APPEARANCE}/MacOS/SystemAppearance",
    f"{COLORSYNC_AGENT}/Contents/MacOS/com.apple.ColorSyncXPCAgent",
    f"{AMBIENT_DISPLAY_AGENT}/Contents/MacOS/com.apple.AmbientDisplayAgent",
    "usr/libexec/hidd",
    f"{HID_EVENT_PLUGIN}/MacOS/IOHIDEventServicePlugin",
    "System/Library/PrivateFrameworks/SystemStatusServer.framework/Support/systemstatusd",
    "usr/sbin/cfprefsd",
    "usr/sbin/securityd",
    "usr/libexec/usermanagerd",
    "usr/libexec/xpcroleaccountd",
    "usr/lib/libobjc-trampolines.dylib",
    "bin/sh", "bin/bash",
    FSEVENTSD,
    CARBONCORE_SERVICE,
    TCCD,
)
SESSION_CRYPTEX_LIBRARIES = ("usr/lib/libLaunchServicesSupport.dylib",)
LOGIN_BUNDLE = "System/Library/CoreServices/loginwindow.app/Contents"
POWER_BUNDLE = "System/Library/CoreServices/powerd.bundle"
SKYLIGHT_RESOURCES = "System/Library/PrivateFrameworks/SkyLight.framework/Versions/A/Resources"
APPKIT = "System/Library/Frameworks/AppKit.framework"
APPKIT_RESOURCES = f"{APPKIT}/Versions/C/Resources"
CORE_FOUNDATION = "System/Library/Frameworks/CoreFoundation.framework"
CORE_IMAGE = "System/Library/Frameworks/CoreImage.framework"
FOUNDATION = "System/Library/Frameworks/Foundation.framework"
ICON_SERVICES = "System/Library/PrivateFrameworks/IconServices.framework"
QUARTZCORE = "System/Library/Frameworks/QuartzCore.framework"
QUARTZCORE_RESOURCES = f"{QUARTZCORE}/Versions/A/Resources"
QUARTZCORE_METALLIB = f"{QUARTZCORE_RESOURCES}/default.metallib"
LOCAL_DB_TEMPLATE = "System/Library/DirectoryServices/DefaultLocalDB"
DIRECTORY_MODULES = "System/Library/OpenDirectory/Modules"
ROLE_STATE = "System/Volumes/Data/private/var/db/com.apple.xpc.roleaccountd.staging"
VT_DECODER_PROFILE = ("System/Library/Frameworks/VideoToolbox.framework/Versions/A/XPCServices/"
                     "VTDecoderXPCService.xpc/Contents/Resources/VTDecoderSandboxProfile.sb")
SESSION_RESOURCE_FILES = (
    VT_DECODER_PROFILE,
    "usr/share/icu/icudt78l.dat",
    "System/Library/Security/authorization.plist",
    f"{LOGIN_BUNDLE}/Info.plist",
    f"{LOGIN_BUNDLE}/PkgInfo",
    f"{LOGIN_BUNDLE}/version.plist",
    f"{POWER_BUNDLE}/Info.plist",
    f"{POWER_BUNDLE}/AppWorkaround.plist",
    f"{SKYLIGHT_RESOURCES}/Configuration.plist",
    f"{SKYLIGHT_RESOURCES}/CursorAsset",
    f"{SKYLIGHT_RESOURCES}/CursorAsset_base",
    f"{SKYLIGHT_RESOURCES}/Info.plist",
    f"{SKYLIGHT_RESOURCES}/SkyLightShaders.air64.metallib",
    f"{QUARTZCORE_RESOURCES}/Info.plist",
    f"{QUARTZCORE_RESOURCES}/version.plist",
    f"{COLORSYNC_AGENT}/Contents/Info.plist",
    f"{AMBIENT_DISPLAY_AGENT}/Contents/Info.plist",
    f"{AUTHD}/Info.plist",
    f"{WRITECONFIG}/Info.plist",
    f"{SETUP_ASSISTANT}/Info.plist",
    f"{SETUP_ASSISTANT}/PkgInfo",
    f"{SETUP_ASSISTANT}/version.plist",
    f"{DISK_IMAGES_CONTROLLER}/Info.plist",
    f"{SET_STORE_UPDATE}/Info.plist",
    f"{SET_STORE_UPDATE}/version.plist",
    "System/Library/Sandbox/Profiles/com.apple.SetStoreUpdateService.sb",
    "System/Library/Sandbox/Profiles/com.apple.xpc.xpcroleaccountd.sb",
    f"{LANGUAGE_CHOOSER}/Info.plist",
    f"{LANGUAGE_CHOOSER}/PkgInfo",
    f"{LANGUAGE_CHOOSER}/version.plist",
    f"{WINDOW_MANAGER}/Info.plist",
    f"{CORESERVICES_UI_AGENT}/Info.plist",
    f"{HID_EVENT_PLUGIN}/Info.plist",
    *SESSION_LAUNCH_AGENTS,
    f"{MANAGED_CLIENT}/Info.plist",
    f"{VIEW_BRIDGE_AUXILIARY}/Info.plist",
    f"{SYSTEM_APPEARANCE}/Info.plist",
    f"{SYSTEM_APPEARANCE}/version.plist",
)
SESSION_BINARIES += (f"{POWER_BUNDLE}/powerd",)
SESSION_RESOURCE_DIRS = (
    "System/Library/Fonts",
    "System/Library/LifecyclePolicy",
    f"{SET_STORE_UPDATE}/Resources",
    f"{LOGIN_BUNDLE}/Resources",
    f"{LANGUAGE_CHOOSER}/Resources",
    f"{SETUP_SUPPORT_UI}/Versions/A/Resources",
    f"{WINDOW_MANAGER}/Resources",
    f"{CORESERVICES_UI_AGENT}/Resources",
    APPKIT_RESOURCES,
    f"{CORE_FOUNDATION}/Versions/A/Resources",
    f"{CORE_IMAGE}/Versions/A/Resources",
    f"{CORE_EMOJI}/Versions/A/Resources",
    f"{SF_SYMBOLS}/Versions/A/Resources",
    f"{RENDER_BOX}/Versions/A/Resources",
    f"{FOUNDATION}/Versions/C/Resources",
    f"{ICON_SERVICES}/Versions/A/Resources",
    "System/Library/PrivateFrameworks/ContainerManagerCommon.framework/Versions/A/Resources",
    SECURITY_RESOURCES,
    f"{DISK_MANAGEMENT}/Versions/A/Resources",
    f"{SYSTEM_APPEARANCE}/Resources",
    "System/Library/OpenDirectory",
    LOCAL_DB_TEMPLATE,
    "System/Library/FeatureFlags",
)
MACH_SERVICE = "dev.mine.mach-round-trip"
MACH_PROBE = "usr/libexec/mach_service_probe"
METAL_PROBE = "usr/local/bin/metalclear"
METAL_BUNDLE = "Library/GPUBundles/reims-graphics.bundle"
METAL_PLUGIN = f"{METAL_BUNDLE}/Contents/MacOS/reims-graphics"
DATA_VOLUME = "System/Volumes/Data"


def fwprep(*args, **kwargs):
    return subprocess.run(["./fwprep", *args], check=True, text=True, **kwargs)


def prepare_macho(name, image, root):
    guest = PurePosixPath(name)
    destination = root / guest
    if destination.is_file():
        return
    original = Path("original/boot") / guest.parent
    destination.parent.mkdir(parents=True, exist_ok=True)
    if not (original / guest.name).is_file():
        incoming = original / ".partial"
        fwprep("extract", image, incoming, name)
        (incoming / guest.name).replace(original / guest.name)
        incoming.rmdir()
    rewrite_macho(original / guest.name, destination)


def rewrite_macho(original, destination):
    temporary = destination.with_name(destination.name + ".partial")
    temporary.unlink(missing_ok=True)
    try:
        fwprep("macho-pauth", original, temporary)
        temporary.replace(destination)
    finally:
        temporary.unlink(missing_ok=True)


def prepare_language_chooser(root):
    binary = root / LANGUAGE_CHOOSER / "MacOS/Language Chooser"
    image = bytearray(binary.read_bytes())
    controller_probe = 0x10E18
    no_controller = 0x1101C
    instructions = bytes.fromhex("160100d0c04e47f9382f0094")
    branch = struct.pack("<I", 0x14000000 | ((no_controller - controller_probe) // 4))
    # 26B131's controller probe synchronously waits for CoreBluetooth.
    # With no guest HCI controller, use its existing no-controller result.
    if image[controller_probe:controller_probe + len(instructions)] == branch + instructions[4:]:
        return
    if (image[controller_probe:controller_probe + len(instructions)] != instructions or
            image[no_controller:no_controller + 8] != bytes.fromhex("130080d212000014")):
        raise ValueError("Language Chooser controller probe differs from 26B131")
    image[controller_probe:controller_probe + len(branch)] = branch
    temporary = binary.with_name(binary.name + ".partial")
    try:
        temporary.write_bytes(image)
        temporary.chmod(binary.stat().st_mode)
        temporary.replace(binary)
    finally:
        temporary.unlink(missing_ok=True)


def prepare_setup_directory(root):
    binary = root / SETUP_ADMINISTRATION
    image = bytearray(binary.read_bytes())
    attach_failure = 0x102D4
    directory_backend = 0x3B000
    original_branch = bytes.fromhex("f51900b4")
    branch = struct.pack("<I", 0xB4000015 | (((directory_backend - attach_failure) // 4) << 5))
    prepared_sha256 = "65c07acb85d33ae032ba57694b85a3cddfa6f5c3011fa9ae8a3b692530e1519a"
    assembly = Path(__file__).with_name("setup_directory.S")
    obj = Path("setup-directory.o")
    linked = Path("setup-directory.elf")
    payload = Path("setup-directory.bin")
    try:
        subprocess.run(["clang", "--target=aarch64-linux-gnu", "-c", assembly, "-o", obj], check=True)
        subprocess.run(
            ["ld.lld", "--image-base=0", "-e", "setup_directory", "-Ttext", hex(directory_backend),
             "--defsym=store_error=0x25094", "--defsym=return_from_attach_failure=0x10610",
             obj, "-o", linked],
            check=True,
        )
        subprocess.run(["llvm-objcopy", "--dump-section", f".text={payload}", linked], check=True)
        code = payload.read_bytes()
    finally:
        obj.unlink(missing_ok=True)
        linked.unlink(missing_ok=True)
        payload.unlink(missing_ok=True)
    end = directory_backend + len(code)
    if image[attach_failure:attach_failure + 4] == branch and image[directory_backend:end] == code:
        return
    if (hashlib.sha256(image).hexdigest() != prepared_sha256 or len(code) > 512 or
            image[attach_failure:attach_failure + 4] != original_branch or
            any(image[directory_backend:end])):
        raise ValueError("Setup Assistant directory fallback requires the prepared 26B131 binary")
    image[attach_failure:attach_failure + 4] = branch
    image[directory_backend:end] = code
    temporary = binary.with_name(binary.name + ".partial")
    try:
        temporary.write_bytes(image)
        temporary.chmod(binary.stat().st_mode)
        temporary.replace(binary)
    finally:
        temporary.unlink(missing_ok=True)


def prepare_setup_services(root):
    (root / ROLE_STATE).mkdir(mode=0o700, parents=True, exist_ok=True)
    agents = plistlib.loads((root / CORESERVICES_UI_PLIST).read_bytes())
    resolver = "com.apple.coreservices.quarantine-resolver"
    # The initial loginwindow runs as root. The resolver checks the caller's
    # effective UID, while the original Aqua LaunchAgent runs in the user domain.
    config = dict(Label="dev.mine.setup.CoreServicesUIAgent", Program=agents["Program"],
                  POSIXSpawnType=agents["POSIXSpawnType"],
                  MachServices={resolver: agents["MachServices"][resolver]})
    (root / SETUP_RESOLVER_JOB).write_bytes(plistlib.dumps(config))
    # The loginwindow connection needs the Mach service's receive right before
    # it sends its first synchronous request in the directory-backed guest.
    job = root / "System/Library/LaunchDaemons/com.apple.bootinstalld.plist"
    boot_install = plistlib.loads(job.read_bytes())
    boot_install["RunAtLoad"] = True
    job.write_bytes(plistlib.dumps(boot_install))


def prepare_unlock_record_lookup(binary):
    image = bytearray(binary.read_bytes())
    entry = 0x2A3B4
    unavailable = 0x67E00
    branch = struct.pack("<I", 0xB4000001 | (((unavailable - entry) // 4) << 5))
    return_false = bytes.fromhex("00008052c0035fd6")  # mov w0, #0; ret
    prepared_sha256 = "f531541110d0d87475af9f3e37545f106007dd0b2b452efa08614704adabda3d"
    if (image[entry:entry + 4] == branch and
            image[unavailable:unavailable + 8] == return_false):
        return
    if hashlib.sha256(image).hexdigest() != prepared_sha256:
        raise ValueError("PlistFile unlock-record lookup differs from prepared 26B131")
    # The directory-backed Data volume has no APFS unlock-record context.
    # Return the lookup's existing false result before acquiring a null lock.
    image[entry:entry + 4] = branch
    image[unavailable:unavailable + 8] = return_false
    temporary = binary.with_name(binary.name + ".partial")
    try:
        temporary.write_bytes(image)
        temporary.chmod(binary.stat().st_mode)
        temporary.replace(binary)
    finally:
        temporary.unlink(missing_ok=True)


def prepare_directory_modules(root):
    # dyld loads these Mach-O bundles in-process. They require the same ARM64e
    # preparation as the daemon and shared cache, including authenticated stubs.
    for binary in sorted((root / DIRECTORY_MODULES).glob("*.bundle/Contents/MacOS/*")):
        if not binary.is_file():
            continue
        original = Path("original/boot") / binary.relative_to(root)
        if not original.is_file():
            original.parent.mkdir(parents=True, exist_ok=True)
            temporary = original.with_name(original.name + ".partial")
            shutil.copy2(binary, temporary)
            temporary.replace(original)
        rewrite_macho(original, binary)
        if binary.name == "PlistFile":
            prepare_unlock_record_lookup(binary)


def seed_directory_services(root):
    # The recovery System image contains the seed records. Installed macOS puts
    # the active local database in writable /var, where opendirectoryd opens it.
    nodes = root / "private/var/db/dslocal/nodes"
    default = nodes / "Default"
    if not default.exists():
        temporary = nodes / ".Default.partial"
        shutil.copytree(root / LOCAL_DB_TEMPLATE / "Default", temporary, dirs_exist_ok=True)
        temporary.rename(default)
    (default / "config").mkdir(mode=0o700, exist_ok=True)


def prepare_account_files(root):
    # Libinfo's file module can resolve recovery-image system accounts during
    # display diagnostics while the Open Directory path is investigated.
    template = root / LOCAL_DB_TEMPLATE / "Default"
    passwd, master, groups = [], [], []

    def field(record, key, fallback=""):
        value = record.get(key, [fallback])[0]
        if any(character in value for character in ":\r\n"):
            raise ValueError(f"invalid {key} in the system account template")
        return value

    for path in sorted((template / "users").glob("*.plist")):
        record = plistlib.loads(path.read_bytes())
        account = [field(record, "name"), "*", field(record, "uid"), field(record, "gid")]
        home = [field(record, "realname"), field(record, "home", "/var/empty"),
                field(record, "shell", "/usr/bin/false")]
        passwd.append(":".join(account + home))
        master.append(":".join(account + ["", "0", "0"] + home))
    for path in sorted((template / "groups").glob("*.plist")):
        record = plistlib.loads(path.read_bytes())
        members = ",".join(record.get("users", []))
        if any(character in members for character in ":\r\n"):
            raise ValueError(f"invalid group membership in {path}")
        groups.append(":".join([field(record, "name"), "*", field(record, "gid"), members]))
    for name, lines, mode in (("passwd", passwd, 0o644), ("master.passwd", master, 0o600),
                              ("group", groups, 0o644)):
        path = root / "etc" / name
        if path.exists():
            continue
        with os.fdopen(os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, mode), "w", encoding="utf-8") as out:
            out.write("\n".join(lines) + "\n")


def stage_link(root, links, name, target):
    marker = root / name
    marker.parent.mkdir(parents=True, exist_ok=True)
    if marker.is_dir():
        # Keep the older layout available outside the guest after migration.
        legacy = root.parent / f"macos-{name}-before-layout"
        if legacy.exists():
            raise SystemExit(f"Cannot move {marker}: {legacy} already exists")

        def copy_new(source, destination):
            if not Path(destination).exists():
                shutil.copy2(source, destination)

        shutil.copytree(marker, root / target, dirs_exist_ok=True, copy_function=copy_new)
        marker.rename(legacy)
    marker.touch(exist_ok=True)
    name, target = name.encode(), target.encode()
    record = struct.pack("<BII", 3, len(name), len(target)) + name + target
    content = links.read_bytes()
    if record not in content:
        links.write_bytes(content + record)


def prepare_root(binaries, desktop_session, mach_probe, metal_probe, *,
                 system_image=SYSTEM, cryptex_image=CRYPTEX):
    root = Path("macos-root")
    helper = root / "sbin/mount_bindfs"
    if not helper.is_file():
        raise SystemExit("Build the directory mount helper before preparing the root")
    for name in binaries:
        prepare_macho(name, system_image, root)
    if desktop_session:
        prepare_language_chooser(root)
        prepare_setup_directory(root)
        for name in SESSION_CRYPTEX_LIBRARIES:
            prepare_macho(name, cryptex_image, root)
        for name in SESSION_RESOURCE_FILES:
            path = root / name
            if not path.is_file():
                fwprep("extract", system_image, path.parent, name)
        # QuartzCore and its default Metal library come from the same OS Cryptex.
        metallib = root / QUARTZCORE_METALLIB
        if not metallib.is_file():
            fwprep("extract", cryptex_image, metallib.parent, QUARTZCORE_METALLIB)
        for name in SESSION_RESOURCE_DIRS:
            path = root / name
            stamp = path / ".mine-extracted"
            if not stamp.is_file():
                fwprep("extract", system_image, path, name)
                stamp.touch()
        pingfang = root / FONT_SERVICES / "Resources/Reserved/PingFangUI.ttc"
        if not pingfang.is_file():
            pingfang.parent.mkdir(parents=True, exist_ok=True)
            fwprep("extract", system_image, pingfang.parent,
                   f"{FONT_SERVICES}/Versions/A/Resources/Reserved/PingFangUI.ttc")
        prepare_directory_modules(root)
        seed_directory_services(root)
    version = root / "System/Library/CoreServices/SystemVersion.plist"
    if not version.is_file():
        fwprep("extract", system_image, version.parent, str(version.relative_to(root)))
    for name in ("System/Library/LaunchDaemons", "System/Library/xpc"):
        fwprep("extract", system_image, root / name, name)
    if desktop_session:
        prepare_setup_services(root)
        # This guest exposes no Darwin HCI controller. Leave Bluetooth service
        # discovery unavailable so Setup Assistant can use its built-in fallback.
        bluetooth = root / "System/Library/LaunchDaemons/com.apple.bluetoothd.plist"
        config = plistlib.loads(bluetooth.read_bytes())
        config["Disabled"] = True
        bluetooth.write_bytes(plistlib.dumps(config, fmt=plistlib.FMT_BINARY))
    for directory in (
        "System/Volumes/Preboot", "System/Volumes/Data", "System/Volumes/Update",
        "etc", "dev", "tmp", "private/tmp", "private/var/run", "private/var/db",
        "private/var/tmp", "private/var/root", "private/var/empty", "private/var/folders",
        "private/var/log/com.apple.xpc.launchd",
    ):
        (root / directory).mkdir(parents=True, exist_ok=True)
    if desktop_session:
        prepare_account_files(root)
        for relative in ("Library/ColorSync/Profiles/Displays", "Library/Caches/ColorSync"):
            (root / DATA_VOLUME / relative).mkdir(parents=True, exist_ok=True)
        # /Library resolves to Data as soon as that directory is available.
        # Migrate probe roots staged before the firmlink was enabled.
        if (root / METAL_PLUGIN).is_file() and not (root / DATA_VOLUME / METAL_PLUGIN).is_file():
            shutil.copytree(root / METAL_BUNDLE, root / DATA_VOLUME / METAL_BUNDLE,
                            dirs_exist_ok=True)
    fstab = root / "etc/fstab"
    if not fstab.exists():
        fstab.write_text("# Directory-backed system volume.\n", encoding="ascii")
    links = root / ".hsl-links"
    if not links.exists():
        links.write_bytes(b"HSLLINK1\n")
    modes = []
    for directory in ("System/Library/LaunchDaemons", "System/Library/xpc"):
        modes.append(f"0755\t{directory}")
        listing = fwprep("ls", system_image, directory, stdout=subprocess.PIPE).stdout
        for line in listing.splitlines():
            entry = re.fullmatch(r"-([rwx-]{9})\s+\d+ (.+)", line.strip())
            if entry:
                permissions = sum((character != "-") << (8 - i)
                                  for i, character in enumerate(entry[1]))
                modes.append(f"{permissions:04o}\t{directory}/{entry[2]}")

    if desktop_session:
        modes.extend(f"0644\t{job}" for job in SESSION_LAUNCH_AGENTS)
        modes.append(f"0644\t{SETUP_RESOLVER_JOB}")
        modes.append(f"0700\t{ROLE_STATE}")
        stage_link(root, links, "var", "private/var")
        stage_link(root, links, "System/Library/PrivateFrameworks/SkyLight.framework/Resources",
                   "Versions/A/Resources")
        stage_link(root, links, f"{APPKIT}/AppKit", "Versions/Current/AppKit")
        stage_link(root, links, f"{APPKIT}/Resources", "Versions/Current/Resources")
        stage_link(root, links, f"{APPKIT}/Versions/Current", "C")
        for framework, version in (
            (CORE_FOUNDATION, "A"), (CORE_IMAGE, "A"), (FOUNDATION, "C"),
            (ICON_SERVICES, "A"), (DISK_MANAGEMENT, "A"), (SETUP_SUPPORT_UI, "A"), (CORE_EMOJI, "A"),
            (SF_SYMBOLS, "A"), (RENDER_BOX, "A"),
        ):
            binary = PurePosixPath(framework).stem
            stage_link(root, links, f"{framework}/{binary}", f"Versions/Current/{binary}")
            stage_link(root, links, f"{framework}/Resources", "Versions/Current/Resources")
            stage_link(root, links, f"{framework}/Versions/Current", version)
        for bundle in ("CoreGlyphs.bundle", "CoreGlyphsPrivate.bundle"):
            stage_link(root, links, f"System/Library/CoreServices/{bundle}",
                       f"../PrivateFrameworks/SFSymbols.framework/Versions/A/Resources/{bundle}")
        stage_link(root, links, f"{QUARTZCORE}/Resources", "Versions/Current/Resources")
        stage_link(root, links, f"{QUARTZCORE}/QuartzCore", "Versions/Current/QuartzCore")
        stage_link(root, links, f"{QUARTZCORE}/Versions/Current", "A")
        stage_link(root, links, f"{SECURITY_FRAMEWORK}/Resources", "Versions/Current/Resources")
        stage_link(root, links, f"{SECURITY_FRAMEWORK}/Security", "Versions/Current/Security")
        stage_link(root, links, f"{SECURITY_FRAMEWORK}/Versions/Current", "A")
        # CoreFoundation soft-links FSEvents by its public framework path.
        stage_link(root, links, f"{CORESERVICES}/Frameworks", "Versions/Current/Frameworks")
        stage_link(root, links, f"{CORESERVICES}/Versions/Current", "A")
        stage_link(root, links, f"{FSEVENTS}/FSEvents", "Versions/Current/FSEvents")
        stage_link(root, links, f"{FSEVENTS}/Versions/Current", "A")
        stage_link(root, links, "System/Library/CoreServices/coreservicesd",
                   f"../Frameworks/{CARBONCORE_SERVICE.split('/Frameworks/', 1)[1]}")
        stage_link(root, links, f"{CASCADE_SETS}/Versions/Current", "A")
        stage_link(root, links, f"{CASCADE_SETS}/XPCServices", "Versions/Current/XPCServices")
        firmlinks = root / "usr/share/firmlinks"
        if not firmlinks.is_file():
            firmlinks.parent.mkdir(parents=True, exist_ok=True)
            fwprep("extract", system_image, firmlinks.parent, str(firmlinks.relative_to(root)))
        for name in ("Users", "Applications"):
            visible = root / name
            backing = root / "System/Volumes/Data" / name
            if not visible.exists() and not visible.is_symlink():
                backing.mkdir(parents=True, exist_ok=True)
    executables = [*binaries, "sbin/mount_bindfs"]
    for role in ("server", "client"):
        label = f"{MACH_SERVICE}.{role}"
        job = f"System/Library/LaunchDaemons/{label}.plist"
        job_path = root / job
        if not mach_probe:
            job_path.unlink(missing_ok=True)
            continue
        log = f"/private/var/log/{label}.log"
        config = dict(Label=label, ProgramArguments=[f"/{MACH_PROBE}", role],
                      StandardOutPath=log, StandardErrorPath=log)
        if role == "server":
            config["MachServices"] = {MACH_SERVICE: True}
        else:
            config["RunAtLoad"] = True
            if desktop_session:
                config["ProgramArguments"].append("data")
        job_path.write_bytes(plistlib.dumps(config))
        modes.append(f"0644\t{job}")
    if mach_probe:
        executables.append(MACH_PROBE)
    if metal_probe:
        executables.append(METAL_PROBE)
    metal_plugin = f"{DATA_VOLUME}/{METAL_PLUGIN}" if desktop_session else METAL_PLUGIN
    if (root / metal_plugin).is_file():
        executables.append(metal_plugin)
    (root / ".iharmony-executables").write_text(
        "\n".join(sorted(executables)) + "\n", encoding="utf-8",
    )
    (root / ".macos-modes").write_text("\n".join(modes) + "\n", encoding="utf-8")


def prepare_cache(image=CRYPTEX):
    source = Path("original/dyld-cache")
    stamp = Path("original/.cryptex-extracted")
    prepared = Path("macos-root/System/Library/dyld")
    prepared_stamp = Path("macos-root/.macos-cache-prepared")
    if not stamp.is_file():
        fwprep("extract", image, source, "System/Library/dyld")
        stamp.touch()
    if not prepared_stamp.is_file():
        fwprep("cache", "-macos", "-rewrite-pauth", "-from", source, prepared)
        prepared_stamp.touch()


def restore_images(ipsw):
    if ipsw is None:
        return SYSTEM, CRYPTEX
    ipsw = ipsw.resolve(strict=True)
    with zipfile.ZipFile(ipsw) as archive:
        manifest = plistlib.loads(archive.read("BuildManifest.plist"))
        if manifest.get("ProductBuildVersion") != "26B131":
            raise ValueError("the macOS boot preparation requires build 26B131")
        for member in (SYSTEM_MEMBER, CRYPTEX_MEMBER):
            if archive.getinfo(member).compress_type != zipfile.ZIP_STORED:
                raise ValueError(f"{member} must be stored for random access")
    return f"{ipsw}!{SYSTEM_MEMBER}", f"{ipsw}!{CRYPTEX_MEMBER}"


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ipsw", type=Path, help="use the local 26B131 restore IPSW")
    parser.add_argument("--session", action="store_true", help="include the desktop session executables")
    parser.add_argument("--mach-probe", action="store_true", help="install the two Mach round-trip jobs")
    parser.add_argument("--metal-probe", action="store_true", help="register the staged Metal probe and plugin")
    args = parser.parse_args()
    if args.mach_probe and not (Path("macos-root") / MACH_PROBE).is_file():
        parser.error(f"build macos-root/{MACH_PROBE} before installing the probe jobs")
    if args.metal_probe:
        root = Path("macos-root")
        if not (root / METAL_PROBE).is_file():
            parser.error(f"stage macos-root/{METAL_PROBE} before enabling the Metal probe")
        if not (root / METAL_PLUGIN).is_file() and not (
            args.session and (root / DATA_VOLUME / METAL_PLUGIN).is_file()
        ):
            parser.error(f"stage macos-root/{DATA_VOLUME}/{METAL_PLUGIN} before enabling the Metal probe")
    try:
        system_image, cryptex_image = restore_images(args.ipsw)
    except (OSError, zipfile.BadZipFile, KeyError, ValueError) as error:
        parser.error(str(error))
    prepare_root(BINARIES + SESSION_BINARIES if args.session else BINARIES,
                 args.session, args.mach_probe, args.metal_probe,
                 system_image=system_image, cryptex_image=cryptex_image)
    prepare_cache(cryptex_image)
