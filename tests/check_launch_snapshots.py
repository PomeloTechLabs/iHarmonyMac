#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Run the HarmonyOS launchd file path on Linux using an unmodified 26B131 restore.

Requires clang++, OpenSSL, and debugfs for --ext4. Only temporary copies are changed.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import os
import plistlib
from pathlib import Path
import re
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/macos"))
from audit_builtin_services import Firmware


def compile_replay(tmp, trial):
    exe = tmp / "launch-snapshots"
    flags = [os.getenv("CXX", "clang++"), "-std=c++20", "-O1", "-ffunction-sections",
             "-fdata-sections", "-Ikernel"]
    if trial:
        flags.append("-DMINE_UPDATE_LOOKUP_TRIAL")
    # Only system_jobs.cpp uses the HarmonyOS headers and digest API.
    obj = tmp / "jobs.o"
    subprocess.run([*flags, "-D__OHOS__", "-Dregs=gregs", "-DMINE_DESKTOP_PROBE",
                    "-Itests/host_include", "-c", "kernel/system_jobs.cpp", "-o", obj],
                   cwd=ROOT, check=True)
    subprocess.run([*flags, "-Wl,--gc-sections", "tests/integration/mac_launch_snapshots.cpp",
                    obj, "kernel/path.cpp", "kernel/darwin.cpp", "kernel/host_memory.cpp",
                    "kernel/shm.cpp", "kernel/log.cpp", "-lcrypto", "-o", exe], cwd=ROOT, check=True)
    return exe


