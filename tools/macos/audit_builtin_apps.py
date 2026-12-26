#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Audit built-in apps against 26B131 feature probes and the live kernel filter.

Use --ext4 IMAGE or --root SYSTEM [--app-cryptex APP] [--os-cryptex OS].
The checks are static. An entitlement permits a lookup, it does not prove
that the app calls it. Feature probes can cover optional actions. Missing
global launch jobs may have other providers (e.g. per-process XPC).
No guest programs are executed. No writable user volume is searched.
"""
import argparse
from collections import Counter, defaultdict
from concurrent.futures import ThreadPoolExecutor
import json
from pathlib import Path
import plistlib
import re
import struct
import subprocess
from xml.parsers.expat import ExpatError

from audit_builtin_services import Firmware, PROFILES, audit, bundle, system_path


def unpack(data, fmt, offset):
    if offset < 0 or offset + struct.calcsize(fmt) > len(data):
        raise ValueError("truncated")
    return struct.unpack_from(fmt, data, offset)


def arm64(data):
    """Select a native 64-bit ARM slice. Reject a foreign or malformed file."""
    if data[:4] in (b"\xca\xfe\xba\xbe", b"\xca\xfe\xba\xbf"):
        fmt = ">IIIII" if data[3] == 0xbe else ">IIQQII"
        count, = unpack(data, ">I", 4)
        for i in range(count):
            cpu, subtype, offset, size, *_ = unpack(data, fmt, 8 + i * struct.calcsize(fmt))
            if cpu == 0x100000c:
                if size > len(data) - offset:
                    raise ValueError("truncated")
                data = data[offset:offset + size]
                break
        else:
            raise ValueError("no-arm64")
    magic, cpu, subtype, kind, ncmds, length = unpack(data, "<6I", 0)
    if magic != 0xfeedfacf or cpu != 0x100000c or kind != 2:
        raise ValueError("not-arm64-executable")
    if 32 + length > len(data):
        raise ValueError("bad-load-commands")
    return data, ncmds, 32 + length


def lookup_names(signature):
    # Inspect only the XML entitlements slot, not certificates or signatures.
    magic, length, count = unpack(signature, ">3I", 0)
    if magic != 0xfade0cc0 or length > len(signature) or count * 8 + 12 > length:
        raise ValueError("bad-signature-header")
    for i in range(count):
        slot, offset = unpack(signature, ">2I", 12 + i * 8)
        if slot != 5:
            continue
        marker, total = unpack(signature, ">2I", offset)
        if marker != 0xfade7171 or total < 8 or offset + total > length:
            raise ValueError("bad-xml-slot")
        try:
            attrs = plistlib.loads(bytes(signature[offset + 8:offset + total]))
        except (plistlib.InvalidFileException, ValueError, ExpatError) as exc:
            raise ValueError("bad-entitlements") from exc
        if not isinstance(attrs, dict):
            raise ValueError("bad-entitlements")
        names = attrs.get("com.apple.security.temporary-exception.mach-lookup.global-name", [])
        if isinstance(names, str):
            names = [names]
        if not isinstance(names, list) or not all(isinstance(name, str) for name in names):
            raise ValueError("bad-lookup-array")
        return "xml", sorted(set(names))
    return "no-xml-slot", []


def inspect_program(data):
    binary, ncmds, limit = arm64(memoryview(data))
    start = 32
    libs = []
    state, names = "no-signature-command", []
    for i in range(ncmds):
        cmd, size = unpack(binary, "<II", start)
        if size < 8 or start + size > limit:
            raise ValueError("bad-command-size")
        if cmd == 0x1d:  # LC_CODE_SIGNATURE
            offset, length = unpack(binary[start:start + size], "<II", 8)
            if offset + length > len(binary):
                raise ValueError("bad-signature-size")
            state, names = lookup_names(binary[offset:offset + length])
        if cmd in (0xc, 0x80000018, 0x8000001f, 0x80000023):
            offset, = unpack(binary[start:start + size], "<I", 8)
            if not 24 <= offset < size:
                raise ValueError("bad-dylib-name")
            raw = bytes(binary[start + offset:start + size]).split(b"\0", 1)[0]
            libs.append({"path": raw.decode("utf-8", "replace"), "weak": cmd == 0x80000018})
        start += size
    if start != limit:
        raise ValueError("bad-load-commands")
    return {"arm64": "present", "xml_entitlements": state, "declared_lookups": names,
            "direct_libraries": libs}


def evidence(fs, app):
    path = app["path"] + "/Contents/XPCServices"
    helpers = [bundle(fs, path + "/" + name) for name in fs.names(path, ".xpc")]
    info = {"bundled_xpc": helpers, "arm64": "uninspected", "declared_lookups": []}
    if app["file"] != "executable" or not system_path(app["program"]):
        return info
    source = fs.source(app["program"])
    if not source:
        return info
    maximum = 128 * 1024 * 1024
    if fs.ext4:
        meta = fs.debug("stat", source).decode()
        length = re.search(r"\bSize:\s+(\d+)", meta)
        if not length or "Type: regular" not in meta or int(length[1]) > maximum:
            return info
        data = fs.debug("cat", source)
    else:
        if source.is_symlink() or not source.is_file() or source.stat().st_size > maximum:
            return info
        data = source.read_bytes()
    try:
        info.update(inspect_program(data))
    except ValueError as exc:
        info["arm64"] = "unconfirmed"
        info["inspection_error"] = str(exc)
    return info


# Per-feature probes are hypotheses for regression testing. They include
# optional features and indirect framework clients. Exact Apple label and
# Mach port suffixes follow the 26B131 manifests. Only the ARM64 XML field
# above is treated as evidence of a declared lookup.
A, D = "LaunchAgents", "LaunchDaemons"


def agent(label, port=None):
    return A, "com.apple." + label, "com.apple." + (port or label)


def daemon(label, port=None):
    return D, "com.apple." + label, "com.apple." + (port or label)


AUDIO = daemon("audio.coreaudiod")
CAMERA = daemon("cameracaptured")
CLOUD = agent("cloudd")
DISPLAY = daemon("WindowServer", "windowserver")
PASTE = agent("pboard", "pasteboard.1")
TCC = agent("tccd")
CALL = agent("telephonyutilities.callservicesd", "callkit.service")
LOCATION = agent("CoreLocationAgent", "CoreLocation.agent")
LINKS = agent("synapse.contentlinkingd", "synapse.DocumentWorkflowsService")
AUTH = agent("akd", "ak.auth.xpc")
MODEL = daemon("modelmanagerd", "modelmanager")
MEDIA = daemon("mediaremoted", "mediaremoted.xpc")
VERSIONS = daemon("revisiond")
EVENTS = daemon("coreservices.appleevents")
FEATURES = {
    "AppStore": ("Storefront and downloads. Purchases require an Apple Account and network.",
                 AUTH, agent("appstoreagent", "appstoreagent.xpc"), daemon("appstored", "appstored.xpc")),
    "apps.launcher": ("Launchpad and opening another app.", agent("Dock.agent", "dock.launchpad"), agent("lsd", "lsd.open")),
    "Automator": ("Workflows may require Automation consent.", EVENTS, TCC),
    "iBooksX": ("Local library. Store downloads need network and possibly an account.",
                agent("bookdatastored", "iBooks.BookDataStoreService"), agent("bookassetd", "ibooks.BLService")),
    "calculator": ("Copy a result. Managed settings are optional policy lookups.", PASTE, agent("ManagedSettingsAgent")),
    "iCal": ("Calendar database and invitations. Remote calendars need a configured account.",
             agent("calaccessd", "CalendarAgent"), agent("communicationtrustd", "communicationtrustd.service")),
    "Chess": ("Local play and optional Game Center. Online matches need an account.", DISPLAY,
              agent("GamePolicyAgent", "GamePolicyAgent.daemon"), agent("gamed")),
    "clock": ("Timers and alarms. Delivery in the background needs a separate test.",
              agent("mobiletimerd", "MobileTimer.timerserver"), agent("mobiletimerd", "MobileTimer.alarmserver")),
    "AddressBook": ("Local contacts. Sync needs an account.",
                    agent("contactsd", "contactsd.persistence"), agent("AddressBook.abd")),
    "Dictionary": ("Dictionary downloads need network. Installed dictionaries can be local.", daemon("mobileassetd")),
    "FaceTime": ("Calling needs activation, network, microphone and optional camera.", CALL, agent("CallHistoryPluginHelper"), CAMERA, AUDIO),
    "findmy": ("Find My needs account, network, consent and compatible devices.",
               agent("findmy.findmylocateagent", "findmy.findmylocate.locationservice"), daemon("findmymacd"), LOCATION),
    "FontBook": ("Preview and validate a font.", agent("ATS.FontValidator"), agent("FontWorker")),
    "freeform": ("Local board and links. Collaboration needs iCloud.", LINKS, CLOUD),
    "games": ("Game Center needs Apple Account. Controllers require input support.",
              agent("gamed"), daemon("GameController.gamecontrollerd", "GameController.gamecontrollerd.app")),
    "Home": ("HomeKit requires an account and paired accessories.", agent("homed", "homekit.xpc")),
    "Image_Capture": ("Acquisition requires a connected scanner or camera.", agent("icdd")),
    "GenerativePlaygroundApp": ("Generation needs supported hardware, region and installed models.",
                                agent("imageplaygroundd", "imageplaygroundd.onDemandImageRequesterService"), MODEL),
    "journal": ("Local entries. Model-based suggestions and iCloud are additional features.", MODEL, CLOUD),
    "mail": ("Mailbox updates require configured account and network.", agent("email.maild"), agent("accountsd", "accountsd.accountmanager")),
    "Maps": ("Map data needs network. Positioning needs permission and location support. Sync is optional.",
             LOCATION, daemon("locationd", "locationd.desktop.registration"), agent("uikitsystemapp", "frontboard.systemappservices"),
             agent("geoanalyticsd"), agent("syncdefaultsd", "kvsd"),
             *(agent("Maps.mapssyncd", "Maps.MapsSync." + e) for e in ("cache", "service", "store", "xpc"))),
    "MobileSMS": ("Messages requires account activation and network. Push delivery is separate.",
                  agent("imagent", "imagent.desktop.auth"), agent("identityservicesd", "identityservicesd.nsxpc.auth"), daemon("apsd")),
    "exposelauncher": ("Spaces and window switching require a working Dock.", agent("Dock.agent", "dock.spaces"), DISPLAY),
    "Music": ("Local playback. Streaming needs account, network and media rights.",
              agent("AMPLibraryAgent", "amp.library"), agent("AMPSystemPlayerAgent", "amp.SystemPlayer"), AUDIO, MEDIA),
    "news": ("Feeds need a supported region and network. Premium content needs subscription.", agent("newsd", "newsd.feed")),
    "Notes": ("Local notes and links. Exchange and iCloud are optional.", LINKS, agent("notes.exchangenotesd"), CLOUD),
    "Passwords": ("Keychain access needs user authentication. Sync needs account.", agent("secd", "securityd.xpc"), agent("CoreAuthentication.agent")),
    "mobilephone": ("Calls require a compatible paired phone and network.", CALL, agent("CallHistoryPluginHelper"),
                    agent("callhistoryd", "callhistoryd.service")),
    "PhotoBooth": ("Capture requires camera input and consent.", CAMERA, TCC),
    "Photos": ("Local library and optional iCloud Photos.", agent("photolibraryd", "photos.service"), agent("cloudphotod")),
    "podcasts": ("Audio and remote controls. Feeds need network.", AUDIO, MEDIA, agent("nsurlsessiond")),
    "Preview": ("Opening documents, adding links and optional version history.", LINKS, daemon("FileCoordination"), VERSIONS),
    "QuickTimePlayerX": ("Playback. Screen recording requires separate consent.", AUDIO, agent("replayd"), TCC),
    "reminders": ("Local reminders and notification delivery. Sync needs an account.",
                  agent("remindd"), agent("usernotificationsd", "usernotifications.coreservice")),
    "shortcuts": ("Automation may require per-action permission.", agent("linkd", "linkd.registry"), agent("siriactionsd", "siriactionsd.xpc")),
    "campo": ("Siri AI needs supported locale and models. Remote requests need network.", agent("campo"), MODEL, agent("assistantd", "assistant.client")),
    "siri.launcher": ("Voice input requires microphone and consent. Siri needs configured services.", agent("Siri.agent", "siri.invoke"), agent("assistantd", "assistant.client")),
    "Stickies": ("Paste and spell checking.", PASTE, agent("applespell")),
    "stocks": ("Quotes and news need network. Region restrictions may apply.", agent("nsurlsessiond"), agent("newsd", "newsd.feed")),
    "systempreferences": ("Extension discovery. Account and hardware panes require separate probes.",
                          agent("pluginkit.pkd"), agent("linkd", "linkd.registry"), AUTH),
    "TV": ("Watchlist and remote controls. Streaming needs account, rights and network.", agent("watchlistd", "watchlistd.xpc"), AUDIO, MEDIA),
    "TextEdit": ("Open and save a local document. Version history is optional.", daemon("FileCoordination"), VERSIONS),
    "backup.launcher": ("Time Machine requires a configured backup destination.", daemon("backupd", "backupd.session.xpc")),
    "helpviewer": ("Tips and online help may need network.", agent("tipsd"), agent("helpd")),
    "VoiceMemos": ("Recording requires microphone and consent.", agent("voicememod", "voicememod.xpc"), AUDIO, TCC),
    "weather": ("Forecast needs network. Current position needs location consent.", agent("weatherd", "weatherd.weatherkit"), LOCATION),
    "ScreenContinuity": ("Mirroring requires a paired, compatible iPhone, account and wireless radios.",
                         agent("ensemble"), agent("rapportd", "RemoteDisplay"), agent("mediacontinuityd", "mediacontinuitykit.coex")),
    "ActivityMonitor": ("Sampling and process listing require real task accounting.", daemon("sysmond")),
    "airport.airportutility": ("Needs Wi-Fi and an AirPort station.", daemon("airportd", "corewlan-xpc")),
    "audio.AudioMIDISetup": ("Hardware enumeration requires real or virtual audio and MIDI devices.", AUDIO, agent("midiserver")),
    "BluetoothFileExchange": ("Transfer needs a Bluetooth controller and peer. The UI helper is separate.",
                              daemon("bluetoothd", "bluetooth.xpc"), daemon("BluetoothUIService")),
    "ColorSyncUtility": ("ICC profile and display support.", daemon("colorsyncd")),
    "Console": ("Log access depends on permissions.", daemon("logd", "logd.realtime"), daemon("diagnosticd")),
    "DigitalColorMeter": ("Sampling requires access to display pixels.", daemon("WindowServer", "CoreDisplay.master"), TCC),
    "DiskUtility": ("Volume inspection needs a supported virtual disk. No write test.",
                    daemon("storagekitd"), daemon("diskarbitrationd", "DiskArbitration.diskarbitrationd")),
    "grapher": ("Local graph rendering and copying.", DISPLAY, PASTE),
    "Magnifier": ("Capture requires camera and accessibility support.", CAMERA, agent("accessibility.AXVisualSupportAgent")),
    "MigrateAssistant": ("Requires a migration source, admin rights and a supported target. Do not import data.",
                         daemon("installandsetup.systemmigrationd", "installandsetup.systemmigrationd.SelectSource")),
    "printcenter": ("Printing needs a configured printer and spooler.", agent("printtool.agent"), daemon("printtool.daemon")),
    "ScreenSharing": ("A remote peer and consent are required. Local server availability is separate from the client.",
                      agent("screensharing.agent"), daemon("RFBEventHelper"), daemon("screensharing", "screensharing.server")),
    "screenshot.launcher": ("Capture and recording require WindowServer and suitable permissions.", agent("screencaptureui.agent", "screencaptureui"), DISPLAY),
    "ScriptEditor2": ("Apple events need Automation consent for other applications.", EVENTS, TCC),
    "SystemProfiler": ("Reported hardware depends on virtual device support.", agent("systemprofiler")),
    "Terminal": ("Local shell needs a PTY and login shell. Pasteboard access is optional.", PASTE),
    "VoiceOverUtility": ("Spoken feedback needs accessibility, voice assets and audio.", agent("VoiceOver", "VoiceOver.startup"), agent("speech.synthesisserver", "speech.synthesis.ScreenReaderPort"), AUDIO),
    "Safari": ("Browsing requires WebKit subprocesses, network and TLS. History and safe browsing are separate.",
               agent("Safari.History", "Safari.History.Service"), agent("Safari.SafeBrowsing.Service"), agent("webprivacyd")),
}
EXTRA_PROGRAMS = {
    # The unmodified launchd manifest points at a flat path. Keep that
    # discrepancy in the provider checks, and audit the real image too.
    "BluetoothFileExchange": ("/System/Library/CoreServices/BluetoothUIService.app/"
                              "Contents/MacOS/BluetoothUIService",),
    "Maps": ("/System/Library/PrivateFrameworks/GeoServices.framework/Versions/A/XPCServices/"
             "com.apple.geod.xpc/Contents/MacOS/com.apple.geod",),
    "Terminal": ("/usr/bin/login", "/bin/zsh"),
}


def catalog_matches(requests):
    """Check the actual endpoint parser with the calling image path.

    A match is only one gate. The live session, queue and memory budget
    are unknown to a static audit. An unmatched endpoint may launch normally.
    """
    import os
    import tempfile
    from audit_builtin_services import KERNEL
    source = r"""
