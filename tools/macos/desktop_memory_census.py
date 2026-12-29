#!/usr/bin/env python3
"""Read HSM status counters and compare service lifetimes without collecting process arguments."""
import argparse
import json
import re
import subprocess
import time
from collections import Counter

from observe_desktop_memory import BUNDLE

FIELDS = ("RssAnon", "RssFile", "RssShmem", "VmSwap", "VmPTE")
ESTIMATE = ("RssAnon", "VmSwap", "VmPTE")


def parse(status, stat, uid, group):
    """Join only complete rows from the requested UID and matching stat names."""
    samples = {}
    for record in re.split(r"(?m)^Name:", status)[1:]:
        name, _, rows = record.partition("\n")
        pid = re.search(r"(?m)^Pid:[ \t]+(\d+)\b", rows)
        owner = re.search(r"(?m)^Uid:[ \t]+(\d+)\b", rows)
        if not pid or pid[1] not in group or not owner or owner[1] != uid:
            continue
        fields = re.findall(r"(?m)^(RssAnon|RssFile|RssShmem|VmPTE|VmSwap):[ \t]+(\d+)[ \t]+kB[ \t]*$", rows)
        if len(fields) != len(FIELDS) or dict(fields).keys() != set(FIELDS):
            continue
        samples[pid[1]] = (name.strip(), {k: int(v) for k, v in fields})
    result = {}
    for line in stat.splitlines():
        pid, _, tail = line.partition(" (")
        name, _, tail = tail.rpartition(") ")
        fields = tail.split()
        if (pid not in samples or name != samples[pid][0] or len(fields) < 20 or
                fields[0] in ("X", "Z") or not fields[19].isdecimal()):
            continue
        # Linux COMM is truncated. Preserve distinct instances of identical
        # names by start tick. No argv, paths, environment or network data.
        label = name.strip("[]")
        if not re.fullmatch(r"[A-Za-z0-9._-]{1,15}", label):
            label = "other"
        result[pid] = dict(name=label, start=fields[19], **samples[pid][1])
    return result


def read(shell, host, uid):
    if not host.isdecimal() or not uid.isdecimal() or int(uid) == 0:
        raise ValueError("invalid HSM host or UID")
    # Match the resident group used by observe_desktop_memory. Zombies
    # have no mm and expose none of the five status counters.
    cmd = ("p=$(ps -A -o PID,UID,RSS | awk '$2==" + uid + " && $3>0 {print $1}'); "
           "test -n \"$p\" || exit 1; "
           "echo $p; for i in $p; do echo /proc/$i/status; done | "
           "xargs grep -hE '^(Name|Pid|Uid|RssAnon|RssFile|RssShmem|VmSwap|VmPTE):' 2>/dev/null; "
           "echo STAT; for i in $p; do echo /proc/$i/stat; done | xargs cat 2>/dev/null; "
           "echo INFO; grep -E '^(MemAvailable|MemFree|Shmem|PageTables|SwapFree|SUnreclaim):' /proc/meminfo")
    ids, _, rest = shell(cmd).partition("\n")
    group = set(ids.split())
    status, _, rest = rest.partition("\nSTAT\n")
    stat, _, info = rest.partition("\nINFO\n")
    rows = parse(status, stat, uid, group)
    if host not in rows or not group or any(not p.isdecimal() for p in group):
        raise ValueError("HSM host absent or incomplete sample")
    return dict(tasks=len(group), missing=len(group)-len(rows), rows=rows,
                hostKiB={k: int(v) for k, v in re.findall(r"(?m)^(\w+):[ \t]+(\d+) kB", info)})


def totals(rows):
    # Raw RSS columns include every mapping in every process. Neither
    # their sum nor the anonymous estimate is a package charge or PSS.
    stats = {k: sum(r[k] for r in rows.values()) for k in FIELDS}
    stats["estimateKiB"] = sum(stats[k] for k in ESTIMATE)
    stats["count"] = len(rows)
    return stats


def compare(initial, current):
    if initial["missing"] or current["missing"]:
        raise ValueError("incomplete census")
    def identities(record):
        return {(pid, r["start"], r["name"]): r for pid, r in record["rows"].items()}
    a, b = identities(initial), identities(current)
    def changes(source, other):
        tasks = {i: source[i] for i in source.keys()-other.keys()}
        return dict(counts=dict(sorted(Counter(r["name"] for r in tasks.values()).items())),
                    totals=totals(tasks))
    common = a.keys() & b.keys()
    stable = Counter()
    for i in common:
        stable[i[2]] += sum(b[i][k]-a[i][k] for k in ESTIMATE)
    return dict(added=changes(b, a), removed=changes(a, b),
                existingDeltaKiB=dict(sorted(stable.items(), key=lambda item: (-item[1], item[0]))),
                deltaKiB=totals(b)["estimateKiB"]-totals(a)["estimateKiB"])


def observe(shell, seconds, interval):
    host = shell("pidof " + BUNDLE)
    if not host.isdecimal():
        raise ValueError("expected one HSM host")
    uid = next((s[1] for line in shell("ps -A -o PID,UID").splitlines()
                if len(s := line.split()) == 2 and s[0] == host), "")
    start = time.monotonic()
    baseline = None
    identity = None
    while True:
        snap = read(shell, host, uid)
        row = snap["rows"][host]
        if identity is None:
            identity = row["start"]
        if identity != row["start"] or shell("pidof " + BUNDLE) != host:
            raise ValueError("HSM host changed")
        elapsed = time.monotonic()-start
        data = dict(seconds=round(elapsed, 2), missing=snap["missing"], hostKiB=snap["hostKiB"],
                    rssAndStatusKiB=totals(snap["rows"]))
        if not snap["missing"]:
            if baseline is None:
                baseline = snap
                data["baseline"] = True
            else:
                diff = compare(baseline, snap)
                # Do not print every stable name or any host process arguments.
                stable = diff.pop("existingDeltaKiB")
                diff["stableDeltaKiB"] = sum(stable.values())
                diff["majorChangesKiB"] = {k: v for k, v in stable.items() if abs(v) >= 4096}
                data["sinceBaseline"] = diff
        yield data
        if elapsed >= seconds:
            return
        time.sleep(min(interval, seconds-elapsed))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True, help="explicit HDC target")
    parser.add_argument("--seconds", type=int, default=0)
    parser.add_argument("--interval", type=int, default=2)
    args = parser.parse_args()
    if not args.target.strip() or args.target.startswith("-") or args.interval < 1 or args.seconds < 0:
        parser.error("specify a target, nonnegative duration and positive interval")

    def shell(command):
        result = subprocess.run(["hdc", "-t", args.target, "shell", command],
                                capture_output=True, check=True, timeout=12)
        return result.stdout.decode("utf-8", "replace").replace("\r", "").strip()

    try:
        for data in observe(shell, args.seconds, args.interval):
            print(json.dumps(data), flush=True)
    except (OSError, subprocess.SubprocessError):
        parser.exit(1, "HDC command failed or timed out\n")
    except ValueError as exc:
        parser.exit(1, str(exc) + "\n")


if __name__ == "__main__":
    main()
