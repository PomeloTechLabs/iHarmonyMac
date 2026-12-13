"""Offline tests for selecting the Finder Data and original restore slice."""
import hashlib
from pathlib import Path
import struct
import unittest
from unittest.mock import patch

from check_desktop_profile import restore_hash, select_data


class ProfileTests(unittest.TestCase):
    def test_swapped(self):
        self.assertTrue(select_data("11\n12\n", 12, 11))
        self.assertFalse(select_data("11\n12\n", 11, 12))

    def test_unknown_volume(self):
        for record in ("11 11", "11 12 13", "0 12", "11 13", "12", "invalid"):
            with self.subTest(record=record), self.assertRaises(ValueError):
                select_data(record, 11, 12)

    def test_original_slice(self):
        arm = struct.pack("<8I", 0xfeedfacf, 0x100000c, 0x80000002, 2, 0, 0, 0, 0)
        fat = struct.pack(">II5I5I", 0xcafebabe, 2, 0x1000007, 3, 48, 32, 0,
                          0x100000c, 0x80000002, 80, 32, 0) + bytes(32) + arm
        for data in (arm, fat):
            with patch.object(Path, "read_bytes", return_value=data):
                self.assertEqual(restore_hash(Path("fixture")), hashlib.sha256(arm).hexdigest())
        for data in (fat[:-1], fat[:32], b""):
            with patch.object(Path, "read_bytes", return_value=data), self.assertRaises(ValueError):
                restore_hash(Path("fixture"))


if __name__ == "__main__":
    unittest.main()
