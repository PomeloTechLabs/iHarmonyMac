#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Inspect macOS firmware, without mounting an image or reading a user volume.

python3 tools/macos/audit_builtin_services.py --root /path/to/system --json report.json
python3 tools/macos/audit_builtin_services.py --ext4 full-restore-26B131.ext4 --json -

--root contains System/Library. Supply separate --app-cryptex and --os-cryptex
directories for a split restore. --ext4 expects debugfs and /System, /AppCryptex
and /Cryptex inside the image. A C++20 host compiler evaluates iKernel's actual
launchd directory filter. An eligible check has a visible plist, the requested
Mach endpoint and an executable with no reported issue. This does not establish
launch, IPC or login. Counts are per domain, provider and endpoint.
"""
import argparse
from collections import Counter
from concurrent.futures import ThreadPoolExecutor
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import plistlib
import posixpath
import re
import stat
import subprocess
import tempfile
from xml.parsers.expat import ExpatError


KERNEL = Path(__file__).resolve().parents[2] / "kernel"
PROFILES = ("standard", "local", "local_static", "local_push", "local_extended")
APP = "/System/Cryptexes/App"
DOMAINS = ("LaunchAgents", "LaunchDaemons")
# Selected client interfaces from the original 26B131 plists. These are
# configuration checks, not an assertion about every runtime dependency.
CHECKS = {
    "apple_account": [
        ("LaunchAgents", "accountsd", "accountsd.accountmanager"),
        ("LaunchAgents", "akd", "ak.auth.xpc"),
        ("LaunchDaemons", "akd", "ak.auth.xpc"),
        ("LaunchAgents", "akd", "ak.anisette.xpc"),
        ("LaunchDaemons", "akd", "ak.anisette.xpc"),
        ("LaunchAgents", "akd", "ak.authorizationservices.xpc"),
        ("LaunchAgents", "akd", "ak.signinwithapple.xpc"),
        ("LaunchAgents", "cdpd", "cdp.daemon"),
        ("LaunchAgents", "followupd", "corefollowup.agent"),
        ("LaunchAgents", "ctkd", "ctkd.token-client"),
        ("LaunchDaemons", "ctkd", "ctkd.token-client"),
        ("LaunchDaemons", "ctkd", "ctkd.slot-client"),
        ("LaunchDaemons", "ctkd", "ctkd.slot-registry"),
        ("LaunchDaemons", "adid", "adid"),
        ("LaunchAgents", "ak.auth.authKitUIMacService", "ak.auth.authKitUIMacService"),
        ("LaunchAgents", "appleaccountd", "aa.accountService.xpc"),
        ("LaunchAgents", "appleidsetupd", "appleidsetupd.setup.xpc"),
    ],
    "local_authentication": [
        ("LaunchAgents", "CoreAuthentication.agent", "CoreAuthentication.agent"),
        ("LaunchDaemons", "CoreAuthentication.daemon", "CoreAuthentication.daemon"),
        ("LaunchDaemons", "biometrickitd", "biometrickitd"),
    ],
    "icloud": [
        ("LaunchAgents", "cloudd", "cloudd"),
        ("LaunchDaemons", "cloudd", "cloudd.system"),
        ("LaunchAgents", "bird", "bird"),
        ("LaunchAgents", "syncdefaultsd", "kvsd"),
    ],
    "photos": [
        ("LaunchAgents", "photolibraryd", "photos.service"),
        ("LaunchAgents", "cloudphotod", "cloudphotod"),
    ],
    "messages": [
        ("LaunchAgents", "identityservicesd", "identityservicesd.nsxpc.auth"),
        ("LaunchAgents", "imagent", "imagent.desktop.auth"),
    ],
    "push": [("LaunchDaemons", "apsd", "apsd")],
    "web_auth": [
        ("LaunchAgents", "swcd", "SharedWebCredentials"),
        ("LaunchAgents", "AuthenticationServicesCore.AuthenticationServicesAgent",
         "AuthenticationServicesCore.AuthenticationServicesAgent"),
    ],
    "app_store": [
        ("LaunchAgents", "commerce", "commerce"),
        ("LaunchAgents", "amsaccountsd", "xpc.amsaccountsd"),
        ("LaunchAgents", "amsengagementd", "xpc.amsengagementd"),
        ("LaunchAgents", "appstoreagent", "appstoreagent.xpc"),
        ("LaunchAgents", "appstorecomponentsd", "appstorecomponentsd.xpc"),
        ("LaunchDaemons", "appstored", "appstored.xpc"),
    ],
    "web_browsing": [
        ("LaunchAgents", "webprivacyd", "webprivacyd"),
        ("LaunchAgents", "Safari.SafeBrowsing.Service", "Safari.SafeBrowsing.Service"),
        ("LaunchAgents", "webkit.webpushd", "webkit.webpushd.service"),
    ],
    "single_sign_on": [
        ("LaunchDaemons", "GSSCred", "GSSCred"),
        ("LaunchAgents", "AppSSOAgent", "AppSSO.service-xpc"),
        ("LaunchDaemons", "AppSSODaemon", "PlatformSSO.daemon-xpc"),
    ],
    "shortcuts": [
        ("LaunchAgents", "linkd", "linkd.application-service"),
        ("LaunchAgents", "linkd", "linkd.registry"),
        ("LaunchAgents", "siriactionsd", "siriactionsd.xpc"),
        ("LaunchAgents", "siriactionsd", "shortcuts.systemshortcutservice.runner"),
        ("LaunchAgents", "siriappintentsd", "private.siriappintentsd.orchestrator"),
    ],
    "games": [
        ("LaunchAgents", "gamed", "gamed"),
        ("LaunchAgents", "GameController.gamecontrolleragentd", "GameController.gamecontrolleragentd"),
        ("LaunchDaemons", "GameController.gamecontrollerd", "GameController.gamecontrollerd.app"),
        ("LaunchAgents", "GamePolicyAgent", "GamePolicyAgent.daemon"),
        ("LaunchDaemons", "gamepolicyd", "gamepolicyd.app"),
    ],
    "media_controls": [
        ("LaunchAgents", "AMPArtworkAgent", "amp.artworkd"),
        ("LaunchAgents", "intelligentroutingd", "intelligentroutingd.xpc.media"),
        ("LaunchDaemons", "mediaremoted", "mediaremoted.xpc"),
        ("LaunchDaemons", "mediaremoted", "mediacontrol.xpc"),
        # Both audio daemons declare this port. Report each provider individually.
        ("LaunchDaemons", "audiomxd", "coremedia.routingcontext.xpc"),
        ("LaunchDaemons", "AirPlayXPCHelper", "coremedia.routingcontext.xpc"),
    ],
    "finder": [
        ("LaunchAgents", "pbs", "pbs.fetch_services"),
        ("LaunchAgents", "scopedbookmarksagent.xpc", "scopedbookmarksagent.xpc"),
        ("LaunchAgents", "coreservices.sharedfilelistd", "coreservices.sharedfilelistd.xpc"),
        ("LaunchDaemons", "coreservices.sharedfilelistd", "coreservices.sharedfilelistd.xpc"),
    ],
    "file_provider": [
        ("LaunchAgents", "FileProvider", "FileProvider"),
        ("LaunchDaemons", "FileCoordination", "FileCoordination"),
        ("LaunchDaemons", "FileCoordination", "FileCoordination.kernel.ipc"),
        ("LaunchDaemons", "FileCoordination", "ProgressReporting"),
    ],
    "document_versions": [("LaunchDaemons", "revisiond", "revisiond")],
    "quicklook": [
        ("LaunchAgents", "quicklook", "quicklook"),
        ("LaunchAgents", "quicklook", "quicklookd.xpc"),
        ("LaunchAgents", "quicklook.ui.helper", "quicklook.ui.helper"),
        ("LaunchAgents", "quicklook.ThumbnailsAgent", "quicklook.ThumbnailsAgent"),
    ],
    "sharing": [
        ("LaunchAgents", "sharingd", "SharingServices"),
        ("LaunchAgents", "sharingd", "sharing.sharesheet"),
        ("LaunchAgents", "sharingd", "sharing.sharesheetrecipients"),
    ],
    "notifications": [
        ("LaunchAgents", "usernoted", "usernoted.notificationcenter"),
        ("LaunchAgents", "usernotificationsd", "usernotifications.coreservice"),
        ("LaunchAgents", "donotdisturbd", "donotdisturb.service"),
        # com.apple.notificationcenterui.plist uses a different launchd label.
        ("LaunchAgents", "notificationcenterui.agent", "notificationcenterui.main"),
        ("LaunchAgents", "UserNotificationCenterAgent", "UNCUserNotificationAgent"),
    ],
    "widgets": [("LaunchAgents", "chronod", "chrono.widgetcenterconnection")],
    "screen-capture": [("LaunchAgents", "replayd", "replayd")],
    "background_tasks": [("LaunchDaemons", "dasd", "duetactivityscheduler")],
}


def system_path(path):
    if path == "/System/Applications":
        return True
    return (isinstance(path, str) and path.startswith(("/System/Library/", "/System/Applications/",
            "/System/Cryptexes/App/", "/System/Cryptexes/OS/", "/usr/", "/bin/", "/sbin/",
            "/System/iOSSupport/System/Library/", "/System/Installation/CDIS/"))
            and not path.startswith("/System/Library/Templates/Data/")
            and not any(c in path for c in '"\\\r\n\t\0')
            and ".." not in PurePosixPath(path).parts and str(PurePosixPath(path)) == path)


class Firmware:
    def __init__(self, root=None, app=None, os_volume=None, ext4=None):
        self.ext4 = ext4
        if ext4:
            self.roots = {"System": Path("/System"), "App": Path("/AppCryptex"), "OS": Path("/Cryptex")}
        else:
            preboot = root / "System/Volumes/Preboot/Cryptexes"
            self.roots = {"System": root.resolve(), "App": app or preboot / "App",
                          "OS": os_volume or preboot / "OS"}

    def source(self, path):
        if not system_path(path):
            raise ValueError("not an immutable system path")
        volume, name = "System", path[1:]
        if name.startswith("System/Cryptexes/"):
            _, _, volume, name = name.split("/", 3)
        base = self.roots[volume]
        candidate = base / name
        if not self.ext4:
            real, top = candidate.resolve(), base.resolve()
            if not real.is_relative_to(top) or not system_path("/" + real.relative_to(top).as_posix()):
                return None
        return candidate

    def debug(self, command, path):
        # debugfs opens the image read-only. Never pass a shell or accept an
        # arbitrary command from the tree. No files are extracted to the host.
        return subprocess.run(["debugfs", "-R", f'{command} "{path}"', str(self.ext4)],
                              capture_output=True, check=True, timeout=15).stdout

    def regular_bytes(self, path, limit):
        source = self.source(path)
        if not source:
            return b""
        if self.ext4:
            info = self.debug("stat", source)
            size = re.search(rb"\bSize:\s+(\d+)", info)
            if b"Type: regular" in info and size and 0 < int(size[1]) <= limit:
                return self.debug("cat", source)
        elif source.is_file() and not source.is_symlink() and 0 < source.stat().st_size <= limit:
            return source.read_bytes()
        return b""

    def names(self, folder, suffix):
        source = self.source(folder)
        if not source:
            return []
        if self.ext4:
            rows = self.debug("ls -p", source).decode().splitlines()
            names = [line.split("/")[5] for line in rows if line.count("/") >= 6]
        else:
            names = [entry.name for entry in source.iterdir()] if source.is_dir() else []
        return sorted(name for name in names if name.endswith(suffix) and system_path(folder + "/" + name))

    def plist(self, path):
        # System/Library/LaunchAgents includes links into the App cryptex.
        # A prepared Harmony transfer can store these links as empty markers.
        for prefix in ("", APP, "/System/Cryptexes/OS") if path.startswith("/System/Library/Launch") else ("",):
            source = self.source(prefix + path)
            if not source:
                continue
            if self.ext4:
                raw = self.debug("cat", source)
            elif source.is_file() and not source.is_symlink() and source.stat().st_size <= 2 << 20:
                raw = source.read_bytes()
            else:
                continue
            if not raw or raw.startswith((b"../", b"/System/")):
                continue
            # 26B131 familycircled has unquoted XML declaration attributes.
            # Inspect its dictionary without rewriting the source or treating
            # this as evidence of launchd accepting the malformed header.
            unusual = raw.startswith(b"<?xml version=1.0 encoding=UTF-8?>") and b"<plist version=1.0>" in raw
            try:
                if unusual:
                    raw = b'<plist version="1.0">' + raw.split(b"<plist version=1.0>", 1)[1]
                doc = plistlib.loads(raw)
                if unusual and isinstance(doc, dict):
                    doc["_audit_header"] = "unquoted-xml"
            except (plistlib.InvalidFileException, ValueError, ExpatError):
                return {}
            return doc if isinstance(doc, dict) else {}
        return {}

    def program(self, path, depth=0):
        # A few Apple plists (e.g. cloudphotod) use a double slash.
        if isinstance(path, str):
            path = re.sub(r"/+", "/", path)
        if not system_path(path):
            return {"program": None, "file": "not-inspected"}
        source = self.source(path)
        state = "missing"
        if source and self.ext4:
            text = self.debug("stat", source).decode()
            mode = re.search(r"Type: regular\s+Mode:\s+([0-7]+)", text)
            if mode and re.search(r"\bSize:\s+[1-9]", text):
                state = "executable" if int(mode[1], 8) & 0o111 else "no-exec-bit"
            elif "Type: symlink" in text:
                state = "link"
                if depth < 8:
                    fast = re.search(r'^Fast link dest: "(.*)"$', text, re.M)
                    target = fast[1] if fast else self.debug("cat", source).decode()
                    resolved = posixpath.normpath(posixpath.join(posixpath.dirname(path), target))
                    if target and system_path(resolved):
                        state = self.program(resolved, depth + 1)["file"]
        elif source and source.is_file():
            info = source.stat()
            if stat.S_ISREG(info.st_mode) and info.st_size:
                state = "executable" if info.st_mode & 0o111 else "no-exec-bit"
        return {"program": path, "file": state}


def compile_helper(source, output):
    subprocess.run([os.environ.get("CXX", "c++"), "-std=c++20", "-I", str(KERNEL),
                    "-x", "c++", "-", "-o", str(output)], text=True, input=source, check=True)


def settings_demand(firmware, events=None):
    """Exercise the runtime projection, independently checking both hashes and full plist trees."""
    cache = "/System/Library/xpc/launchd.plist"
    raw_cache = firmware.regular_bytes(cache, 3 << 20)
    if not raw_cache:
        return {}
    source = r"""
