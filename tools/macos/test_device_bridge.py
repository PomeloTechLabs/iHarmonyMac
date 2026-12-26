# SPDX-License-Identifier: GPL-3.0-or-later
import hashlib
import unittest

from verify_preview import check_device_bridge, check_helper_upgrade, HELPERS


class DeviceBridge(unittest.TestCase):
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
