# SPDX-License-Identifier: GPL-3.0-or-later
import plistlib
import struct
from pathlib import Path
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from audit_builtin_apps import (A, D, FEATURES, Firmware, PROFILES, catalog_matches, create_matrix,
                                evidence, inspect_program)


def binary(names):
    xml = plistlib.dumps({"com.apple.security.temporary-exception.mach-lookup.global-name": names,
                          "private": "exclude-this-marker"})
    slot = struct.pack(">2I", 0xfade7171, len(xml) + 8) + xml
    signature = struct.pack(">5I", 0xfade0cc0, 20 + len(slot), 1, 5, 20) + slot
    dylib = struct.pack("<6I", 0x80000018, 32, 24, 0, 0, 0) + b"example\0"
    cmd = struct.pack("<4I", 0x1d, 16, 80, len(signature))
    thin = struct.pack("<8I", 0xfeedfacf, 0x100000c, 2, 2, 2, 48, 0, 0) + dylib + cmd + signature
    return struct.pack(">7I", 0xcafebabe, 1, 0x100000c, 2, 28, len(thin), 2) + thin


def job(domain, name, ports, visible=True, state="executable", disabled=None):
    return {"domain": domain, "label": "com.apple." + name, "plist": "com.apple." + name + ".plist",
            "mach_services": ports, "visible": dict.fromkeys(PROFILES, visible),
            "file": state, "disabled": disabled}