#include "mac_launch_events.h"
#include <iostream>
#include <iterator>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#endif
int main(int argc, char** argv) {
    using namespace idroid::launch_demand;
    namespace events = idroid::launch_events;
    if (argc == 2 && std::string_view(argv[1]) == "--events") {
        std::cout << events::cache_digest << '\n';
        for (const auto& item : events::entries)
            std::cout << item.path << ' ' << item.original << ' ' << item.projected << '\n';
        return 0;
    }
#ifdef _WIN32
    _setmode(_fileno(stdin), _O_BINARY);
    _setmode(_fileno(stdout), _O_BINARY);
#endif
    if (argc == 3 && std::string_view(argv[1]) == "--events") {
        auto verify = [](auto&, auto) { return true; }; // both hashes checked by Python
        std::string bytes(std::istreambuf_iterator<char>(std::cin), {});
        if (std::string_view(argv[2]) == cache.path) {
            if (!events::prepare(bytes, [](auto&) { return true; }, verify)) return 1;
        } else {
            const auto* item = events::find(argv[2]);
            if (!item || !events::project(*item, bytes, verify)) return 1;
        }
        std::cout.write(bytes.data(), bytes.size());
        return 0;
    }
    auto run = [&](const Manifest& item) {
        if (argc == 1) {
            std::cout << item.path << ' ' << item.original << ' ' << item.projected << '\n';
            return;
        }
        if (std::string_view(argv[1]) != item.path) return;
        std::string bytes(std::istreambuf_iterator<char>(std::cin), {});
        // Python verifies the actual bytes crossing both pipe boundaries.
        if (project(item, bytes, [](auto&, auto) { return true; }))
            std::cout.write(bytes.data(), bytes.size());
    };
    run(cache);
    for (const auto& item : providers) run(item);
}
"""
    with tempfile.TemporaryDirectory(prefix="iharmony-demand-") as temp:
        helper = Path(temp) / "project"
        compile_helper(source, helper)
        rows = subprocess.check_output([helper], text=True).splitlines()
        counts = {}
        for row in rows:
            path, original, expected = row.split()
            raw = raw_cache if path == cache else firmware.regular_bytes(path, 16384)
            if hashlib.sha256(raw).hexdigest() != original:
                return {}
            out = subprocess.check_output([helper, path], input=raw)
            if len(out) != len(raw) or hashlib.sha256(out).hexdigest() != expected:
                raise ValueError(f"invalid projection for {path}")
            before, after = plistlib.loads(raw), plistlib.loads(out)
            if path == cache:
                settings_bytes = out
                original_cache, projected_cache = before, after
                continue
            if (before != original_cache["LaunchDaemons"][path] or not before.get("MachServices")
                    or not before.get("LaunchEvents") or before.get("RunAtLoad") or before.get("KeepAlive")):
                raise ValueError(f"unexpected launch conditions for {path}")
            del before["LaunchEvents"]
            if before != after:
                raise ValueError(f"unexpected changes to {path}")
            original_cache["LaunchDaemons"][path] = before
            counts[before["Label"]] = len(before["MachServices"])
        if original_cache != projected_cache:
            raise ValueError("launchd cache does not match standalone projections")
        if events is not None:
            expected, *plans = subprocess.check_output([helper, "--events"], text=True).splitlines()
            files = dict()
            for row in plans:
                path, original, projected = row.split()
                raw = firmware.regular_bytes(path, 64 << 10)
                if hashlib.sha256(raw).hexdigest() != original:
                    return counts  # same fallback to the verified Settings group as the runtime
                if path in files:
                    raise ValueError(f"duplicate event plan for {path}")
                files[path] = (raw, projected)
            for path, (raw, digest) in files.items():
                out = subprocess.check_output([helper, "--events", path], input=raw)
                job = projected_cache["LaunchDaemons"][path]
                if (job != plistlib.loads(raw) or not job.get("MachServices") or not job.get("LaunchEvents")
                        or any(job.get(k) for k in ("RunAtLoad", "KeepAlive", "StartInterval",
                                                   "StartCalendarInterval", "Disabled"))):
                    raise ValueError(f"unexpected launch policy for {path}")
                del job["LaunchEvents"]
                if len(out) != len(raw) or hashlib.sha256(out).hexdigest() != digest or plistlib.loads(out) != job:
                    raise ValueError(f"unexpected event projection for {path}")
            out = subprocess.check_output([helper, "--events", cache], input=settings_bytes)
            if hashlib.sha256(out).hexdigest() != expected or plistlib.loads(out) != projected_cache:
                raise ValueError("event projection cache differs from standalone jobs")
            events.update({p: len(projected_cache["LaunchDaemons"][p]["MachServices"]) for p in files})
        return counts


def visibility(entries, demand_ready=False):
    source = r"""
