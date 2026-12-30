#!/usr/bin/env python3
"""Audit the actual device HAP or the entry HAP nested in the store APP."""
import argparse
import hashlib
import io
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
from zipfile import ZipFile

from vulkan_profiles import check_renderer


def require(ok, message):
    if not ok:
        raise ValueError(message)


def audit_zip(z):
    names = set(z.namelist())
    require(len(names) == len(z.infolist()), "duplicate ZIP names")
    for name in names:
        require(not name.startswith("/") and "\\" not in name and ".." not in name.split("/"), name)
        require(not name.lower().endswith((".ipsw", ".aea", ".dmg", ".p12", ".p7b",
                                         ".pem", ".cer", ".key", ".provisionprofile")), name)
        require(not any(item in name.lower() for item in (
            "dyld_shared_cache", "kcpassword", "macos-full-import", "shadowhashdata",
            "system/volumes", "macos-pac/", "sign-config", ".mine-native-cache")), name)
    require(sum(i.file_size for i in z.infolist()) < 128 * 1024**2, "unexpected package size")
    require(z.testzip() is None, "ZIP integrity")
    return names


HELPERS = ("mine-desktop-backdrop", "mine-web-start")
UPGRADE_FILES = HELPERS + ("mine-speaker", "mine-speaker.plist")
STORE_BUNDLES = ("com.pomelotech.hsm", "com.pomelotech.iharmonymac")
RELEASE_CODES = {
    "0.1.3": 103, "0.1.4": 104, "0.1.5": 105, "0.1.6": 106, "0.1.7": 107, "0.1.8": 108,
    "0.1.9": 109, "0.1.10": 110, "0.1.11": 111, "0.1.12": 112, "0.1.13": 113, "0.1.14": 114,
    "1.0.4": 115, "1.0.5": 100000005, "1.0.6": 100000006, "1.0.7": 100000007, "1.0.8": 100000008,
}


def audit_unsigned_preview(z):
    # DevEco puts the signing block footer immediately before the ZIP directory.
    z.fp.seek(max(0, z.start_dir - 32))
    footer = z.fp.read(min(z.start_dir, 32))
    require(b"<hap sign block>" not in footer and b"HAP Sig Block 42" not in footer,
            "unexpected signing block in release output")
    summary = json.loads(z.read("pack.info"))["summary"]
    app, modules = summary["app"], summary["modules"]
    require(app["bundleName"] in STORE_BUNDLES and
            RELEASE_CODES.get(app["version"]["name"]) == app["version"]["code"], "release pack.info identity")
    require(len(modules) == 1 and modules[0]["deviceType"] in (["2in1"], ["2in1", "tablet"]) and
            modules[0]["apiVersion"]["compatible"] == 26 and
            modules[0]["apiVersion"]["target"] == 26, "release pack.info target")
    return app["version"]


def packaged_helpers(path):
    def read(module):
        return {name: module.read("resources/resfile/" + name) for name in UPGRADE_FILES}

    with ZipFile(path) as z:
        if path.suffix == ".app":
            with ZipFile(io.BytesIO(z.read("entry-default.hap"))) as hap:
                return read(hap)
        return read(z)


def check_helper_upgrade(runtime, new, prior):
    # This only checks the compiled migration inputs. The device still checks
    # length, content, file type and identity before replacing a managed file.
    for name in HELPERS:
        if new[name] != prior[name]:
            digest = hashlib.sha256(prior[name]).hexdigest()
            require(digest.encode("ascii") in runtime,
                    f"missing prior {name} in runtime: {len(prior[name])} bytes {digest}")

    # mac_audio_install.h verifies the prior binary digest as raw bytes.
    # The prior plist must match the current one byte-for-byte.
    if new["mine-speaker"] != prior["mine-speaker"] or new["mine-speaker.plist"] != prior["mine-speaker.plist"]:
        require(new["mine-speaker.plist"] == prior["mine-speaker.plist"], "incompatible mine-speaker.plist")
        require(len(prior["mine-speaker"]) == 52400 and
                hashlib.sha256(prior["mine-speaker"]).digest() in runtime, "missing prior mine-speaker in runtime")