def replay(firmware, tmp, trial=False):
    exe = compile_replay(tmp, trial)
    root, scratch = tmp / "system", tmp / "scratch"
    scratch.mkdir()
    saved = {}
    runs = 0

    def copy_set(source, limit):
        text = (ROOT / "kernel" / source).read_text(encoding="utf-8")
        paths = re.findall(r'"(/System/Library/[\w./-]+\.plist)"', text)
        files = []
        with ThreadPoolExecutor(max_workers=5) as pool:
            for name, raw in zip(paths, pool.map(lambda p: firmware.regular_bytes(p, limit), paths)):
                file = root / name[1:]
                if not raw or ".." in file.parts or file in saved:
                    raise ValueError(f"Missing or unexpected 26B131 input {name}")
                file.parent.mkdir(parents=True, exist_ok=True)
                file.write_bytes(raw)
                saved[file] = raw
                files.append(file)
        return files

    def run(mode, app=None):
        nonlocal runs
        env = {k: v for k, v in os.environ.items() if not k.startswith("MINE_")}
        args = [exe, root, scratch, mode]
        if app:
            args.append(app)
        proc = subprocess.run(args, capture_output=True, timeout=20,
                              cwd=tmp, env=env)
        if proc.returncode:
            print(proc.stderr.decode(errors="replace")[-1024:], file=sys.stderr)
            proc.check_returncode()
        indices = sorted(re.findall(rb"on-demand launchd open=(\d+)", proc.stderr))
        assert indices == ([b"0", b"1", b"2", b"3"] if mode in ("settings", "full", "trial") or mode.startswith("dns") else [])
        counts = re.findall(rb"event manifests opened=(\d+)", proc.stderr)
        if mode in ("full", "trial") or mode.startswith("dns"):
            assert counts and int(counts[-1]) == len(events) + (mode == "trial")
        else:
            assert not counts
        runs += 1

    settings = copy_set("mac_launch_demand.h", 3 << 20)
    assert len(settings) == 4
    # The stock launchd cache keys both domains by absolute path under LaunchDaemons.
    replay = "/System/Library/LaunchAgents/com.apple.replayd.plist"
    raw = firmware.regular_bytes(replay, 64 << 10)
    agent = plistlib.loads(raw)
    cache = plistlib.loads(saved[root / "System/Library/xpc/launchd.plist"])
    assert cache["LaunchDaemons"][replay] == agent
    assert agent["Label"] == "com.apple.replayd" and "com.apple.replayd" in agent["MachServices"]
    assert not any(agent.get(key) for key in ("KeepAlive", "RunAtLoad", "LaunchEvents", "Disabled"))
    assert firmware.program("/usr/libexec/replayd")["file"] == "executable"
    file = root / replay[1:]
    file.parent.mkdir(parents=True, exist_ok=True)
    file.write_bytes(raw)
    saved[file] = raw
    run("settings")
    run("nodisplay")
    run("standard")
    for file in settings:
        raw = saved[file]
        file.write_bytes(raw[:3] + bytes([raw[3] ^ 1]) + raw[4:])
        run("fallback")
        file.write_bytes(raw[:20])
        run("fallback")
        file.unlink()
        run("fallback")
        real = file.with_suffix(".real")
        real.write_bytes(raw)
        file.symlink_to(real.name)
        run("fallback")
        file.unlink()
        real.rename(file)
    run("settings")

    events = copy_set("mac_launch_events.inc", 64 << 10)
    assert events
    run("full")
    run("full")  # reuse the existing immutable scratch files
    run("standard")
    run("nodisplay")
    for file in events:
        file.write_bytes(saved[file][:15])
        run("settings")
        file.write_bytes(saved[file])
    file = events[-1]
    file.unlink()
    run("settings")
    file.symlink_to(events[0])
    run("settings")
    file.unlink()
    file.write_bytes(saved[file])
    for file in settings:
        file.write_bytes(saved[file][:22])
        run("fallback")
        file.write_bytes(saved[file])
    run("full")
    corrupt = next(iter(scratch.iterdir()))
    corrupt.chmod(0o600)
    corrupt.write_bytes(b"bad")
    corrupt.chmod(0o400)
    run("settings")
    assert corrupt.read_bytes() == b"bad"
    corrupt.unlink()
    run("full")
    if trial:
        updater, = copy_set("mac_update_trial.inc", 64 << 10)

        def new_app():
            app = tmp / f"app-{runs}"
            app.mkdir()
            return app

        app = new_app()
        run("interrupted", app)
        run("full", app)
        run("full", tmp / "nonexistent")
        app = new_app()
        updater.write_bytes(saved[updater][:19])
        run("full", app)
        updater.write_bytes(saved[updater])
        run("full", app)  # a failed claim cannot rearm the next boot
        app = new_app()
        events[0].write_bytes(saved[events[0]][:12])
        run("settings", app)
        events[0].write_bytes(saved[events[0]])
        run("full", app)
        app = new_app()
        marker = app / ".hsm-r17-update-lookup-used"
        marker.symlink_to(updater)
        run("full", app)
        assert marker.is_symlink()
        app = new_app()
        run("trial", app)
        run("full", app)
        # A clean session cache does not grant another activation.
        scratch = tmp / "second-session"
        scratch.mkdir()
        run("full", app)
    # Only a complete, matching pair of snapshots may transfer DNS.
    if not trial:
        mdns, = copy_set("mac_dns_jobs.h", 64 << 10)
        job = root / "Library/LaunchDaemons/dev.mine.desktop.network.plist"
        job.parent.mkdir(parents=True, exist_ok=True)
        job.write_bytes((ROOT / "guest/jobs" / job.name).read_bytes().replace(b"\r\n", b"\n"))
        saved[job] = job.read_bytes()
        helper = root / "Library/MineTLV/mine-desktop-network"
        helper.parent.mkdir(parents=True, exist_ok=True)
        helper.write_bytes(b"old")
        run("dns-fallback")
        helper.write_bytes(b"mine.desktop.dnssd\0com.apple.dnssd.service\0")
        run("dns")
        run("dns-off")
        for file in (job, mdns):
            file.write_bytes(saved[file][:-1])
            run("dns-fallback")
            file.write_bytes(saved[file])
        run("dns")
    assert all(file.read_bytes() == raw for file, raw in saved.items())
    print(f"PASS {runs} isolated runs, {len(events)} event files. Original copies intact.")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    source = parser.add_mutually_exclusive_group(required=True)
    source.add_argument("--root", type=Path)
    source.add_argument("--ext4", type=Path)
    parser.add_argument("--update-lookup-trial", action="store_true",
                        help="also test the one-time update provider and a full restart")
    args = parser.parse_args()
    if not __debug__:
        parser.error("run with assertions enabled")
    with tempfile.TemporaryDirectory(prefix="hsm-launch-") as folder:
        replay(Firmware(root=args.root, ext4=args.ext4), Path(folder), args.update_lookup_trial)
