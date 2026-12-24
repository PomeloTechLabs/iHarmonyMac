"""Create the account files for a fresh, independent Finder test Data volume."""
import argparse
import getpass
import hashlib
import os
from pathlib import Path
import plistlib
import re
import secrets
import sys
import tarfile
import uuid
from io import BytesIO
from urllib.parse import quote


USER = "mine-test"
UID = 501
DATABASE = Path("private/var/db/dslocal/nodes/Default")
DOCK_PREFS = Path("Library/Preferences/com.apple.dock.plist")
SAFARI_PREFS = Path("Library/Preferences/com.apple.Safari.plist")


def dock_url(app):
    return {"_CFURLString": "file://" + quote(app), "_CFURLStringType": 15}


def initial_dock(system):
    """Use iDroid macos.go's file tiles only for a fresh test account."""
    apps = ("Utilities/Terminal", "TextEdit", "Calculator", "Utilities/Activity Monitor",
            "System Settings")
    tiles = []
    for index, name in enumerate(apps):
        path = f"/System/Applications/{name}.app"
        if not (system / path[1:] / "Contents/Info.plist").is_file():
            continue
        tiles.append({"GUID": 1000 + index, "tile-type": "file-tile", "tile-data": {
            "file-label": name.split("/")[-1], "file-type": 41, "file-data": dock_url(path)}})
    return {"version": 1, "mod-count": 2, "tilesize": 64, "show-recents": False,
            "persistent-apps": tiles, "persistent-others": []}


def plist(value):
    return plistlib.dumps(value, fmt=plistlib.FMT_BINARY)


def add(archive, name, data, mode):
    member = tarfile.TarInfo(Path(name).as_posix())
    member.size = len(data)
    member.mode = mode
    archive.addfile(member, BytesIO(data))


def login_name(name):
    if not re.fullmatch(r"[a-z][a-z0-9_-]{0,30}", name) or name in {"root", "guest", "nobody", "daemon"}:
        raise ValueError("invalid Finder test login name")
    return name


def finder_identity(password, guid, login_user=None):
    """UID 501 has a stable home used by the container and its app probes."""
    if login_user is not None:
        name = login_name(login_user)
        if not isinstance(password, bytes) or not 6 <= len(password) <= 128 or b"\0" in password:
            raise ValueError("enter a 6-128 byte test password")
    else:
        name = USER
        if not isinstance(password, bytes) or not re.fullmatch(rb"[a-zA-Z0-9_-]{16,64}", password):
            raise ValueError("use a fresh 16-64 character URL-safe test password")
    salt = os.urandom(32)
    rounds = 100000
    digest = hashlib.pbkdf2_hmac("sha512", password, salt, rounds, dklen=128)
    shadow = plist({"SALTED-SHA512-PBKDF2": {"salt": salt, "iterations": rounds, "entropy": digest}})
    return {"name": [name], "uid": [str(UID)], "gid": ["20"], "home": [f"/Users/{USER}"],
            "shell": ["/bin/zsh"], "realname": [login_user or "Mine Test"], "generateduid": [guid],
            "passwd": ["********"], "ShadowHashData": [shadow],
            "authentication_authority": [";ShadowHash;HASHLIST:<SALTED-SHA512-PBKDF2>"]}


def login_preferences(settings, login_user=None):
    settings = dict(settings, GuestEnabled=False)
    name = USER if login_user is None else login_name(login_user)
    settings.update(autoLoginUser=name, autoLoginUserUID=UID)
    if login_user is not None:
        settings.update(lastUserName=name)
    return settings


def debug_autologin(password):
    """Use the legacy Apple automatic-login format only on a disposable test volume."""
    key = bytes.fromhex("7d895223d2bcddeaa3b91f")
    padded = password + b"\0" * (12 - len(password) % 12)
    return bytes(c ^ key[i % len(key)] for i, c in enumerate(padded))