def check_device_bridge(host, runtime, bytecode, speaker):
    # Older previews have no bridge. A partially rebuilt preview must not
    # pair the new UI with old native libraries or the unmodified driver.
    if b"reportHostDevices" in bytecode or b"mine_devices" in host or b"mine_devices" in runtime:
        require(b"reportHostDevices" in host and b"reportHostDevices" in bytecode and
                b"mine_devices" in host and b"mine_devices" in runtime and b"AppleSmartBattery" in runtime,
                "incomplete host hardware bridge")
        require(speaker.startswith(bytes.fromhex("cffaedfe0c0000010200008008000000")) and
                b"_gGain" in speaker and b"_DoIOOperation" in speaker, "rebuild the arm64e speaker with controls")


def compare_isolated(candidate, isolated):
    """Compare deployed code and helpers. ArkTS intentionally uses separate QA paths."""
    with ZipFile(candidate) as release, ZipFile(isolated) as device:
        a = json.loads(release.read("module.json"))["app"]
        b = json.loads(device.read("module.json"))["app"]
        same_hsm = (a["bundleName"] == "com.pomelotech.hsm" and
                    b["bundleName"] == "com.pomelotech.hsm" and
                    a["versionCode"] == b["versionCode"])
        legacy_pair = (a["bundleName"] == "com.pomelotech.iharmonymac" and
                       b["bundleName"] == "com.pomelotech.iharmony.probe" and
                       a["versionCode"] + 999900 == b["versionCode"])
        require((same_hsm or legacy_pair) and
                a["buildMode"] == b["buildMode"] == "release" and
                a["versionName"] == b["versionName"], "incompatible QA product")
        code = device.read("ets/modules.abc")
        require(all(m in code for m in (b"preview-check", b"iharmonymac_preview_check",
                                        b"ihmac-diagnostics-check")), "QA paths missing")
        require(b"/.discard" not in code, "QA cleanup build is not a test candidate")
        def files(z):
            return {n for n in z.namelist() if n.startswith(("libs/", "resources/resfile/"))}
        names = files(release)
        require(names and names == files(device), "different QA runtime inventory")
        for name in sorted(names):
            require(release.read(name) == device.read(name), f"different QA payload: {name}")
        print("Matched", len(names), "release-mode native libraries and resources")


def check_ui_service(host, runtime):
    for binary in (host, runtime):
        require(b"com.apple.uikitsystemapp\0" in binary, "missing UIKit service routing")


def check_setup_isolation(host, runtime):
    # Both native entry points are linked incrementally. A stale worker
    # library can survive a successful rebuild of the launcher alone.
    for binary in (host, runtime):
        require(not any(marker in binary for marker in
                        (b"macOS setup trial", b"macOS setup disk status sender=",
                         b"macOS setup disk handling pid=", b"macOS setup disk endpoint allocated",
                         b"macOS setup disk notification ", b"macOS setup disk driver start ")),
                "setup experiment in preview")


def check_lookup_isolation(host, runtime, call, store):
    expected = b"mine.abi.lookup\0" in call
    require(all((marker in binary) == expected for binary in (host, runtime)
                for marker in (b"macOS lookup received guest=", b"macOS ABI lookup pid=")),
            "incomplete lookup diagnostics")
    require(not (expected and store), "lookup diagnostics in release")
    require(not (expected and any(b"macOS callback guest=" in binary for binary in (host, runtime))),
            "mixed lookup and callback diagnostics")


def check_callback_isolation(host, runtime, path, note, store):
    expected = b"macOS callback guest=" in host
    require((b"macOS callback guest=" in runtime) == expected and
            all((b"mine.abi.callback\0" in binary) == expected for binary in (path, note)),
            "incomplete callback diagnostics")
    require(not (expected and store), "callback diagnostics in release")
    if expected:
        require(b"Mine.Path.v4.register\0" in path and b"Mine.Notify.v13.register\0" in note,
                "callback registrar mismatch")


