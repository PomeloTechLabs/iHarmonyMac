#!/usr/bin/env python3
"""Observe a freshly started diagnostic HSM build. No install, stop, or volume access."""
import argparse
import json
from pathlib import Path
import re
import subprocess
import time


def fields(line):
    return dict(item.split("=", 1) for item in line.split() if "=" in item)


def groups(shell, lines):
    ids = sorted({int(fields(l)["pid"]) for l in lines if "pid=" in l})
    if not 1 <= len(ids) <= 9 or min(ids) < 1:
        raise ValueError("missing or invalid test PIDs")
    result = {}
    for pid in ids:
        data = shell(f"cat /proc/{pid}/cgroup /proc/{pid}/oom_score_adj").splitlines()
        mem = next((s.split(":", 2)[2] for s in data if ":memory:" in s), None)
        result[str(pid)] = {"mem": mem, "adj": int(data[-1]) if data and data[-1].lstrip("-").isdigit() else None}
    return result


def totals(shell, lines):
    result = {}
    for line in lines:
        row = fields(line)
        if row.get("phase") != "base" or row["role"] == "host":
            continue
        pid = int(row["pid"])
        if pid < 1:
            raise ValueError("invalid worker")
        data = shell(f"hidumper --mem {pid}")
        total = re.search(r"(?m)^\s*Total\s+([\d \t]+)$", data)
        if total:
            result[row["role"]] = [int(n) for n in total[1].split()][:7]
    return result


def report(lines, early, late, before, after):
    """Remove identifiers, verify sample identity, and distinguish unknown limits."""
    rows = [fields(s) for s in lines]
    by_role = {}
    for row in rows:
        if "role" in row and "phase" in row:
            by_role.setdefault(row["role"], {})[row["phase"]] = row
    main = by_role["host"]["base"]
    launched = {r["launch"]: r for r in rows if "launch" in r}
    roles = ("fork", "normal", "sandbox", "uidA", "uidB", "cow")
    if set(launched) != set(roles) or not any(r.get("done") == "1" for r in rows):
        raise ValueError("incomplete run")
    if any(int(r[k]) for r in launched.values() for k in ("modeRc", "uidRc", "rc")):
        raise ValueError("NCP startup failure")
    pids = {s["base"]["pid"] for s in by_role.values()} | {r["pid"] for r in launched.values()}
    if len(pids) != 9 or set(early) != pids or set(late) != pids:
        raise ValueError("missing host, fork parent or worker")
    if any(not g[p]["mem"] or g[p]["adj"] is None for g in (early, late) for p in pids):
        raise ValueError("cannot confirm cgroup or oom_score_adj")
    uids = {main["uid"]: 0}
    output = {}
    for role in roles:
        series = by_role[role]
        base = series["base"]
        if (base["pid"] == launched[role]["pid"]) == (role in ("fork", "cow")):
            raise ValueError("unexpected fork relationship")
        if any(s["pid"] != base["pid"] or s["uid"] != base["uid"] or int(s["rc"]) for s in series.values()):
            raise ValueError("worker changed identity or operation failed")
        if len(before[role]) != 7 or len(after[role]) != 7:
            raise ValueError("missing memory totals")
        output[role] = {
            "uidIndex": uids.setdefault(base["uid"], len(uids)),
            "sameFilesDir": {"1": True, "0": False, "-1": None}[base["sameDir"]],
            "unlimitedRssAndAddressSpace": all(int(base[k]) == 2**64-1 for k in ("rlimitRss", "rlimitAs")),
            "hiDebugKiB": [int(base["hiRss"]), int(base["hiVss"])] if role not in ("fork", "cow") else None,
            "swapKiB": {p: int(series[p]["swap"]) for p in
                        ("base", "idle", "afterCold", "afterPageout", "readback", "released")},
            "anonDeltaKiB": int(series["afterPageout"]["anon"]) - int(series["afterCold"]["anon"]),
            "readMicros": [int(series[k]["micros"]) for k in ("warmRead", "readback", "reread")],
            "pageoutMicros": int(series["pageout"]["micros"]),
            "dumpPssAndSwapPssKiB": [[v[role][0], v[role][6]] for v in (before, after)]
        }
    return {
        "sampledProcesses": len(pids),
        "memoryGroupCounts": [len({v["mem"] for v in g.values()}) for g in (early, late)],
        "stableMembership": all(early[p]["mem"] == late[p]["mem"] for p in pids),
        "oomScoreAdjustments": sorted({g[p]["adj"] for g in (early, late) for p in pids}),
        "uids": len(uids), "readbackVerified": True, "workers": output
    }


def observe(target):
    def shell(cmd):
        run = subprocess.run(["hdc", "-t", target, "shell", cmd], capture_output=True, timeout=10, check=True)
        return run.stdout.decode("utf-8", "replace").replace("\r", "").strip()

    pid = shell("pidof com.pomelotech.hsm")
    if not pid.isdigit():
        raise ValueError("start the probe app first")

    def logs():
        return [l.split("HsmNcpLab:")[-1].strip() for l in
                shell(f"hilog -x -P {pid} -T HsmNcpLab").splitlines() if "HsmNcpLab:" in l]

    def until(marker):
        for _ in range(40):
            data = logs()
            if any(marker in l for l in data):
                return data
            time.sleep(0.5)
        raise ValueError("missing probe phase " + marker)

    active = until("role=cow phase=warmRead")
    early = groups(shell, active)
    before = totals(shell, active)
    swapped = until("role=cow phase=pageout")
    late = groups(shell, swapped)
    after = totals(shell, swapped)
    return report(until("done=1"), early, late, before, after)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True)
    parser.add_argument("--output", required=True, type=Path)
    args = parser.parse_args()
    data = observe(args.target)
    with args.output.open("x", encoding="utf-8") as out:
        json.dump(data, out, indent=2)
        out.write("\n")
