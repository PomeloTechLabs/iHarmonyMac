# SPDX-License-Identifier: GPL-3.0-or-later
import hashlib
import unittest

from verify_preview import check_desktop_probe, check_device_bridge, check_helper_upgrade, HELPERS, verify_update_call


class DeviceBridge(unittest.TestCase):
    def test_one_shot_claim_precedes_kernel_entry(self):
        claim = "   840ac: 94045c8f  bl 0x19b650 <_ZN6idroid11system_jobs18claim_update_trialEPKc@plt>\n"
        start = "   84634: 94045c29  bl 0x19b4d0 <_Z12ikernel_mainiPPc@plt>\n"
        verify_update_call(start + claim + start)
        for text in (start, start + claim, claim + claim + start, claim.replace(" bl ", " b ") + start):
            with self.assertRaisesRegex(ValueError, "call missing"):
                verify_update_call(text)

    def test_desktop_probe_isolation(self):
        prior = b"macOS compat lookup role= macOS compat necp role= macOS compat delegated role="
        partial = prior + b" macOS compat admission kind= macOS compat fileport used="
        prior_memory = partial + b" macOS compat service role="
        trial = prior_memory + b" macOS compat memory role="
        with self.assertRaisesRegex(ValueError, "missing or mixed desktop probe"):
            check_desktop_probe(trial, prior_memory, True)
        with self.assertRaisesRegex(ValueError, "unexpected desktop probe"):
            check_desktop_probe(b"macOS compat memory role=", b"", False)
        check_desktop_probe(b"", b"", False)
        check_desktop_probe(trial, trial, True)
        policy = b"macOS launchd event projections="
        monitor = b"macOS launchd event manifests opened="
        check_desktop_probe(policy, policy, False)
        check_desktop_probe(trial + policy + monitor, trial + policy + monitor, True)
        probe = trial + policy + monitor
        unused = probe + b"macOS update lookup trial claimed= .hsm-r17-update-lookup-used"
        update = unused + b"macOS imported desktop requested update lookup trial"
        check_desktop_probe(update, update, True, True)
        for left, right, active in ((probe, update, True), (update, probe, True),
                                    (probe, probe, True), (update, update, False), (unused, unused, True),
                                    (update, probe + b"macOS update lookup trial claimed=", True)):
            with self.assertRaisesRegex(ValueError, "update lookup trial"):
                check_desktop_probe(left, right, True, active)
        with self.assertRaisesRegex(ValueError, "requires the desktop probe"):
            check_desktop_probe(policy, policy, False, True)
        with self.assertRaises(ValueError):
            check_desktop_probe(policy + monitor, policy, False)
        with self.assertRaises(ValueError):
            check_desktop_probe(trial + policy + monitor, trial + policy, True)
        for expected in (False, True):
            for pair in ((trial, b""), (b"", trial), (trial[:30], trial[:30]),
                         (prior, prior), (partial, partial), (b"macOS compat service role=", b""),
                         (b"", b"macOS compat admission kind="),
                         (b"macOS compat fileport used=", b"")):
                with self.subTest(pair=pair, expected=expected), self.assertRaises(ValueError):
                    check_desktop_probe(*pair, expected)
        with self.assertRaises(ValueError):
            check_desktop_probe(trial, trial, False)
        with self.assertRaises(ValueError):
            check_desktop_probe(b"", b"", True)

    def test_mixed_build(self):
        host = b"reportHostDevices mine_devices"
        runtime = b"mine_devices AppleSmartBattery"
        ui = b"reportHostDevices"
        speaker = bytes.fromhex("cffaedfe0c0000010200008008000000") + b"_DoIOOperation _gGain"
        check_device_bridge(host, runtime, ui, speaker)
        check_device_bridge(b"", b"", b"", b"old")
        for index in range(4):
            inputs = [host, runtime, ui, speaker]
            inputs[index] = b"old"
            with self.subTest(index=index), self.assertRaises(ValueError):
                check_device_bridge(*inputs)

    def test_speaker_upgrade(self):
        previous = {name: b"helper" for name in HELPERS}
        previous.update({"mine-speaker": b"A" * 52400, "mine-speaker.plist": b"plist"})
        new = dict(previous)
        new["mine-speaker"] = b"replacement"
        digest = hashlib.sha256(previous["mine-speaker"]).digest()
        check_helper_upgrade(digest, new, previous)
        check_helper_upgrade(b"", new, new)
        with self.assertRaisesRegex(ValueError, "missing prior mine-speaker"):
            check_helper_upgrade(digest.hex().encode(), new, previous)
        new["mine-speaker.plist"] = b"changed"
        with self.assertRaisesRegex(ValueError, "incompatible mine-speaker"):
            check_helper_upgrade(digest, new, previous)
