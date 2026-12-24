"""Offline tests for selecting the Finder Data and original restore slice."""
import hashlib
from io import BytesIO
from pathlib import Path
import plistlib
import struct
import tarfile
from tempfile import TemporaryDirectory
import unittest
from unittest.mock import patch

from check_desktop_profile import DATA_VOLUME, LAB, PREVIEW, QA, ROOT, TEST, finder_data, restore_hash, select_data
from prepare_finder_account import DATABASE, USER, build, finder_identity, login_name, plist


class ProfileTests(unittest.TestCase):
    def prepare_template(self, system):
        template = system / "System/Library/Templates/Data"
        db = template / DATABASE
        (db / "users").mkdir(parents=True)
        (db / "groups").mkdir()
        (db / "users/root.plist").write_bytes(plist({"name": ["root"], "uid": ["0"]}))
        (db / "groups/staff.plist").write_bytes(plist({"users": ["root"]}))
        version = system / "System/Library/CoreServices/SystemVersion.plist"
        version.parent.mkdir()
        version.write_bytes(plist({"ProductVersion": "26", "ProductBuildVersion": "unit"}))
        return template

    def test_named_login(self):
        stream = BytesIO()
        with TemporaryDirectory() as folder, tarfile.open(fileobj=stream, mode="w") as output:
            system = Path(folder)
            self.prepare_template(system)
            build(system, output, login_user="sample", password=b"unit42")
        stream.seek(0)
        with tarfile.open(fileobj=stream) as archive:
            def get(name):
                return plistlib.loads(archive.extractfile(name).read())

            path = DATABASE.as_posix() + "/users/sample.plist"
            user = get(path)
            self.assertEqual(user["home"], ["/Users/" + USER])
            self.assertEqual(user["name"], ["sample"])
            self.assertEqual(user["realname"], ["sample"])
            self.assertEqual(user["uid"], ["501"])
            staff = get(DATABASE.as_posix() + "/groups/staff.plist")
            self.assertEqual(staff["users"], ["root", "sample"])
            self.assertEqual(staff["groupmembers"], user["generateduid"])
            self.assertEqual(get("Library/Preferences/com.apple.loginwindow.plist")["autoLoginUser"], "sample")
            safari = f"Users/{USER}/Library/Preferences/com.apple.Safari.plist"
            self.assertEqual(get(safari), {"NewTabBehavior": 1, "NewWindowBehavior": 1})
            self.assertEqual(archive.getmember(safari).mode, 0o600)
            for file in (path, "private/etc/kcpassword"):
                self.assertEqual(archive.getmember(file).mode, 0o600)
            self.assertNotIn(b"unit42", stream.getvalue())

    def test_safari_template_keeps_its_window_choice(self):
        stream = BytesIO()
        with TemporaryDirectory() as folder, tarfile.open(fileobj=stream, mode="w") as output:
            system = Path(folder)
            template = self.prepare_template(system)
            name = "Library/Preferences/com.apple.Safari.plist"
            source = template / "Library/User Template/English.lproj" / name
            source.parent.mkdir(parents=True)
            custom = plist({"NewWindowBehavior": 4, "custom": True})
            source.write_bytes(custom)
            build(system, output, login_user="sample", password=b"unit42")
        stream.seek(0)
        with tarfile.open(fileobj=stream) as archive:
            dest = f"Users/{USER}/{name}"
            self.assertEqual(archive.getnames().count(dest), 1)
            self.assertEqual(archive.extractfile(dest).read(), custom)

    def test_test_login_validation(self):
        for name in ["", "root", "../other", "bad/user", "guest", "acct\n"]:
            with self.assertRaises(ValueError):
                login_name(name)
        for password, user in [(b"unit42", None), (None, "sample"), (b"short", "sample")]:
            with self.assertRaises(ValueError):
                finder_identity(password, "test", user)

    def test_selected_profile(self):
        for choice, profile, uid in (("test", TEST, 12), ("preview", PREVIEW, 13), ("lab", LAB, 14), ("qa", QA, 15)):
            for active in (False, True):
                with self.subTest(choice=choice, active=active):
                    replies = {f"stat -c %i {ROOT}/{DATA_VOLUME}": str(uid if active else 11),
                               f"stat -c %i {profile}/{DATA_VOLUME}": str(11 if active else uid),
                               f"cat {profile}/volume-inodes": f"11 {uid}"}

                    def shell(command):
                        if command.startswith("{ test "):
                            self.assertLess(command.index(QA), command.index(LAB))
                            self.assertIn(f"test ! -L {LAB}/.selected", command)
                            self.assertIn(f"test ! -L {PREVIEW}/.selected", command)
                            return choice
                        return replies[command]

                    volume = finder_data(shell)
                    self.assertEqual(volume.path, f"{ROOT if active else profile}/{DATA_VOLUME}")
                    self.assertEqual((volume.active, volume.inode, volume.setup_inode), (active, uid, 11))
                    replies[f"cat {profile}/volume-inodes"] = "11 99"
                    with self.assertRaises(ValueError):
                        finder_data(shell)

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