class AppTests(unittest.TestCase):
    def setUp(self):
        temp = TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.fs = Firmware(Path(temp.name))
        self.app = {"identifier": "com.apple.ActivityMonitor", "file": "executable",
                    "path": "/System/Applications/Utilities/Activity Monitor.app",
                    "arm64": "present", "declared_lookups": ["com.apple.sysmond", "com.apple.other"],
                    "bundled_xpc": []}
        self.app["program"] = self.app["path"] + "/Contents/MacOS/Activity Monitor"

    def check(self, jobs):
        with patch("audit_builtin_apps.catalog_matches", return_value={}):
            return create_matrix(self.fs, {"summary": {}, "jobs": jobs}, [self.app])

    def test_arm_slice_and_only_mach_lookups(self):
        data = binary(["com.apple.x", "com.apple.x"])
        result = inspect_program(data)
        self.assertEqual(result["arm64"], "present")
        self.assertEqual(result["declared_lookups"], ["com.apple.x"])
        self.assertEqual(result["direct_libraries"], [{"path": "example", "weak": True}])
        self.assertNotIn("exclude-this-marker", str(result))
        self.assertEqual(result, inspect_program(data[28:]))

    def test_foreign_and_truncated_file(self):
        raw = bytearray(binary([]))
        for end in (0, 1, 4, 20, 40, len(raw) - 1):
            with self.assertRaises(ValueError):
                inspect_program(raw[:end])
        raw[8:12] = struct.pack(">I", 0x1000007)
        with self.assertRaisesRegex(ValueError, "no-arm64"):
            inspect_program(raw)

    def test_metadata_and_helper(self):
        path = self.fs.source(self.app["program"])
        path.parent.mkdir(parents=True)
        path.write_bytes(binary("com.apple.port"))
        helper = path.parent.parent / "XPCServices/com.apple.example.xpc/Contents"
        (helper / "MacOS").mkdir(parents=True)
        (helper / "Info.plist").write_bytes(plistlib.dumps(
            {"CFBundleIdentifier": "com.apple.example", "CFBundleExecutable": "example"}))
        (helper / "MacOS/example").write_bytes(b"x")
        (helper / "MacOS/example").chmod(0o755)
        result = evidence(self.fs, self.app)
        self.assertEqual(result["declared_lookups"], ["com.apple.port"])
        self.assertEqual(result["bundled_xpc"][0]["file"], "executable")
        self.app["program"] = "/Users/other/secret"
        self.assertEqual(evidence(self.fs, self.app)["arm64"], "uninspected")

    def test_matching_domain_and_unresolved(self):
        result = self.check([job(A, "sysmond", ["com.apple.sysmond"])])
        probe, lookup, other = result["applications"][0]["checks"]
        self.assertEqual(probe["issues"], ["missing-job"])
        self.assertEqual(lookup["by_profile"]["local"], "eligible")
        self.assertEqual(other["issues"], ["no-global-provider-match"])
        self.assertEqual(other["by_profile"]["local"], "unresolved")
        self.assertEqual(result["summary"]["runtime"], "unverified")
        result = self.check([job(D, "sysmond", ["com.apple.other"])])
        self.assertEqual(result["applications"][0]["checks"][0]["issues"], ["missing-endpoint"])

    def test_mixed_providers_filters_and_disabled(self):
        a = job(A, "agent", ["com.apple.sysmond"])
        d = job(D, "sysmond", ["com.apple.sysmond"], False)
        d["visible"]["standard"] = True
        probe, lookup, _ = self.check([a, d])["applications"][0]["checks"]
        self.assertEqual(probe["by_profile"]["local"], "hidden")
        self.assertEqual(probe["by_profile"]["standard"], "eligible")
        self.assertEqual(lookup["by_profile"]["local"], "eligible")
        self.assertEqual(len(lookup["providers"]), 2)
        for state, disabled, issue in [("missing", None, "program-missing"),
                                       ("executable", True, "disabled-in-plist"),
                                       ("executable", {"flag": True}, "conditional")]:
            row = job(D, "sysmond", ["com.apple.sysmond"], True, state, disabled)
            result = self.check([row])
            self.assertEqual(result["applications"][0]["checks"][0]["by_profile"]["local"], "visible-with-issues")
            self.assertEqual(next(iter(result["providers"].values()))["issues"], [issue])

    def test_unknown_app_retained(self):
        self.assertEqual(len(FEATURES), 66)
        self.assertIn("Safari", FEATURES)
        self.assertIn("Terminal", FEATURES)
        self.assertTrue(all(len(spec) >= 2 and len(set(spec[1:])) == len(spec) - 1 for spec in FEATURES.values()))
        self.app["identifier"] = "org.example.ActivityMonitor"
        result = self.check([])
        self.assertFalse(result["applications"][0]["mapped"])
        self.assertIn("com.apple.ActivityMonitor", result["summary"]["expected_apps_not_found"])
        self.assertEqual(result["summary"]["unmapped"], [self.app["path"]])

    def test_builtin_client_scope(self):
        # Exercise the real iKernel matcher across both allowed clients and
        # unrelated system apps. An XML entitlement alone cannot grant a job.
        roles = {
            "Maps": {"Maps.MapsSync.service": "Maps.mapssyncd", "geoanalyticsd": "geoanalyticsd"},
            "Chess": {"GamePolicyAgent.daemon": "GamePolicyAgent", "gamed": "gamed"},
            "FaceTime": {"CallHistoryPluginHelper": "CallHistoryPluginHelper"},
            "Phone": {"CallHistoryPluginHelper": "CallHistoryPluginHelper"},
            "Utilities/Activity Monitor": {"sysmond": "sysmond"},
            "Notes": {},
        }
        ports = {port for jobs in roles.values() for port in jobs}
        ports.update(("aps.mapssyncd", "aps.kvsd", "gamed.aps", "aps.gamed.CK", "callkit.service"))
        pairs, expected = [], {}
        for name, jobs in roles.items():
            path = f"/System/Applications/{name}.app/Contents/MacOS/{name.split('/')[-1]}"
            for port in ports:
                pair = path, "com.apple." + port
                pairs.append(pair)
                if port in jobs:
                    expected[pair] = "com.apple." + jobs[port]
        self.assertEqual(catalog_matches(pairs), expected)

    def test_kernel_client_gate(self):
        contacts = ("/System/Applications/Contacts.app/Contents/MacOS/Contacts", "com.apple.contactsd.persistence")
        unrelated = (self.app["program"], "com.apple.aps.mapssyncd")
        other = ("/usr/libexec/other", contacts[1])
        self.assertEqual(catalog_matches([contacts, unrelated, other]), {contacts: "com.apple.contactsd"})


if __name__ == "__main__":
    unittest.main()