#include "mac_pane_dependency.h"
#include <iostream>
#include <string>
int main() {
    using namespace idroid::pane_dependency;
    std::string path, port;
    while (std::getline(std::cin, path) && std::getline(std::cin, port)) {
        auto k = endpoint(reinterpret_cast<const uint8_t*>(port.c_str()), port.size()+1, true, path);
        if (app_path(path) && matches_client(k, true)) std::cout << catalog[k].label;
        std::cout << '\n';
    }
}
"""
    payload = "".join(path + "\n" + port + "\n" for path, port in requests)
    with tempfile.TemporaryDirectory(prefix="iharmony-endpoints-") as folder:
        helper = Path(folder) / "endpoints"
        subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-I", str(KERNEL),
                        "-x", "c++", "-", "-o", str(helper)], text=True, input=source, check=True)
        labels = subprocess.run([helper], text=True, input=payload, check=True,
                                stdout=subprocess.PIPE).stdout.splitlines()
    if len(labels) != len(requests):
        raise ValueError("unexpected endpoint parser output")
    return {pair: label for pair, label in zip(requests, labels) if label}


def provider(job):
    issues = []
    if job["file"] != "executable":
        issues.append("program-" + job["file"])
    if job["disabled"] is True:
        issues.append("disabled-in-plist")
    elif job["disabled"] not in (False, None):
        issues.append("conditional")
    if job.get("manifest_warning"):
        issues.append("manifest-warning")
    return {**job, "issues": issues,
            "eligible_in": [p for p in PROFILES if not issues and job["visible"][p]],
            "hidden_in": [p for p in PROFILES if not job["visible"][p]]}


def create_matrix(fs, report, apps):
    providers = {}
    jobs, endpoints = defaultdict(list), defaultdict(list)
    for row in report["jobs"]:
        name = row["domain"] + "/" + row["plist"]
        providers[name] = provider(row)
        jobs[row["domain"], row["label"]].append(name)
        for port in row["mach_services"]:
            endpoints[port].append(name)
    matrix, requests, seen = [], set(), set()
    for app in apps:
        code = app["identifier"]
        key = code.removeprefix("com.apple.") if isinstance(code, str) and code.startswith("com.apple.") else ""
        scope, *probes = FEATURES.get(key, ("Unmapped application. Review manually.",))
        if key in FEATURES:
            seen.add(key)
        checks = []
        for domain, label, port in probes:
            expected = jobs.get((domain, label), [])
            found = [j for j in expected if j in endpoints.get(port, [])]
            checks.append({"source": "feature-probe", "domain": domain, "label": label, "endpoint": port,
                           "providers": found, "expected_jobs": expected,
                           "issues": [] if found else ["missing-endpoint" if expected else "missing-job"]})
        for port in app["declared_lookups"]:
            found = endpoints.get(port, [])
            checks.append({"source": "xml-lookup", "endpoint": port, "providers": found,
                           "issues": [] if found else ["no-global-provider-match"]})
        for check in checks:
            if app["program"] and not any(c in check["endpoint"] for c in "\n\r\0"):
                requests.add((app["program"], check["endpoint"]))
            check["by_profile"] = {}
            for p in PROFILES:
                rows = [providers[name] for name in check["providers"]]
                if not rows:
                    state = "unresolved"
                elif any(p in r["eligible_in"] for r in rows):
                    state = "eligible"
                elif any(r["visible"][p] for r in rows):
                    state = "visible-with-issues"
                else:
                    state = "hidden"
                check["by_profile"][p] = state
        matrix.append({**app, "feature_scope": scope, "mapped": bool(probes), "checks": checks,
                       "extra_programs": [fs.program(path) for path in EXTRA_PROGRAMS.get(key, ())],
                       "runtime": "unverified"})
    matches = catalog_matches(sorted(requests))
    counts = {}
    for app in matrix:
        for check in app["checks"]:
            check["kernel_client_match"] = matches.get((app["program"], check["endpoint"]))
    for source in ("feature-probe", "xml-lookup"):
        checks = [c for app in matrix for c in app["checks"] if c["source"] == source]
        counts[source] = {"count": len(checks), "kernel_client_matches": sum(bool(c["kernel_client_match"]) for c in checks),
                          "by_profile": {p: dict(Counter(c["by_profile"][p] for c in checks)) for p in PROFILES}}
    helpers = [item for app in matrix for item in app["bundled_xpc"]]
    summary = {"firmware": report["summary"], "mapped": sum(app["mapped"] for app in matrix),
               "expected_apps_not_found": sorted("com.apple." + k for k in FEATURES.keys() - seen),
               "unmapped": [app["path"] for app in matrix if not app["mapped"]],
               "app_files": dict(Counter(app["file"] for app in matrix)),
               "arm64": dict(Counter(app["arm64"] for app in matrix)),
               "xml_entitlements": dict(Counter(app.get("xml_entitlements", "unknown") for app in matrix)),
               "apps_with_xml_lookups": sum(bool(app["declared_lookups"]) for app in matrix),
               "bundled_xpc_files": dict(Counter(item["file"] for item in helpers)),
               "extra_files": dict(Counter(item["file"] for app in matrix for item in app["extra_programs"])),
               "checks": counts, "runtime": "unverified"}
    return {"summary": summary, "limitations": [
        "A feature probe can cover optional functionality. It is not proof of a launch requirement.",
        "XML checks count distinct names per app in one ARM64 slice. DER-only permissions are not decoded.",
        "No global provider match can mean a private framework, an implicit service, an alias or an absent provider.",
        "Eligible means at least one matching visible provider without observed file or manifest issues.",
        "Provider entries retain launch conditions. Neither eligibility nor the kernel client match proves that launchd started a job.",
        "Kernel client match checks the iKernel endpoint and caller image only. Queue, task, session and memory gates remain untested.",
        "Direct libraries are load commands, not a dyld shared cache or transitive dependency validation.",
        "No account, hardware, network, application window or IPC result was tested."
    ], "applications": matrix, "providers": providers}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--root", type=Path)
    source.add_argument("--ext4", type=Path)
    parser.add_argument("--app-cryptex", type=Path)
    parser.add_argument("--os-cryptex", type=Path)
    parser.add_argument("--json", required=True, type=Path)
    args = parser.parse_args()
    if args.ext4 and (args.app_cryptex or args.os_cryptex):
        parser.error("separate cryptex paths need --root")
    try:
        fs = Firmware(args.root, args.app_cryptex, args.os_cryptex, args.ext4)
        report = audit(fs)
        with ThreadPoolExecutor(max_workers=3) as pool:
            apps = list(pool.map(lambda app: {**app, **evidence(fs, app)}, report["applications"]))
        result = create_matrix(fs, report, apps)
        args.json.write_text(json.dumps(result, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")
    except (OSError, ValueError, subprocess.SubprocessError) as exc:
        parser.error(str(exc))
    print(json.dumps(result["summary"], indent=2))


if __name__ == "__main__":
    main()
