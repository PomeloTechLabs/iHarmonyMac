"""Verify an AppGallery APP and the corresponding device-authorized Release HAP."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import ssl
import subprocess
import tempfile
import time
from zipfile import ZipFile

from verify_preview import audit_hap, audit_zip, require


def verify_profile(profile, distribution, bundle, udid=None):
    info = profile["bundle-info"]
    require(profile["type"] == "release" and profile["app-distribution-type"] == distribution,
            f"expected release/{distribution}")
    require(info["bundle-name"] == bundle and info.get("distribution-certificate"),
            "wrong release identity")
    validity = profile["validity"]
    require(validity["not-before"] <= time.time() <= validity["not-after"], "expired or future profile")
    allowed = set(profile["acls"]["allowed-acls"])
    required = {"ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY", "ohos.permission.FILE_ACCESS_PERSIST"}
    require(required <= allowed, f"missing release ACLs: {sorted(required - allowed)}")
    devices = profile.get("debug-info", {}).get("device-ids", [])
    if distribution == "internaltesting":
        require(devices, "no authorized test devices")
        if udid is not None:
            require(udid.lower() in {value.lower() for value in devices}, "target not authorized")
    else:
        require(not devices, "device restriction on AppGallery profile")


def signed_profile(studio, package):
    tool = studio / "sdk/default/openharmony/toolchains/lib/hap-sign-tool.jar"
    java = studio / "jbr/bin/java.exe"
    with tempfile.TemporaryDirectory() as folder:
        profile = Path(folder) / "profile.p7b"
        result = Path(folder) / "verified.json"
        for command in [
            ["verify-app", "-inFile", package, "-outProfile", profile,
             "-outCertChain", Path(folder) / "cert.cer"],
            ["verify-profile", "-inFile", profile, "-outFile", result],
        ]:
            # The SDK may print device IDs and certificate details on failure.
            run = subprocess.run([java, "-jar", tool, *command], capture_output=True, timeout=120)
            require(run.returncode == 0, f"{command[0]} failed for {package.name}")
        data = json.loads(result.read_bytes())
        require(data["verifiedPassed"] is True, "SDK rejected profile")
        return data["content"]


def check_device(data, manifest, profile):
    app = data["applicationInfo"]
    expected = manifest["app"]
    require((app["appProvisionType"], app["appDistributionType"], app["debug"])
            == ("release", "internaltesting", False), "device is not running the Release test package")
    for key in ("versionCode", "versionName", "bundleName"):
        require(app[key] == expected[key], f"installed {key} mismatch")
    info = profile["bundle-info"]
    cert = ssl.PEM_cert_to_DER_cert(info["distribution-certificate"])
    require(data["appIdentifier"] == info["app-identifier"] and
            app["fingerprint"].replace(":", "").lower() == hashlib.sha256(cert).hexdigest(),
            "installed signing identity mismatch")
    permissions = dict(zip(data["reqPermissions"], data["reqPermissionStates"], strict=True))
    declared = {p["name"] for p in manifest["module"]["requestPermissions"]}
    require(set(permissions) == declared, "installed permissions differ from the HAP")
    denied = [key for key, value in permissions.items() if value != 0]
    require(not denied, f"permissions not granted: {denied}")


def verify_pair(app, hap, studio, target=None, installed=False):
    require(not installed or target, "--installed requires --target")
    store = signed_profile(studio, app)
    test = signed_profile(studio, hap)
    with ZipFile(app) as package, ZipFile(hap) as device_hap:
        require(audit_zip(package) == {"entry-default.hap", "pack.info", "pac.json"}, "APP contents")
        embedded = package.read("entry-default.hap")
        with ZipFile(io.BytesIO(embedded)) as entry:
            version = audit_hap(entry, True)
            identity = json.loads(package.read("pack.info"))["summary"]["app"]
            manifest = json.loads(entry.read("module.json"))
            bundle = manifest["app"]["bundleName"]
            require(bundle == identity["bundleName"] == "com.pomelotech.hsm"
                    and version == identity["version"], "APP and HAP identity mismatch")
            # SDK signing adds a page index to the standalone HAP.
            require(audit_zip(device_hap) - {".pages.info"} == set(entry.namelist()), "different HAP contents")
            for name in entry.namelist():
                require(entry.read(name) == device_hap.read(name), f"device HAP differs: {name}")
    udid = None
    if target:
        bm = [studio / "sdk/default/openharmony/toolchains/hdc.exe", "-t", target, "shell", "bm"]
        result = subprocess.run([*bm, "get", "-u"], capture_output=True, timeout=10)
        lines = result.stdout.decode().strip().splitlines()
        require(result.returncode == 0 and lines and len(lines[-1].strip()) >= 32, "cannot read target UDID")
        udid = lines[-1].strip()
    verify_profile(store, "app_gallery", bundle)
    verify_profile(test, "internaltesting", bundle, udid)
    require(store["bundle-info"] == test["bundle-info"], "different signing identities")
    require(set(store["acls"]["allowed-acls"]) == set(test["acls"]["allowed-acls"]), "different ACLs")
    if installed:
        result = subprocess.run([*bm, "dump", "-n", bundle], capture_output=True, timeout=10)
        start = result.stdout.find(b"{")
        require(result.returncode == 0 and start >= 0, "cannot read installed bundle")
        check_device(json.loads(result.stdout[start:]), manifest, test)
        print("Installed release identity and permission grants checked")
    print("Release signatures, profiles and contents match. Entry SHA-256", hashlib.sha256(embedded).hexdigest())
    print("Device authorization checked" if target else "Device authorization was not checked")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("app", type=Path)
    parser.add_argument("hap", type=Path)
    parser.add_argument("--studio", type=Path, default=Path("C:/Program Files/Huawei/DevEco Studio"))
    parser.add_argument("--target", help="connected HDC target to check against the test profile")
    parser.add_argument("--installed", action="store_true", help="also check installed identity and permissions")
    args = parser.parse_args()
    verify_pair(args.app, args.hap, args.studio, args.target, args.installed)