def check_network_bridge(host, runtime, helper):
    parts = (host, runtime, helper)
    require(not any(b"mine.desktop.netcheck" in part for part in parts),
            "automatic network diagnostics must not be shipped")
    bridge = b"mine.desktop.dnssd\0"
    if any(bridge in part for part in parts):
        require(all(bridge in part for part in parts) and b"com.apple.dnssd.service\0" in helper,
                "mixed desktop DNS service, rebuild kernel and guest/desktop_network.m")
    marker = b"mine.desktop.resolver\0"
    if not any(marker in part for part in (host, runtime, helper)):
        return  # Entirely pre-bridge package.
    require(all(marker in part and b"IONetworkStack\0" in part and b"IONetworkInterface\0" in part
                for part in (host, runtime)), "network kernel mismatch")
    require(marker in helper and b"_nw_resolver_config_copy_plist_data_ref" in helper,
            "rebuild desktop network helper with guest/build.sh")


def check_preview_renderer(renderer, host, store, code, x90_trial=False):
    if x90_trial:
        require(not store and code == 115 and b"launchd trial=" not in host,
                "X90 trial requires the 1.0.4 first-run debug HAP")
        require(b"x90 begin seq=" in renderer and b"x90 end seq=" in renderer,
                "missing X90 graphics pipeline markers")
    else:
        require(b"x90 begin seq=" not in renderer and b"x90 end seq=" not in renderer,
                "X90 graphics trial requires explicit --x90-trial")
    capped = check_renderer(renderer, allow_ceiling=not store and (x90_trial or b"launchd trial=" in host))
    require(not x90_trial or capped, "X90 trial requires the Vulkan 1.2 test renderer")
    require((b"vk12 ceiling=1.2" in host) == capped,
            "Vulkan preflight and renderer API ceiling differ")


def runtime_files():
    files = {"mine-mount-bindfs", "mine-desktop-backdrop", "mine-web-start", "mine-speaker",
             "mine-speaker.plist", "iHarmony-LICENSE.txt"}
    for job in ("applications", "register", "network", "webstart", "backdrop"):
        files.add("dev.mine.desktop." + job + ".plist")
    for arch in ("", "arm64e/"):
        for path in ("Info.plist", "MacOS/reims-graphics", "Resources/wire-version-3"):
            files.add(arch + "reims-graphics.bundle/Contents/" + path)
    modules = """auabi auregister caabi cfabi libmine_static_key minetlv minetlv_call minetlv_register
        noteabi notecall noteregister pathabi pathcall pathregister sourcecall sourceregister
        swapabi swapcall swapregister vtabi vtnative vtregister""".split()
    files.update("mine-tlv/" + m + ".dylib" for m in modules)
    files.update("mine-tlv/" + m for m in ("bundlefiles", "mine-desktop-network", "cxx.so",
                 "llvm-libcxx-LICENSE.txt", "llvm-libcxxabi-LICENSE.txt", "llvm-libunwind-LICENSE.txt"))
    return files


def check_permissions(module, bundle):
    expected = {"ohos.permission.INTERNET", "ohos.permission.GET_NETWORK_INFO",
                "ohos.permission.FILE_ACCESS_PERSIST"}
    if bundle == "com.pomelotech.hsm":
        expected.add("ohos.permission.kernel.ALLOW_WRITABLE_CODE_MEMORY")
        expected.add("ohos.permission.GET_WIFI_INFO")
    names = [p["name"] for p in module.get("requestPermissions", [])]
    actual = set(names)
    require(len(actual) == len(names), "duplicate permission declaration")
    require(actual == expected,
            f"permissions missing={sorted(expected - actual)} unexpected={sorted(actual - expected)}")


