"""Create the account files for a fresh, independent Finder test Data volume."""
import argparse
import hashlib
import os
from pathlib import Path
import plistlib
import secrets
import sys
import tarfile
import uuid
from io import BytesIO


USER = "mine-test"
UID = 501
DATABASE = Path("private/var/db/dslocal/nodes/Default")


def plist(value):
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)


def add(archive, name, data, mode):
    member = tarfile.TarInfo(Path(name).as_posix())
    member.size = len(data)
    member.mode = mode
    archive.addfile(member, BytesIO(data))


def build(system, archive):
    template = system / "System/Library/Templates/Data"
    users = template / DATABASE / "users"
    for path in users.glob("*.plist"):
        record = plistlib.loads(path.read_bytes())
        if str(UID) in record.get("uid", []) or USER in record.get("name", []):
            raise ValueError("test identity already exists in the input template")
    if not (users / "root.plist").is_file():
        raise ValueError("the original Data account template is required")
    password = secrets.token_urlsafe(30).encode("ascii")
    salt = os.urandom(32)
    rounds = 100000
    digest = hashlib.pbkdf2_hmac("sha512", password, salt, rounds, dklen=128)
    shadow = plist({"SALTED-SHA512-PBKDF2": {"salt": salt, "iterations": rounds, "entropy": digest}})
    guid = str(uuid.uuid4()).upper()
    user = {"name": [USER], "uid": [str(UID)], "gid": ["20"], "home": [f"/Users/{USER}"],
            "shell": ["/bin/zsh"], "realname": ["Mine Test"], "generateduid": [guid],
            "passwd": ["********"], "ShadowHashData": [shadow],
            "authentication_authority": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]}
    add(archive, DATABASE / "users" / (USER + ".plist"), plist(user), 0o600)
    group = DATABASE / "groups/staff.plist"
    staff = plistlib.loads((template / group).read_bytes())
    staff["users"] = sorted(set(staff.get("users", [])) | {USER})
    staff["groupmembers"] = sorted(set(staff.get("groupmembers", [])) | {guid})
    add(archive, group, plist(staff), 0o600)
    login = Path("Library/Preferences/com.apple.loginwindow.plist")
    settings = plistlib.loads((template / login).read_bytes()) if (template / login).is_file() else {}
    settings.update(autoLoginUser=USER, autoLoginUserUID=UID, GuestEnabled=False)
    add(archive, login, plist(settings), 0o644)
    # Legacy Apple automatic-login format, used only on the disposable test volume.
    key = bytes.fromhex("7d895223d2bcddeaa3b91f")
    padded = password + b"\0" * (12 - len(password) % 12)
    add(archive, "private/etc/kcpassword", bytes(c ^ key[i % len(key)] for i,c in enumerate(padded)), 0o600)
    add(archive, "private/var/db/.AppleSetupDone", b"", 0o600)
    # The signed HAP supplies the driver. Metal first discovers it by listing
    # the parent on Data, including when the base archive predates the driver.
    mount = tarfile.TarInfo("Library/GPUBundles/reims-graphics.bundle")
    mount.type = tarfile.DIRTYPE
    mount.mode = 0o755
    archive.addfile(mount)
    home = Path("Users") / USER
    template_home = template / "Library/User Template"
    for locale in ("Non_localized", "English.lproj"):
        for item in sorted((template_home / locale).rglob("*")):
            if item.is_symlink():
                raise ValueError(f"unexpected link in home template: {item}")
            archive.add(item, arcname=(home / item.relative_to(template_home / locale)).as_posix(), recursive=False)
    version = plistlib.loads((system / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
    prefs = home / "Library/Preferences"
    setup = dict.fromkeys(("PreviousSystemVersion", "InitialSetupProductVersion",
                           "LastPreLoginTasksPerformedVersion"), version["ProductVersion"])
    setup.update(dict.fromkeys(("LastSeenBuddyBuildVersion", "PreviousBuildVersion",
                                "LastPreLoginTasksPerformedBuild", "InitialSetupBuildVersion"),
                               version["ProductBuildVersion"]))
    setup.update(MiniBuddyShouldLaunchToResumeSetup=False, MiniBuddyLaunchReason=0)
    add(archive, prefs / "com.apple.SetupAssistant.plist", plist(setup), 0o600)
    add(archive, prefs / "com.apple.loginwindow.plist", plist({"MiniBuddyLaunch": False}), 0o600)
    add(archive, home / ".skipbuddy", b"", 0o600)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("system", type=Path, help="extracted restore System root")
    args = parser.parse_args()
    with tarfile.open(fileobj=sys.stdout.buffer, mode="w|gz") as output:
        build(args.system, output)
