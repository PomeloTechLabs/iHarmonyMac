# SPDX-License-Identifier: GPL-3.0-or-later
import plistlib
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from audit_builtin_services import Firmware, PROFILES, audit, settings_demand, system_path, visibility


class BuiltinAuditTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.app = self.root / "AppCryptex"

    def write(self, name, plist=None, executable=False):
        path = self.root / name
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_bytes(plistlib.dumps(plist, fmt=plistlib.FMT_BINARY) if plist is not None else b"sample")
        if executable:
            path.chmod(0o755)
        return path

    def test_app_cryptex_and_daemon_domains(self):
        self.write("System/Library/LaunchAgents/com.apple.akd.plist", {
            "Label": "com.apple.akd", "Program": "/usr/libexec/akd",
            "MachServices": {"com.apple.ak.auth.xpc": True}})
        self.write("System/Library/LaunchDaemons/com.apple.akd.plist", {
            "Label": "com.apple.akd", "ProgramArguments": ["/usr/libexec/absent", "-sensitive-option"],
            "MachServices": {"com.apple.ak.anisette.xpc": True}})
        self.write("usr/libexec/akd", executable=True)
        self.write("System/Library/LaunchAgents/com.apple.browser.plist").write_bytes(b"")
        self.write("AppCryptex/System/Library/LaunchAgents/com.apple.browser.plist", {
            "Label": "com.apple.browser", "Program": "/System/Cryptexes/App/usr/libexec/browser"})
        self.write("AppCryptex/usr/libexec/browser", executable=True)
        for folder, name in [("System/Applications", "Mail"), ("System/Applications/Utilities", "Terminal"),
                             ("AppCryptex/System/Applications", "Safari")]:
            app = f"{folder}/{name}.app/Contents"
            self.write(f"{app}/Info.plist", {"CFBundleIdentifier": "com.apple." + name, "CFBundleExecutable": name})
            self.write(f"{app}/MacOS/{name}", executable=True)
        for name, point in [("AppleIDSettings", "com.apple.Settings.extension.ui"), ("Other", "com.apple.unknown")]:
            ext = f"System/Library/ExtensionKit/Extensions/{name}.appex/Contents"
            self.write(f"{ext}/Info.plist", {"CFBundleIdentifier": "com.apple." + name,
                                            "EXAppExtensionAttributes": {"EXExtensionPointIdentifier": point}})
            self.write(f"{ext}/MacOS/{name}", executable=True)
        with patch("audit_builtin_services.visibility", side_effect=lambda rows, ready: [
                {p: domain != "LaunchDaemons" or p == "standard" for p in PROFILES} for domain, _ in rows]):
            result = audit(Firmware(self.root, self.app))
        self.assertEqual(result["summary"]["applications"], 3)
        self.assertEqual(result["summary"]["extensions_scanned"], 2)
        self.assertEqual(result["summary"]["settings_panes"], 1)
        self.assertEqual(result["summary"]["programs"], {"executable": 2, "missing": 1})
        self.assertTrue(all(a["file"] == "executable" for a in result["applications"] + result["settings"]))
        checks = {(j["domain"], j["endpoint"]): j for j in result["dependencies"] if j["label"] == "com.apple.akd"}
        auth, anisette = "com.apple.ak.auth.xpc", "com.apple.ak.anisette.xpc"
        self.assertEqual(checks["LaunchAgents", auth]["issues"], [])
        self.assertEqual(checks["LaunchAgents", anisette]["issues"], ["missing-endpoint"])
        self.assertEqual(checks["LaunchDaemons", auth]["issues"], ["missing-endpoint", "program-missing"])
        self.assertEqual(checks["LaunchDaemons", anisette]["issues"], ["program-missing"])
        self.assertEqual(checks["LaunchDaemons", auth]["hidden_in"], [p for p in PROFILES if p != "standard"])
        self.assertEqual(checks["LaunchDaemons", anisette]["eligible_in"], [])
        self.assertEqual(checks["LaunchAgents", auth]["eligible_in"], list(PROFILES))
        for port in ("com.apple.ak.authorizationservices.xpc", "com.apple.ak.signinwithapple.xpc"):
            self.assertIn(("LaunchAgents", port), checks)
            self.assertNotIn(("LaunchDaemons", port), checks)
        self.assertNotIn("-sensitive-option", str(result))

    def test_no_user_volume(self):
        for path in ("/Users/x/app", "/System/Volumes/Data/bin/x", "/System/Library/../../Users",
                     "/System/Library/Templates/Data/usr", '/usr/bin/some"command', "/usr/bin/fake\nname"):
            self.assertFalse(system_path(path))
        self.write("System/Volumes/Data/Library/LaunchAgents/com.apple.test.plist", {"Label": "private-user-marker"})
        self.write("System/Library/LaunchAgents/com.apple.service.plist", {"Label": "com.apple.service",
                                                                       "Program": "/Users/private-user-marker/tool"})
        linked = self.root / "System/Library/LaunchAgents/com.apple.test.plist"
        linked.symlink_to("../../Volumes/Data/Library/LaunchAgents/com.apple.test.plist")
        self.assertEqual(Firmware(self.root).plist("/System/Library/LaunchAgents/com.apple.test.plist"), {})
        with patch("audit_builtin_services.visibility", return_value=[dict.fromkeys(PROFILES, True)] * 2):
            report = audit(Firmware(self.root))
        self.assertNotIn("private-user-marker", str(report))
        self.assertEqual(report["summary"]["invalid_job_manifests"], 1)

    def test_ext4_read_only_and_program_size(self):
        fs = Firmware(ext4=Path("restore.ext4"))
        with patch("audit_builtin_services.subprocess.run") as call:
            call.return_value.stdout = b"Inode: 1234 Type: regular Mode: 0755\nUser: 0 Size: 10\n"
            self.assertEqual(fs.program("/System/Cryptexes/App/usr/libexec/browser")["file"], "executable")
            self.assertEqual(call.call_args.args[0], [
                "debugfs", "-R", 'stat "/AppCryptex/usr/libexec/browser"', "restore.ext4"])
            call.return_value.stdout = b"Inode: 1234 Type: regular Mode: 0755\nUser: 0 Size: 0\n"
            self.assertEqual(fs.program("/usr/libexec/zero")["file"], "missing")
            call.return_value.stdout = b""
            self.assertEqual(fs.program("/usr/libexec/absent")["file"], "missing")

    def test_system_alias_and_non_job_configuration(self):
        fs = Firmware(ext4=Path("restore.ext4"))
        with patch.object(fs, "debug", side_effect=[
                b'Inode: 1 Type: symlink Mode: 0777\nFast link dest: "../sbin/service"\n',
                b"Inode: 2 Type: regular Mode: 0755\nUser: 0 Size: 10\n"]) as spy:
            self.assertEqual(fs.program("/usr/bin//alias")["file"], "executable")
            self.assertEqual(str(spy.call_args.args[1]), "/System/usr/sbin/service")
        self.write("System/Library/LaunchDaemons/com.apple.jetsamproperties.Mac.plist", {"Version4": {}})
        with patch("audit_builtin_services.visibility", return_value=[dict.fromkeys(PROFILES, True)]):
            report = audit(Firmware(self.root))
        self.assertEqual(report["jobs"], [])
        self.assertEqual(len(report["other_plists"]), 1)

    def test_apple_push_is_opt_in(self):
        apsd, ids, unrelated = visibility([
            ("LaunchDaemons", "com.apple.apsd.plist"),
            ("LaunchAgents", "com.apple.identityservicesd.plist"),
            ("LaunchDaemons", "com.apple.backupd.plist"),
        ])
        self.assertEqual(apsd, {p: p == "local_push" for p in PROFILES})
        self.assertEqual(ids, {p: True for p in PROFILES})
        self.assertFalse(any(unrelated.values()))

    def test_settings_requires_verified_snapshots(self):
        firmware = Firmware(self.root)
        self.assertEqual(settings_demand(firmware), {})
        cache = self.write("System/Library/xpc/launchd.plist", {"LaunchDaemons": {}})
        self.assertEqual(settings_demand(firmware), {})
        self.assertEqual(firmware.regular_bytes("/System/Library/xpc/launchd.plist", 1), b"")
        cache.rename(cache.with_suffix(".orig"))
        cache.symlink_to("launchd.orig")
        self.assertEqual(firmware.regular_bytes("/System/Library/xpc/launchd.plist", 1000), b"")
        entries = [("LaunchAgents", "com.apple.assistantd.plist"),
                   ("LaunchAgents", "com.apple.intelligenceplatformd.plist"),
                   ("LaunchDaemons", "com.apple.contextstored.plist"),
                   ("LaunchAgents", "com.apple.intelligencecontextd.plist"),
                   ("LaunchAgents", "com.apple.identityservicesd.plist"),
                   ("LaunchDaemons", "com.apple.apsd.plist")]
        baseline = visibility(entries)
        verified = visibility(entries, True)
        self.assertEqual(baseline[:3], [dict.fromkeys(PROFILES, False)] * 3)
        self.assertEqual(verified[:3], [{p: p != "standard" for p in PROFILES}] * 3)
        self.assertEqual(verified[3:], baseline[3:])

    def test_extended_services_use_real_labels_and_profile(self):
        # Filename drives filtering, while Label identifies the Mach service provider.
        cases = [
            ("LaunchAgents", "CoreAuthentication.agent", "CoreAuthentication.agent", "CoreAuthentication.agent",
             "local_authentication"),
            ("LaunchDaemons", "CoreAuthentication.daemon", "CoreAuthentication.daemon", "CoreAuthentication.daemon",
             "local_authentication"),
            ("LaunchDaemons", "biometrickitd", "biometrickitd", "biometrickitd", "local_authentication"),
            ("LaunchAgents", "commerce", "commerce", "commerce", "app_store"),
            ("LaunchDaemons", "dasd-OSX", "dasd", "duetactivityscheduler", "background_tasks"),
            ("LaunchDaemons", "revisiond", "revisiond", "revisiond", "document_versions"),
            ("LaunchDaemons", "mediaremoted", "mediaremoted", "mediaremoted.xpc", "media_controls"),
            ("LaunchAgents", "notificationcenterui", "notificationcenterui.agent", "notificationcenterui.main",
             "notifications"),
            ("LaunchAgents", "sharingd", "sharingd", "sharing.sharesheet", "sharing"),
            ("LaunchAgents", "AMPArtworkAgent", "AMPArtworkAgent", "amp.artworkd", "media_controls"),
            ("LaunchAgents", "siriappintentsd", "siriappintentsd", "private.siriappintentsd.orchestrator",
             "shortcuts"),
        ]
        for domain, file, label, endpoint, _ in cases:
            self.write(f"System/Library/{domain}/com.apple.{file}.plist", {
                "Label": "com.apple." + label, "Program": "/usr/libexec/example",
                "MachServices": {"com.apple." + endpoint: True}})
        self.write("usr/libexec/example", executable=True)
        result = audit(Firmware(self.root))
        checks = {c["endpoint"]: c for c in result["dependencies"]}
        for domain, file, label, endpoint, group in cases:
            with self.subTest(service=label):
                check = checks["com.apple." + endpoint]
                self.assertEqual(check["group"], group)
                self.assertEqual(check["domain"], domain)
                self.assertEqual(check["label"], "com.apple." + label)
                self.assertEqual(check["plist"], "com.apple." + file + ".plist")
                self.assertEqual(check["issues"], [])
                if file in ("dasd-OSX", "revisiond", "mediaremoted", "notificationcenterui"):
                    self.assertIn("local_extended", check["eligible_in"])
                    self.assertTrue({"local", "local_static", "local_push"} <= set(check["hidden_in"]))
                elif file == "sharingd":
                    self.assertEqual(check["eligible_in"], [])
                    self.assertEqual(check["hidden_in"], list(PROFILES))
                else:
                    self.assertEqual(check["eligible_in"], list(PROFILES))
        # Neither a missing endpoint nor a missing job can qualify in any profile.
        self.assertEqual(checks["com.apple.mediacontrol.xpc"]["issues"], ["missing-endpoint"])
        self.assertEqual(checks["com.apple.FileProvider"]["issues"], ["missing-job"])
        self.assertEqual(checks["com.apple.FileProvider"]["hidden_in"], [])
        self.assertEqual(checks["com.apple.mediacontrol.xpc"]["eligible_in"], [])
        self.assertEqual(checks["com.apple.FileProvider"]["eligible_in"], [])
        summary = result["summary"]
        self.assertEqual(summary["dependency_checks"] - summary["checks_with_issues"], len(cases))
        self.assertEqual(summary["eligible_checks"]["local_extended"] - summary["eligible_checks"]["local"], 4)

    def test_per_provider_checks_and_disabled_jobs(self):
        for label, disabled in [("audiomxd", False), ("AirPlayXPCHelper", True)]:
            self.write(f"System/Library/LaunchDaemons/com.apple.{label}.plist", {
                "Label": "com.apple." + label, "Program": "/usr/libexec/audio", "Disabled": disabled,
                "MachServices": {"com.apple.coremedia.routingcontext.xpc": True}})
        self.write("usr/libexec/audio", executable=True)
        with patch("audit_builtin_services.visibility", return_value=[dict.fromkeys(PROFILES, True)] * 2):
            report = audit(Firmware(self.root))
        checks = {c["label"]: c for c in report["dependencies"]
                  if c["endpoint"] == "com.apple.coremedia.routingcontext.xpc"}
        self.assertEqual(checks["com.apple.audiomxd"]["eligible_in"], list(PROFILES))
        disabled = checks["com.apple.AirPlayXPCHelper"]
        self.assertEqual(disabled["issues"], ["disabled-in-plist"])
        self.assertEqual(disabled["eligible_in"], [])
        self.assertEqual(disabled["hidden_in"], [])

    def test_uses_kernel_policy(self):
        finder, daemon, wallpaper = visibility([
            ("LaunchAgents", "com.apple.Finder.plist"),
            ("LaunchDaemons", "com.apple.loginwindow.plist"),
            ("LaunchAgents", "com.apple.wallpaper.plist"),
        ])
        self.assertTrue(all(finder.values()))
        self.assertTrue(all(daemon.values()))
        self.assertTrue(wallpaper["standard"])
        self.assertFalse(wallpaper["local_static"])