def check_desktop_probe(host, runtime, expected, update_trial=False):
    markers = (b"macOS compat lookup role=", b"macOS compat delegated role=", b"macOS compat necp role=",
               b"macOS compat admission kind=", b"macOS compat fileport used=", b"macOS compat service role=",
               b"macOS compat memory role=")
    require(all((marker in lib) == expected for marker in markers for lib in (host, runtime)),
            "missing or mixed desktop probe" if expected else "unexpected desktop probe in normal package")
    policy = b"macOS launchd event projections="
    observed = b"macOS launchd event manifests opened="
    if any(policy in lib or observed in lib for lib in (host, runtime)):
        require(all(policy in lib and (observed in lib) == expected for lib in (host, runtime)),
                "missing or mixed launchd desktop probe")
    # The exported callee can remain in a release library even if the caller
    # was compiled out. Check the imported-desktop entry point separately.
    trial = (b"macOS update lookup trial claimed=", b".hsm-r17-update-lookup-used",
             b"macOS imported desktop requested update lookup trial")
    require(not update_trial or (expected and all(observed in lib for lib in (host, runtime))),
            "update lookup trial requires the desktop probe")
    require(all((marker in lib) == update_trial for lib in (host, runtime) for marker in trial),
            "missing, mixed or unexpected update lookup trial")


def verify_update_call(text):
    calls = re.findall(r"\bbl\s+0x[0-9a-f]+\s+<([^>]+)>", text)
    claims = [i for i, name in enumerate(calls) if "18claim_update_trialEPKc" in name]
    require(len(claims) == 1 and any("12ikernel_main" in name for name in calls[claims[0]+1:]),
            "update lookup trial call missing from imported desktop entry")


def check_update_lookup_entry(binary):
    """A diagnostic release must actually call the one-shot gate from IHarmonyChild."""
    tool = shutil.which("llvm-objdump")
    if os.getenv("DEVECO_SDK_HOME"):
        folder = Path(os.environ["DEVECO_SDK_HOME"]) / "default/openharmony/native/llvm/bin"
        tool = shutil.which("llvm-objdump", path=str(folder)) or tool
    require(tool, "update lookup trial needs llvm-objdump from the Harmony SDK or PATH")
    with tempfile.TemporaryDirectory(prefix="hsm-entry-") as tmp:
        file = Path(tmp) / "entry.so"
        file.write_bytes(binary)
        text = subprocess.check_output([tool, "--disassemble-symbols=IHarmonyChild", str(file)],
                                       text=True, timeout=30)
    verify_update_call(text)