def build(system, archive, *, password=None, chinese=False, login_user=None):
    template = system / "System/Library/Templates/Data"
    users = template / DATABASE / "users"
    name = USER if login_user is None else login_name(login_user)
    for path in users.glob("*.plist"):
        record = plistlib.loads(path.read_bytes())
        if (str(UID) in record.get("uid", []) or path.stem == name
                or name in record.get("name", []) or f"/Users/{USER}" in record.get("home", [])):
            raise ValueError("test identity already exists in the input template")
    if not (users / "root.plist").is_file():
        raise ValueError("the original Data account template is required")
    if password is None and login_user is None:
        password = secrets.token_urlsafe(30).encode("ascii")
    guid = str(uuid.uuid4()).upper()
    user = finder_identity(password, guid, login_user)
    add(archive, DATABASE / "users" / (name + ".plist"), plist(user), 0o600)
    group = DATABASE / "groups/staff.plist"
    staff = plistlib.loads((template / group).read_bytes())
    staff["users"] = sorted(set(staff.get("users", [])) | {name})
    staff["groupmembers"] = sorted(set(staff.get("groupmembers", [])) | {guid})
    add(archive, group, plist(staff), 0o600)
    login = Path("Library/Preferences/com.apple.loginwindow.plist")
    settings = plistlib.loads((template / login).read_bytes()) if (template / login).is_file() else {}
    add(archive, login, plist(login_preferences(settings, login_user)), 0o644)
    add(archive, "private/etc/kcpassword", debug_autologin(password), 0o600)
    add(archive, "private/var/db/.AppleSetupDone", b"", 0o600)
    # The signed HAP supplies the driver. Metal first discovers it by listing
    # the parent on Data, including when the base archive predates the driver.
    mount = tarfile.TarInfo("Library/GPUBundles/reims-graphics.bundle")
    mount.type = tarfile.DIRTYPE
    mount.mode = 0o755
    archive.addfile(mount)
    home = Path("Users") / USER
    template_home = template / "Library/User Template"
    has_dock = False
    has_safari = False
    for locale in ("Non_localized", "English.lproj"):
        for item in sorted((template_home / locale).rglob("*")):
            if item.is_symlink():
                raise ValueError(f"unexpected link in home template: {item}")
            if chinese and item.relative_to(template_home / locale).as_posix() == "Library/Preferences/.GlobalPreferences.plist":
                continue
            if item.relative_to(template_home / locale) == DOCK_PREFS:
                has_dock = True
            if item.relative_to(template_home / locale) == SAFARI_PREFS:
                has_safari = True
            archive.add(item, arcname=(home / item.relative_to(template_home / locale)).as_posix(), recursive=False)
    if not has_safari:
        # Match seedDesktopHome, including the first window before any tabs exist.
        add(archive, home / SAFARI_PREFS, plist({"NewTabBehavior": 1, "NewWindowBehavior": 1}), 0o600)
    if not has_dock:
        dock = initial_dock(system)
        if dock["persistent-apps"]:
            add(archive, home / DOCK_PREFS, plist(dock), 0o600)
    version = plistlib.loads((system / "System/Library/CoreServices/SystemVersion.plist").read_bytes())
    prefs = home / "Library/Preferences"
    if chinese:
        global_prefs = prefs / ".GlobalPreferences.plist"
        values = {}
        for locale in ("Non_localized", "English.lproj"):
            source = template_home / locale / "Library/Preferences/.GlobalPreferences.plist"
            if source.is_file():
                values.update(plistlib.loads(source.read_bytes()))
        values.update(AppleLanguages=["zh-Hans-CN", "en-US"], AppleLocale="zh_CN")
        add(archive, global_prefs, plist(values), 0o644)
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
    parser.add_argument("--login-user", type=login_name, help="prompt for a fixed test password, keeping debug automatic login")
    args = parser.parse_args()
    secret = None
    if args.login_user:
        if not sys.stdin.isatty():
            parser.error("named login requires an interactive terminal")
        secret = getpass.getpass("Finder test password: ").encode()
        if secret != getpass.getpass("Confirm password: ").encode():
            parser.error("passwords differ")
    with tarfile.open(fileobj=sys.stdout.buffer, mode="w|gz") as output:
        build(args.system, output, login_user=args.login_user, password=secret)
