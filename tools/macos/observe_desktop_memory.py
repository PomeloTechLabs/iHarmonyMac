#!/usr/bin/env python3
"""Read-only HSM desktop checks. Print aggregate JSON lines, never raw device output."""
import argparse
import json
import re
import subprocess
import time


BUNDLE = "com.pomelotech.hsm"
DESKTOP = ("Finder", "Dock", "WindowServer")


def read_footprint(shell, uid, group, selected):
    # One read per process, batched into a single HDC call. Never sum RSS:
    # every guest maps the same executable cache. This raw estimate still
    # includes inherited anonymous pages, the host and any renderer workers.
    keys = ("RssAnon", "VmPTE", "VmSwap")
    status = shell("grep -hE '^(Pid|Uid|RssAnon|VmPTE|VmSwap):' "
                   + " ".join(f"/proc/{pid}/status" for pid in group) + " 2>/dev/null")
    samples = {}
    for record in re.split(r"(?m)^Pid:", status)[1:]:
        pid, _, rows = record.partition("\n")
        pid = pid.strip()
        owner = re.search(r"(?m)^Uid:[ \t]+([0-9]+)\b", rows)
        if pid not in group or not owner or owner[1] != uid:
            continue
        fields = re.findall(r"(?m)^(RssAnon|VmPTE|VmSwap):[ \t]+([0-9]+)[ \t]+kB[ \t]*$", rows)
        values = dict(fields)
        if len(fields) == len(values) == len(keys):
            samples[pid] = tuple(int(values[k]) for k in keys)
    if not all(pid in samples for pid in selected.values()):
        raise ValueError("incomplete status for tracked processes")
    return {
        "missingStatus": len(group) - len(samples),
        "anonKiB": sum(v[0] for v in samples.values()),
        "pageTablesKiB": sum(v[1] for v in samples.values()),
        "swapKiB": sum(v[2] for v in samples.values()),
        "swappedTasks": sum(v[2] > 0 for v in samples.values()),
        "trackedSwapKiB": {name: samples[pid][2] for name, pid in selected.items()},
        "trackedFootprintKiB": {name: sum(samples[pid]) for name, pid in selected.items()},
    }


def snapshot(shell, required, footprint=False, cpu=False):
    host = shell("pidof " + BUNDLE)
    if not host.isdecimal():
        raise ValueError("expected one HSM host")
    rows = {}
    for line in shell("ps -A -o PID,UID,RSS,COMM").splitlines():
        fields = line.split(None, 3)
        if len(fields) == 4 and all(f.isdecimal() for f in fields[:3]):
            pid, uid, rss, name = fields
            if int(rss):
                rows[pid] = (uid, name.strip("[]"))
    if host not in rows:
        raise ValueError("host absent from process table")
    group = {pid: name for pid, (uid, name) in rows.items() if uid == rows[host][0]}
    selected = {"host": host}
    for app in (*DESKTOP, *required):
        # Linux COMM is limited to 15 bytes, e.g. Activity Monito.
        matches = [pid for pid, name in group.items() if name == app[:15]]
        if len(matches) != 1:
            raise ValueError(f"expected one live {app} process")
        selected[app] = matches[0]
    if len(set(selected.values())) != 1 + len(DESKTOP) + len(required):
        raise ValueError("duplicate or ambiguous process name")

    stats = read_footprint(shell, rows[host][0], group, selected) if footprint else {}
    # Field 22 distinguishes PID reuse even with an identical name.
    starts, ticks, faults = {}, {}, {}
    for line in shell("cat " + " ".join(f"/proc/{p}/stat" for p in selected.values())).splitlines():
        pid, _, rest = line.partition(" (")
        comm, _, data = rest.rpartition(") ")
        fields = data.split()
        if (pid in group and comm == group[pid] and len(fields) >= 20
                and fields[0] not in ("Z", "X") and fields[19].isdecimal()):
            starts[pid] = fields[19]
            # Fields 10 and 12, excluding child faults. A major fault
            # can also correspond to a file read, not just swap-in.
            if footprint and fields[7].isdecimal() and fields[9].isdecimal():
                faults[pid] = (int(fields[7]), int(fields[9]))
            # Fields 14 and 15 count all the threads in this process.
            # Exclude children, which can themselves be tracked here.
            if cpu and fields[11].isdecimal() and fields[12].isdecimal():
                ticks[pid] = int(fields[11]) + int(fields[12])
    if starts.keys() != set(selected.values()):
        raise ValueError("could not confirm live process identities")
    if footprint:
        if faults.keys() != starts.keys():
            raise ValueError("incomplete fault counters")
        stats["faults"] = {name: faults[pid] for name, pid in selected.items()}
    if cpu:
        if ticks.keys() != starts.keys():
            raise ValueError("incomplete CPU counters")
        stats["cpuTicks"] = {name: ticks[pid] for name, pid in selected.items()}
    return {name: (pid, starts[pid]) for name, pid in selected.items()}, set(group), stats


