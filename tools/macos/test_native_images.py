import hashlib
from pathlib import Path
import tarfile
import tempfile
import unittest
from unittest.mock import patch

from pack_native_images import pack, source_path, PREBOOT, ARM64


class NativeImagesTest(unittest.TestCase):
    def test_volume_selection(self):
        root = Path("restore")
        for prefix, volume in (("", "System"), (PREBOOT + "/OS/", "Cryptex"),
                               (PREBOOT + "/App/", "AppCryptex")):
            self.assertEqual(source_path(root, prefix + "usr/bin/test"),
                             root / volume / "usr/bin/test")
        for name in ("System/Volumes/Data/usr/bin/a", "sbin/mount_bindfs"):
            self.assertIsNone(source_path(root, name))
        for invalid in ("", "/", "/bin/a", "bin/../a", "bin//a", "a\tb", "a\nb"):
            with self.assertRaises(ValueError):
                source_path(root, invalid)

    def test_archive_is_deduplicated_and_checked(self):
        with tempfile.TemporaryDirectory() as temp:
            base = Path(temp)
            image = base / "System/bin/a program"
            image.parent.mkdir(parents=True)
            data = bytes.fromhex("cffaedfe") + ARM64 + b"fixture"
            image.write_bytes(data)
            out = base / "images.tar.gz"
            def extract(fwprep, original, temporary, *, keep_original):
                self.assertTrue(keep_original)
                temporary.write_bytes(original.read_bytes())
            with patch("pack_native_images.prepare_executable", side_effect=extract):
                pack(base, ["bin/a program"] * 2, "fwprep", out, base)
            with tarfile.open(out) as archive:
                self.assertEqual(archive.getnames(), ["image0", "images.txt", "checksums"])
                self.assertEqual(archive.extractfile("image0").read(), data)
                self.assertEqual(archive.extractfile("images.txt").read(),
                                 f"1\n{len(data)}\t/bin/a program\n".encode())
                for line in archive.extractfile("checksums"):
                    digest, path = line.decode().split()
                    self.assertEqual(hashlib.sha256(archive.extractfile(path).read()).hexdigest(), digest)
            self.assertFalse((base / "native-image-slice").exists())