def audit_hap(z, store, upgrade_from=(), *, x90_trial=False, desktop_probe=False, update_trial=False):
    names = audit_zip(z)
    manifest = json.loads(z.read("module.json"))
    app = manifest["app"]
    code = RELEASE_CODES.get(app["versionName"])
    require(code is not None, "preview version")
    if code >= 115:
        identity = ("com.pomelotech.hsm", code, "release" if store else "debug")
    else:
        identity = ("com.pomelotech.iharmonymac", code, "release") if store else (
            "com.pomelotech.iharmony.probe", code + 999900, "debug")
    require((app["bundleName"], app["versionCode"], app["buildMode"]) == identity, "product")
    require(bool(app.get("debug")) != store, "version/debug")
    if store:
        version = audit_unsigned_preview(z)
        require(version == {"name": app["versionName"], "code": code}, "release module version mismatch")
        require(manifest["module"]["deviceTypes"] in (["2in1"], ["2in1", "tablet"]), "untested store device type")
    bytecode = z.read("ets/modules.abc")
    require(not any(marker in bytecode for marker in
                    (b"preview-check", b"iharmonymac_preview_check", b"ihmac-diagnostics-check",
                     b"MacCleanQA", b".ihmac-pretest", b".ihmac-test-finished", b"/.discard")),
            "fixture or volume maintenance code in preview")
    check_permissions(manifest["module"], app["bundleName"])
    libs = {"lib" + key + ".so" for key in ("c++_shared", "iharmony", "iharmony_gpu",
            "iharmony_runtime", "iharmony_speaker", "mine_restore", "reims_vgpu")}
    prefix = "libs/arm64-v8a/"
    host = z.read(prefix + "libiharmony.so")
    observer = b"gui/501/dev.mine.desktop.backdrop\0" in z.read("resources/resfile/mine-tlv/mine-desktop-network")
    require(observer == (b"launchd trial=session" in host), "session trial helper mismatch")
    require(not store or b"launchd trial=" not in host, "launchd trial in store package")
    if b"surface trial capacityKiB=" in host:
        require(not store and b"launchd trial=session" in host, "unexpected surface pool trial")
    renderer = z.read(prefix + "libreims_vgpu.so")
    check_preview_renderer(renderer, host, store, code, x90_trial)
    require(b"isolated fixture cleanup" not in host, "fixture cleanup in host")
    require(not any(marker in host for marker in
                    (b"mine_decoder_check", b"mine_decoder_present", b"NV12-to-RGBA texture readbacks=")),
            "codec test in host")
    require({n for n in names if n.startswith("libs/")} == {prefix + f for f in libs}, "native libraries")
    gpu = z.read(prefix + "libiharmony_gpu.so")
    require(b"INFO reims_vgpu::pipeline: cache saved bytes=" in gpu and
            b"gpu cache saved bytes=" in host, "missing pipeline cache save reporting")
    require(b"OHOS panel nv12 samples=" in gpu, "missing video input diagnostics")
    require(b"takeDiagnosticLog" in host and
            b"idroid_panel_event" in gpu and b"mac-export-logs" in z.read("ets/modules.abc") and
            b"mac-share-logs" in z.read("ets/modules.abc"), "missing diagnostic export")
    require(b"reims_vgpu::pipeline" in z.read(prefix + "libreims_vgpu.so"), "rebuild with gpu/build-ohos.sh")
    require(b"icon-render-v1: BGRA8 storage via RGBA8" in z.read(prefix + "libreims_vgpu.so") and
            b"macOS icon render v1 indexes=" in z.read(prefix + "libiharmony_runtime.so") and
            b"macOS volume icon v1 installed=" in z.read(prefix + "libiharmony_runtime.so"),
            "rebuild renderer and stage icon index upgrade")
    require(b"reims_vgpu::startup" in z.read(prefix + "libreims_vgpu.so") and
            b"reims_vgpu::startup" in gpu and b"gpu init state=" in host and
            b"system memory totalKiB" in z.read("ets/modules.abc"), "missing startup diagnostics")
    require(b"mac-vulkan-summary" in z.read("ets/modules.abc") and b"vk12 api=" in host and
            b"web pages=" in host, "missing graphics or web diagnostics")
    require((b"vk12 renderPassReadback=" in host) == (not store), "legacy GPU test policy")
    require((b"OHOS panel writer pending" in gpu) == (not store), "GPU detail policy")
    require(b"TEST ONLY force panel fallback" not in gpu, "forced panel failure in GPU host")
    require(b"OHOS panel recovered" in gpu, "missing direct panel recovery")
    require(b"preview Apps icons loaded=" in z.read("resources/resfile/mine-desktop-backdrop"),
            "stale desktop helper: rebuild with build_backdrop.sh")
    require(b"MinePrepareDesktopIPSW\0" in z.read(prefix + "libmine_restore.so"), "import entry")
    runtime = z.read(prefix + "libiharmony_runtime.so")
    check_desktop_probe(host, runtime, desktop_probe, update_trial)
    if update_trial:
        for binary in (host, runtime):
            check_update_lookup_entry(binary)
    if code >= 114:
        for binary in (host, runtime):
            require(b"macOS resident samples fresh=" in binary and b"macOS fault site pid=" in binary,
                    "missing service samples or guest fault reporting")
        require(b"guest resident samples fresh=" in host and b"installApplicationFd" in bytecode,
                "missing service sample collector or application picker")
    if code >= 100000005:
        require(b"MineInstallApplicationDMG\0" in z.read(prefix + "libmine_restore.so") and
                b"installApplicationFd" in host and b"mac-install-dmg" in bytecode, "missing generic DMG installer")
        require(not any("wechat.app/" in n.lower() or n.lower().endswith(("wechat.tar.gz", "wechat.meta"))
                        for n in names), "unexpected third-party application")
    elif code >= 113:
        install = b"MineInstallApplicationDMG\0" if code >= 114 else b"MineInstallWeChatDMG\0"
        entry = b"installApplicationFd" if code >= 114 else b"installWeChatFd"
        require(install in z.read(prefix + "libmine_restore.so") and
                entry in host and b"mac-install-wechat" in bytecode and
                b"xWeChatMac_universal_4.2.1.98_270690.dmg" in bytecode, "missing DMG installer")
        require(not any("wechat.app/" in n.lower() or n.lower().endswith(("wechat.tar.gz", "wechat.meta"))
                        for n in names), "unexpected third-party application")
    if code >= 112:
        for binary in (host, runtime):
            require(b'"$@" &amp;\n      registrar=$!' in binary and b'wait "$registrar"' in binary and
                    b'"$@"\n      for delay in 7 2 3 4 6' in binary,
                    "missing independent desktop startup or previous registration job")
    if code >= 106:
        check_ui_service(host, runtime)
        require(b"gpu boot compat=" in host and b"/macos-compat-gpu" in host and
                b"compat login armed" in host and b"first login finder" in host and
                b"mac-compat-launch" in bytecode and b"mac-image-compat-launch" in bytecode and
                b"boot readbacks" in bytecode, "missing compatibility startup or recovery diagnostics")
    if code >= 105 and store:
        for binary in (host, runtime):
            require(b"macOS ARM64 library TLV image=" not in binary and
                    b"macOS progress database guest=" not in binary, "development instrumentation in preview")
            require(b"com.apple.ContainerMigrationService" in binary and
                    b"macOS container migration slot=" in binary, "missing container startup admission")
        require(b"/var/run/systemkeychaincheck.socket" in runtime and
                b"com.apple.spotlight.IndexAgent" in runtime, "missing local service dependencies")
    network = z.read("resources/resfile/mine-tlv/mine-desktop-network")
    check_network_bridge(host, runtime, network)
    if code >= 100000007:
        require(b"dev.mine.desktop.wifi" in network and
                b"_SCDynamicStoreKeyCreateNetworkServiceEntity" in network and
                all(b"IO80211InterfaceRole" in lib and b"macOS account gate kind=" in lib
                    for lib in (host, runtime)), "rebuild network helper and account-aware desktop")
        require(b"macShareWifiName" in bytecode and b"macHostWifiNetId" in bytecode,
                "missing per-connection Wi-Fi consent")
        probes = (b"macOS bridge service published=", b"macOS settings store focus=", b"macOS host health type=",
                  b"macOS account gate usage=", b"macOS curl page", b"macOS curl map")
        require(not any(marker in lib for marker in probes for lib in (host, runtime)),
                "unexpected development probes")
    if code >= 104:
        require(b"macOS subreaper errno=" in runtime and b"macOS desktop WebKit warmup suppressed=" in runtime and
                b"gpu display requested=" in host and b"native crash frame " in bytecode,
                "missing startup stability or crash diagnostics")
        require(not store or b"macOS WebContent swap candidate" not in runtime, "experimental service budget in release")
    require(not any(marker in runtime for marker in
                    (b"macos-session-icon-trial", b"mineX", b"icon backing %", b"icon compute %")),
            "unexpected icon cache experiment")
    check_setup_isolation(host, runtime)
    check_lookup_isolation(host, runtime, z.read("resources/resfile/mine-tlv/minetlv_call.dylib"), store)
    check_callback_isolation(host, runtime, z.read("resources/resfile/mine-tlv/pathregister.dylib"),
                             z.read("resources/resfile/mine-tlv/noteregister.dylib"), store)
    helpers = {name: z.read("resources/resfile/" + name) for name in UPGRADE_FILES}
    check_device_bridge(host, runtime, bytecode, helpers["mine-speaker"])
    for previous in upgrade_from:
        check_helper_upgrade(runtime, helpers, packaged_helpers(previous))
    require(b"first login restarting" in host and b"/.first-desktop-login" in host and
            b"anchored=1 delayed=1" in runtime, "missing first-login recovery")
    require(b"cf00f6a88cd95bfc7a99fd32f497c8a3fd43d093395339fa8e8c3eb9edc8e3ea" in runtime and
            b"video decoder profile verified=" in host and
            not any(n.endswith("VTDecoderSandboxProfile.sb") for n in names),
            "expected verified imported decoder profile, never a bundled profile")
    require((b"macOS panel swap id=" in runtime) == (not store), "swap detail policy")
    require(b"macOS local desktop PCM" in runtime, "desktop policy")
    require(b"macOS PTY input method ready " in runtime, "backdrop run-loop signal")
    require(b"mine.desktop.dock" in runtime and b"macOS desktop dock window" in host and
            b"mine.desktop.dock" in z.read("resources/resfile/mine-desktop-backdrop"), "Dock readiness signal")
    require(b"native system images prepared" in runtime, "local slice cache")
    files = runtime_files()
    expected = {"resources/resfile/" + f for f in files}
    actual = {n for n in names if n.startswith("resources/resfile/")}
    require(actual == expected, "resource mismatch: " + repr(actual ^ expected))
    other = {"module.json", "resources.index", "resources/base/media/app_icon.png",
             "resources/base/profile/main_pages.json", "ets/modules.abc", "pkgContextInfo.json", "pack.info"}
    if not store:
        other.update({".pages.info", "ets/sourceMaps.map"})
    allowed = expected | {prefix + f for f in libs} | other
    require(names == allowed, "unexpected module contents: " + repr(names ^ allowed))
    print(app["bundleName"], app["versionName"], app["buildMode"], len(files), "runtime files")
    return {"name": app["versionName"], "code": app["versionCode"]}