def group_memory(dump, tracked, before, after):
    # hidumper lists processes under several headings. SwapPss is included.
    pattern = (r"^[ \t]*(\d+)[ \t]+(\d+)\([ \t]*(\d+) in SwapPss\)[^\n]*?[ \t]+"
               + re.escape(BUNDLE) + r"(?::\S+)?[ \t]*$")
    samples = {}
    for pid, pss, swap in re.findall(pattern, dump, re.MULTILINE):
        if pid in before or pid in after:
            samples.setdefault(pid, (int(pss), int(swap)))
    if not all(pid in samples for pid, _ in tracked.values()):
        raise ValueError("incomplete hidumper output for tracked processes")
    small = [p for p, _ in samples.values() if p < 50 * 1024]
    return {
        "sampled": len(samples), "missingStable": len((before & after) - samples.keys()),
        "pssKiB": sum(p for p, _ in samples.values()),
        "trackedPssKiB": {name: samples[pid][0] for name, (pid, _) in tracked.items()},
        "swapPssKiB": sum(s for _, s in samples.values()),
        "below50MiB": len(small), "below50MiBPssKiB": sum(small),
    }


def observe(shell, apps, seconds, interval, pss, footprint=False, cpu=False):
    if cpu:
        frequency = shell("getconf CLK_TCK")
        if not frequency.isdecimal() or int(frequency) <= 0:
            raise ValueError("could not read device clock tick rate")
        hz = int(frequency)
    initial, before, stats = snapshot(shell, apps, footprint, cpu)
    if footprint and not pss:
        last_faults = stats["faults"]
        first_faults = {name: list(pair) for name, pair in last_faults.items()}
    if cpu:
        baseline = previous = stats["cpuTicks"]
    start = time.monotonic()
    if pss:
        dump = shell("hidumper --mem | grep -F " + BUNDLE)
        elapsed = time.monotonic() - start
        current, after, end = snapshot(shell, apps, footprint)
        if current != initial:
            raise ValueError("tracked process changed during hidumper")
        result = group_memory(dump, initial, before, after)
        result.update(dumpSeconds=round(elapsed, 1), joined=len(after-before), left=len(before-after))
        if footprint:
            # Bound the slow, non-atomic PSS scan with two cheap reads.
            # Do not add or subtract the estimates: their coverage and
            # accounting of shared and swapped pages differ.
            for key, group, sample in (("before", before, stats), ("after", after, end)):
                sample.pop("faults")
                sample["residentTasks"] = len(group)
                sample["footprintKiB"] = sum(sample[k] for k in ("anonKiB", "pageTablesKiB", "swapKiB"))
                result[key] = sample
        yield result
        return

    current, group = initial, before
    while True:
        if current != initial:
            changed = [name for name in initial if current[name] != initial[name]]
            raise ValueError("process restarted: " + ", ".join(changed))
        elapsed = time.monotonic() - start
        if footprint:
            faults = stats.pop("faults")
            for index, key in enumerate(("trackedMinorFaults", "trackedMajorFaults")):
                # On Pro S these counters sometimes fall for a live process.
                # Invalidate only that series for the rest of this watch.
                stats[key] = {}
                for name, pair in faults.items():
                    if pair[index] < last_faults[name][index]:
                        first_faults[name][index] = None
                    baseline_faults = first_faults[name][index]
                    stats[key][name] = None if baseline_faults is None else pair[index] - baseline_faults
            last_faults = faults
        if cpu:
            ticks = stats.pop("cpuTicks")
            if any(ticks[name] < previous[name] for name in ticks):
                raise ValueError("CPU counter moved backwards")
            stats["trackedCpuSeconds"] = {
                name: round((value - baseline[name]) / hz, 4) for name, value in ticks.items()
            }
            previous = ticks
        yield {"seconds": round(elapsed, 2), "tracked": len(current), "residentTasks": len(group), **stats}
        if elapsed >= seconds:
            return
        time.sleep(min(interval, seconds - elapsed))
        current, group, stats = snapshot(shell, apps, footprint, cpu)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--target", required=True, help="explicit HDC target")
    parser.add_argument("--app", action="append", default=[], help="also track this process (repeatable)")
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--seconds", type=int, default=0, help="watch the same processes for this long")
    mode.add_argument("--pss", action="store_true", help="one group PSS reading, may take a minute")
    parser.add_argument("--footprint", action="store_true",
                        help="sample group anonymous, page tables, swap and tracked process faults")
    parser.add_argument("--cpu", action="store_true",
                        help="include CPU seconds since the first reading for each tracked process")
    parser.add_argument("--interval", type=int, default=45)
    args = parser.parse_args()
    if args.pss and args.cpu:
        parser.error("use --cpu separately from --pss")
    if not args.target.strip() or args.target.startswith("-") or args.seconds < 0 or args.interval < 1:
        parser.error("specify a target, nonnegative duration and positive interval")
    if any(not name.isascii() or not name.isprintable() or not name.strip() for name in args.app):
        parser.error("use ASCII process names as shown by ps")

    def shell(command):
        try:
            timeout = 120 if command.startswith("hidumper") else 10
            result = subprocess.run(["hdc", "-t", args.target, "shell", command],
                                    capture_output=True, check=True, timeout=timeout)
        except (OSError, subprocess.SubprocessError):
            raise ValueError("HDC command failed or timed out") from None
        return result.stdout.decode("utf-8", "replace").replace("\r", "").strip()

    try:
        for row in observe(shell, args.app, args.seconds, args.interval, args.pss, args.footprint, args.cpu):
            print(json.dumps(row), flush=True)
    except ValueError as error:
        parser.exit(1, str(error) + "\n")


if __name__ == "__main__":
    main()