#include "mac_launch_jobs.h"
#include <iostream>
#include <string>
int main(int argc, char**) {
    using idroid::system_jobs::LaunchProfile;
    const bool demand = argc > 1;
    auto profile = [&](bool local, bool backdrop=false, bool push=false, bool extended=false) {
        return LaunchProfile::prepare([&](std::string_view key) {
            if (key=="MINE_TEST_VIRTUAL_DISPLAY") return true;
            if (key=="MINE_TEST_LOCAL_SERVICES") return local;
            if (key=="MINE_TEST_STATIC_BACKDROP") return backdrop;
            if (key=="MINE_MAC_APPLE_PUSH") return push;
            if (key=="MINE_MAC_APP_SERVICES") return extended;
            return false;
        }, [&] { return demand; });
    };
    const LaunchProfile profiles[] = {profile(false), profile(true), profile(true,true),
                                      profile(true,false,true), profile(true,false,false,true)};
    for (std::string line; std::getline(std::cin,line);) {
        const bool daemon = line[0]=='D';
        const auto file = std::string_view(line).substr(1);
        for (const auto& state : profiles) std::cout << !state.omit(file,daemon);
        std::cout << '\n';
    }
}
"""
    payload = "".join(("D" if domain == "LaunchDaemons" else "A") + name + "\n" for domain, name in entries)
    with tempfile.TemporaryDirectory(prefix="iharmony-policy-") as temp:
        helper = Path(temp) / "policy"
        compile_helper(source, helper)
        args = [helper, "demand"] if demand_ready else [helper]
        rows = subprocess.check_output(args, text=True, input=payload).splitlines()
    if len(rows) != len(entries) or any(len(row) != len(PROFILES) or set(row) - {"0", "1"} for row in rows):
        raise ValueError("unexpected job filter output")
    return [dict(zip(PROFILES, (bit == "1" for bit in row))) for row in rows]


def bundle(firmware, path):
    info = firmware.plist(path + "/Contents/Info.plist")
    attrs = info.get("EXAppExtensionAttributes")
    point = attrs.get("EXExtensionPointIdentifier") if isinstance(attrs, dict) else None
    if path.endswith(".appex") and point != "com.apple.Settings.extension.ui":
        return None
    name = PurePosixPath(path)
    exe = info.get("CFBundleExecutable") or name.stem
    program = path + "/Contents/MacOS/" + exe if isinstance(exe, str) and "/" not in exe else None
    return {"path": path, "identifier": info.get("CFBundleIdentifier"), **firmware.program(program)}


def service(firmware, item):
    domain, name = item
    info = firmware.plist(f"/System/Library/{domain}/{name}")
    args = info.get("ProgramArguments")
    program = info.get("Program") or (args[0] if isinstance(args, list) and args else None)
    if name == "com.apple.jetsamproperties.Mac.plist" and "Version4" in info:
        return {"domain": domain, "plist": name, "kind": "memory-policy"}
    return {"domain": domain, "plist": name, "label": info.get("Label"),
            "manifest_warning": info.get("_audit_header"),
            "mach_services": sorted(info.get("MachServices", {})),
            "run_at_load": info.get("RunAtLoad"), "keep_alive": info.get("KeepAlive"),
            "disabled": info.get("Disabled"), "session": info.get("LimitLoadToSessionType"),
            **firmware.program(program)}


def dependencies(jobs):
    catalog = {(job["domain"], job["label"]): job for job in jobs}
    for group, requests in CHECKS.items():
        for domain, suffix, port in requests:
            label, endpoint = "com.apple." + suffix, "com.apple." + port
            job = catalog.get((domain, label))
            issues = []
            if not job:
                issues.append("missing-job")
            else:
                if endpoint not in job["mach_services"]:
                    issues.append("missing-endpoint")
                if job["file"] != "executable":
                    issues.append("program-" + job["file"])
                if job["disabled"] is True:
                    issues.append("disabled-in-plist")
                elif job["disabled"] not in (False, None):
                    issues.append("conditional")
            yield {"group": group, "domain": domain, "label": label, "endpoint": endpoint,
                   "plist": job["plist"] if job else None, "issues": issues,
                   "hidden_in": [p for p in PROFILES if job and not job["visible"][p]],
                   "eligible_in": [p for p in PROFILES if job and not issues and job["visible"][p]]}


def audit(firmware):
    apps = [folder + "/" + name for folder in ("/System/Applications", "/System/Applications/Utilities",
            APP + "/System/Applications") for name in firmware.names(folder, ".app")]
    folder = "/System/Library/ExtensionKit/Extensions"
    panes = [folder + "/" + name for name in firmware.names(folder, ".appex")]
    entries = [(domain, name) for domain in DOMAINS
               for name in firmware.names("/System/Library/" + domain, ".plist")]
    if not entries:
        raise ValueError("no system jobs found; expected System/Library/LaunchAgents or LaunchDaemons")
    events = {}
    demand = settings_demand(firmware, events)
    flags = visibility(entries, bool(demand))
    with ThreadPoolExecutor(max_workers=6) as pool:
        applications = list(pool.map(lambda p: bundle(firmware, p), apps))
        settings = [row for row in pool.map(lambda p: bundle(firmware, p), panes) if row]
        plists = list(pool.map(lambda item: service(firmware, item), entries))
    for item, visible in zip(plists, flags):
        item["visible"] = visible
    jobs = [item for item in plists if "label" in item]
    other = [item for item in plists if "label" not in item]
    checks = list(dependencies(jobs))
    summary = {"applications": len(apps), "settings_panes": len(settings), "extensions_scanned": len(panes),
               "job_counts": dict(Counter(j["domain"] for j in jobs)), "plists": len(plists),
               "visible_plists": {p: sum(item["visible"][p] for item in plists) for p in PROFILES},
               "invalid_job_manifests": sum(not j["label"] for j in jobs),
               "programs": dict(Counter(j["file"] for j in jobs)),
               "visible_jobs": {p: sum(j["visible"][p] for j in jobs) for p in PROFILES},
               "local_settings_on_demand_mach_services": demand,
               "local_event_projections": len(events),
               "local_event_mach_services": sum(events.values()),
               "dependency_checks": len(checks),
               "checks_with_issues": sum(bool(c["issues"]) for c in checks),
               "eligible_checks": {p: sum(p in c["eligible_in"] for c in checks) for p in PROFILES},
               "runtime": "unverified"}
    return {"summary": summary, "local_events": events, "dependencies": checks, "applications": applications,
            "settings": settings, "jobs": jobs, "other_plists": other}


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--root", type=Path)
    source.add_argument("--ext4", type=Path)
    parser.add_argument("--app-cryptex", type=Path)
    parser.add_argument("--os-cryptex", type=Path)
    parser.add_argument("--json", metavar="FILE", help="full report (- for stdout)")
    args = parser.parse_args()
    if args.ext4 and (args.app_cryptex or args.os_cryptex):
        parser.error("separate cryptex paths need --root")
    try:
        report = audit(Firmware(args.root, args.app_cryptex, args.os_cryptex, args.ext4))
        if args.json:
            data = json.dumps(report, ensure_ascii=False, indent=2) + "\n"
            if args.json == "-":
                print(data, end="")
                return
            Path(args.json).write_text(data, encoding="utf-8")
    except (OSError, ValueError, subprocess.SubprocessError) as error:
        parser.error(str(error))
    print(json.dumps(report["summary"], indent=2))
    for check in report["dependencies"]:
        if check["issues"] or check["hidden_in"]:
            print(check["group"], check["domain"], check["label"], check["endpoint"],
                  "issues", check["issues"], "hidden", check["hidden_in"], "eligible", check["eligible_in"])


if __name__ == "__main__":
    main()