def audit(path, upgrade_from=(), *, x90_trial=False, desktop_probe=False, update_trial=False):
    require(not x90_trial or path.suffix == ".hap", "X90 trial requires a debug HAP")
    with ZipFile(path) as z:
        if path.suffix == ".app":
            names = audit_zip(z)
            require(names == {"entry-default.hap", "pack.info", "pac.json"}, "unexpected APP contents")
            version = audit_unsigned_preview(z)
            with ZipFile(io.BytesIO(z.read("entry-default.hap"))) as module:
                require(audit_hap(module, True, upgrade_from, desktop_probe=desktop_probe,
                                  update_trial=update_trial) == version,
                        "APP and entry version mismatch")
        else:
            # The release APP's only module may also be sent to a HAP signer.
            app_info = json.loads(z.read("module.json"))["app"]
            store = app_info["buildMode"] == "release" and not bool(app_info.get("debug"))
            audit_hap(z, store, upgrade_from, x90_trial=x90_trial, desktop_probe=desktop_probe,
                      update_trial=update_trial)
    print(hashlib.sha256(path.read_bytes()).hexdigest(), path.name)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("packages", nargs="+", type=Path)
    parser.add_argument("--x90-trial", action="store_true",
                        help="require a first-run debug HAP with the X90 graphics probe")
    parser.add_argument("--desktop-probe", action="store_true",
                        help="require the local Settings and WebKit diagnostic build")
    parser.add_argument("--update-lookup-trial", action="store_true",
                        help="require the one-boot native softwareupdated trial with --desktop-probe")
    parser.add_argument("--upgrade-from", type=Path, action="append", default=[],
                        help="check the candidate against a previous preview HAP or APP")
    parser.add_argument("--compare-isolated", type=Path,
                        help="also compare a release HAP with an isolated release-mode device HAP")
    args = parser.parse_args()
    if args.compare_isolated and (len(args.packages) != 1 or args.packages[0].suffix != ".hap"):
        parser.error("--compare-isolated requires a single release HAP")
    for package in args.packages:
        audit(package, args.upgrade_from, x90_trial=args.x90_trial, desktop_probe=args.desktop_probe,
              update_trial=args.update_lookup_trial)
        if args.compare_isolated:
            compare_isolated(package, args.compare_isolated)
