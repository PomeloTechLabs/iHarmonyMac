# SPDX-License-Identifier: GPL-3.0-or-later
import plistlib
from pathlib import Path
import tempfile
import unittest

import generate_launch_events as plan


class LaunchEventPlanTests(unittest.TestCase):
    def test_only_remove_outer_events(self):
        nested = {"LaunchEvents": {"Name": "系统"}, "Service": True}
        retained = {"Label": "com.apple.sample", "MachServices": nested}
        for binary in (False, True):
            for at in range(3):
                pairs = list(retained.items())
                pairs.insert(at, ("LaunchEvents", {"Event": nested}))
                with self.subTest(binary=binary, at=at):
                    data = plistlib.dumps(dict(pairs), sort_keys=False,
                                          fmt=plistlib.FMT_BINARY if binary else plistlib.FMT_XML)
                    edit = plan.binary_edit(data, ("LaunchEvents",)) if binary else plan.xml_edit(data)
                    result = bytearray(data)
                    plan.apply_edit(result, edit)
                    self.assertEqual(len(result), len(data))
                    self.assertEqual(plistlib.loads(result), retained)

    def test_cache_extended_count_and_shared_strings(self):
        jobs = {str(i): {"Label": str(i), "LaunchEvents": {"Key": "Shared"},
                         "MachServices": {"Shared": True}} for i in range(100)}
        cache = {"LaunchDaemons": jobs}
        data = plistlib.dumps(cache, fmt=plistlib.FMT_BINARY)
        updated = bytearray(data)
        for name in ("0", "33", "99"):
            edit = plan.binary_edit(data, ("LaunchDaemons", name, "LaunchEvents"))
            self.assertEqual(edit[-1], 2)
            plan.apply_edit(updated, edit)
            del jobs[name]["LaunchEvents"]
        self.assertEqual(len(data), len(updated))
        self.assertEqual(plistlib.loads(updated), cache)

    def test_allow_only_visible_mach_candidates_with_no_other_triggers(self):
        excluded = {"Agents": {"com.apple.core"}, "Daemons": set()}
        path = "/System/Library/LaunchAgents/com.apple.sample.plist"
        job = {"Label": "com.apple.sample", "LaunchEvents": {"a": True},
               "MachServices": {"port": True}}
        self.assertTrue(plan.eligible(path, job, excluded))
        for key in ("RunAtLoad", "KeepAlive", "StartInterval", "StartCalendarInterval", "Disabled"):
            self.assertFalse(plan.eligible(path, dict(job, **{key: True}), excluded))
        for key in ("LaunchEvents", "MachServices"):
            self.assertFalse(plan.eligible(path, dict(job, **{key: {}}), excluded))
        for name in ("accountsd", "core", "identityservicesd", "XProtect.agent"):
            self.assertFalse(plan.eligible(path, dict(job, Label="com.apple." + name), excluded))
            if name in ("accountsd", "core"):
                self.assertFalse(plan.eligible(path.replace("sample", name), job, excluded))
        for invalid in (path + ".old", path.replace("System", "Users"), path.replace("sample", "a/b")):
            self.assertFalse(plan.eligible(invalid, job, excluded))

    def test_unknown_inputs_require_review(self):
        with tempfile.TemporaryDirectory() as tmp:
            source = Path(tmp) / "macos.go"
            source.write_bytes(b"unreviewed")
            with self.assertRaisesRegex(ValueError, "review"):
                plan.upstream(source)
        large = {str(i): i for i in range(14)}
        large["LaunchEvents"] = {"x": True}
        with self.assertRaisesRegex(ValueError, "unsupported job"):
            plan.binary_edit(plistlib.dumps(large, fmt=plistlib.FMT_BINARY), ("LaunchEvents",))
