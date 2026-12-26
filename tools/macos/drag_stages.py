"""Summarize HSM drag diagnostics. All frame times are host-side, before display."""
import argparse
from collections import Counter, defaultdict
from datetime import datetime, timedelta
import json
from pathlib import Path
import re
from statistics import mean

GESTURE = re.compile(
    r"macOS drag pid (\d+) down (\d+) first (\d+) last (\d+) up (\d+) moves (\d+) "
    r"gap \d+ peak \d+ lost (\d+) disconnect (\d+) swaps (\d+)")
MAIN = re.compile(r"macOS drag main pid (\d+) down (\d+) .*?cpu_us (\d+)")
FRAME = re.compile(
    r"macOS drag frame pid (\d+) down (\d+) move \d+ swap (\d+) surface \d+ ns "
    r"(\d+) (\d+) (\d+) (\d+) (\d+) (\d+) begin (\d+) panel (\d+) (\d+) (\d+) (\d+) (\d+)")
GAP = re.compile(
    r"macOS drag gap pid (\d+) down (\d+) swap (\d+) previous (\d+) ns (\d+) (\d+)")
SYNC = re.compile(r"macOS drag sync down (\d+) swap (\d+) waits (\d+) signals (\d+) video (\d+) desktop (\d+)")


def distribution(values):
    """Milliseconds, using empirical quantiles at floor((n-1)*p)."""
    if not values:
        return None
    ordered = sorted(values)
    result = dict(n=len(values), mean=round(mean(values), 3))
    for p in (50, 90, 95, 99):
        result[f"p{p}"] = round(ordered[(len(ordered) - 1) * p // 100], 3)
    return result


def analyze(lines, warmups=0, expected=None):
    # Group by process and gesture before pairing. Hilog snapshots can overlap,
    # and the kernel flushes the frame records at button-up in a single burst.
    gestures, cpus, gaps, sync = {}, {}, {}, {}
    frames = defaultdict(dict)
    for line in lines:
        if "macOS drag " not in line:
            continue
        for pattern in (GESTURE, FRAME, GAP, MAIN, SYNC):
            hit = pattern.search(line)
            if not hit:
                continue
            values = tuple(map(int, hit.groups()))
            key = values[:2]
            if pattern is GESTURE:
                gestures[key] = values[2:]
            elif pattern is MAIN:
                cpus[key] = values[2]
            elif pattern is GAP:
                gaps[values[:4]] = values[4:]
            elif pattern is SYNC:
                sync[key] = values[2:]
            else:
                frames[key][values[2]] = values[3:]
            break
    if warmups < 0 or len(gestures) <= warmups:
        raise ValueError("No complete measured gestures")
    if len({pid for pid, _ in gestures}) != 1:
        raise ValueError("Use one WindowServer process per log")
    keys = sorted(gestures)[warmups:]
    if expected is not None and len(keys) != expected:
        raise ValueError(f"Expected {expected} gestures, got {len(keys)}")
    totals = Counter()
    samples = []
    pre_cpu = []
    sync_kinds = Counter()
    for key in keys:
        first, last, up, moves, lost, disc, swaps = gestures[key]
        if not first or not first <= last <= up or first == up or disc:
            raise ValueError("Interrupted or invalid drag")
        totals.update(ms=up-first, moves=moves, swaps=swaps, lost=lost)
        items = sorted(frames[key].items(), key=lambda item: item[1][1])
        totals["frames"] += len(items)
        for swap, _ in items:
            flags = sync.get((key[1], swap))
            if flags is not None:
                sync_kinds["/".join(map(str, flags))] += 1
        for (prev, a), (swap, b) in zip(items, items[1:]):
            inp, submit, take, ready, returned, done, begin, _, service, _, _, serial = b
            # Swap IDs may skip cursor-only updates. The direct panel sequence
            # detects missing presents, readback and resets.
            if not a[-1] or serial != a[-1] + 1:
                totals["discontinuous"] += 1
                continue
            if not (0 < a[4] <= a[5] <= returned <= done and
                    0 < begin <= submit <= take <= ready <= returned and 0 < inp <= submit):
                totals["invalid"] += 1
                continue
            # A negative pre interval means the producer already overlapped
            # the preceding frame. Keep it signed for the time decomposition.
            row = dict(interval=returned-a[4], previous_release=a[5]-a[4], pre=begin-a[5],
                       build=submit-begin, queued=take-submit, event=ready-take,
                       present=returned-ready, service=service, latest_input_age=returned-inp)
            samples.append({k: v / 1e6 for k, v in row.items()})
            gap = gaps.get((*key, swap, prev))
            if gap and gap[0] == row["pre"]:
                pre_cpu.append(gap[1] / 1e6)
    if not samples or not totals["swaps"]:
        raise ValueError("No consecutive direct swaps with complete timestamps")
    report = dict(gestures=len(keys), counts=dict(totals),
                  swaps_per_second=round(1000 * totals["swaps"] / totals["ms"], 2),
                  moves_per_second=round(1000 * totals["moves"] / totals["ms"], 2),
                  cpu_ms_per_swap=None,
                  sync_waits_signals_video_desktop=dict(sync_kinds),
                  paired=len(samples), overlapped=sum(s["pre"] < 0 for s in samples),
                  ms={k: distribution([s[k] for s in samples]) for k in samples[0]})
    if all(cpus.get(k) for k in keys):
        report["cpu_ms_per_swap"] = round(sum(cpus[k] for k in keys) / 1000 / totals["swaps"], 3)
    report["ms"]["pre_cpu"] = distribution(pre_cpu)
    for name, slow in (("below_22ms", False), ("at_least_22ms", True)):
        rows = [s for s in samples if (s["interval"] >= 22) == slow]
        report[name] = dict(n=len(rows), pct=round(100 * len(rows) / len(samples), 2))
        if rows:
            for col in ("pre", "present", "interval"):
                report[name][col] = round(mean(s[col] for s in rows), 3)
    return report


SUMMARY = re.compile(
    r"summary at (\d+\.\d+) trace (\d+) over (\d+\.\d+) s: "
    r"(?:presents: (\d+) answered|rt copied: writable commits (\d+) bytes (\d+) sync (\d+\.\d+) ms)")


def measured_report(lines, start, end, expected=None):
    """Use one marked drag interval. Pair summaries by device trace, never by line order."""
    def timestamp(value):
        return datetime.strptime("2000-" + value, "%Y-%m-%d %H:%M:%S.%f")

    lower = timestamp(start)
    upper = timestamp(end)
    if lower >= upper:
        raise ValueError("Use ordered HiLog timestamps from one year")
    summaries = defaultdict(dict)
    drags = []
    for line in lines:
        if not start <= line[:18] <= end:
            continue
        if "macOS drag " in line:
            drags.append(line)
            continue
        m = SUMMARY.search(line)
        if not m:
            continue
        # Summary periods are rounded to 0.1 s. Discard periods touching
        # either boundary, allowing 50 ms for rounding and log delivery.
        period = float(m[3])
        when = timestamp(line[:18])
        guard = timedelta(milliseconds=50)
        if period <= 0 or when - timedelta(seconds=period) - guard < lower or when + guard > upper:
            continue
        row = summaries[(m[1], m[2], period)]
        if m[4]:
            row["answers"] = int(m[4])
        else:
            row.update(commits=int(m[5]), scanned=int(m[6]), sync_ms=float(m[7]))
    report = analyze(drags, expected=expected)
    paired = [s for s in summaries.values() if "answers" in s and "sync_ms" in s]
    answers = sum(s["answers"] for s in paired)
    total_ms = sum(s["sync_ms"] for s in paired)
    scanned = sum(s["scanned"] for s in paired)
    report["writable_sync"] = dict(
        periods=len(paired), unmatched=len(summaries) - len(paired), answers=answers,
        commits=sum(s["commits"] for s in paired), scanned_bytes=scanned, ms=round(total_ms, 3),
        ms_per_answer=round(total_ms / answers, 4) if answers else None,
        ms_per_gib=round(total_ms * (1 << 30) / scanned, 3) if scanned else None)
    return report


def writer_report(lines, start, end):
    """Analyze late-show records separately from the gesture series."""
    if not start < end:
        raise ValueError("Use ordered HiLog timestamps from one year")
    counts = Counter()
    stages = defaultdict(list)
    flags = Counter()
    seen = set()
    pattern = re.compile(
        r"the present's take (\d+), the buffer's first sight (\d+), its walk (\d+), "
        r"its commit (\d+).*?, its completion (\d+)")
    for line in lines:
        if not start < line[:18] < end or line in seen:
            continue
        sync = SYNC.search(line)
        if sync:
            seen.add(line)
            flags["/".join(sync.groups()[2:])] += 1
        if "a present shown late," not in line:
            continue
        seen.add(line)
        counts["late_records"] += 1
        if "its last writer to finish" in line:
            counts["writer"] += 1
        if "its GPU run not known" in line:
            counts["gpu_unknown"] += 1
        if "surface's fill" in line:
            counts["fill"] += 1
        match = pattern.search(line)
        if match:
            take, first, walk, commit, posted = map(int, match.groups())
            if not first <= walk <= commit <= posted or posted < take:
                counts["out_of_order"] += 1
                continue
            counts["complete"] += 1
            stages["walk"].append((commit - walk) / 1000)
            stages["take_commit"].append((commit - take) / 1000)
            stages["commit_post"].append((posted - commit) / 1000)
            stages["take_post"].append((posted - take) / 1000)
    if not counts["complete"]:
        raise ValueError("No usable late-show writer records in the selected interval")
    return dict(counts=dict(counts), sync_waits_signals_video_desktop=dict(flags),
                ms={k: distribution(v) for k, v in stages.items()})


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("logs", type=Path, nargs="+")
    parser.add_argument("--warmups", type=int, default=0)
    parser.add_argument("--expected", type=int, help="Measured gestures after warmups")
    interval = parser.add_mutually_exclusive_group()
    interval.add_argument("--measured-window", nargs=2, metavar=("START", "END"),
                          help="Use only measured gestures and complete summaries between HiLog timestamps")
    interval.add_argument("--writer-window", nargs=2, metavar=("START", "END"),
                          help="Instead analyze late shows between 'MM-DD HH:MM:SS.mmm' timestamps")
    args = parser.parse_args()
    if args.measured_window and args.warmups:
        parser.error("Exclude warmups when selecting --measured-window")
    result = {}
    for path in args.logs:
        with path.open(encoding="utf-8", errors="replace") as stream:
            if args.measured_window:
                result[str(path)] = measured_report(stream, *args.measured_window, args.expected)
            elif args.writer_window:
                result[str(path)] = writer_report(stream, *args.writer_window)
            else:
                result[str(path)] = analyze(stream, args.warmups, args.expected)
    print(json.dumps(result, indent=2))
