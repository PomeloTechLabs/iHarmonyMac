#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""Summarize the numeric desktop probe from one boot's kernel or HiLog stream.

Read stdin by default. No raw lines, log prefixes, names or addresses are
exported. Counters can be process-local and sparsely sampled. A missing
reply sample is not proof that a request failed.
"""
import argparse
import json
import re
import sys


ROLES = ("other", "settings", "siri_pane", "safari", "networking", "content")
MEMORY_ROLES = ROLES + ("launchd", "runningboardd")
MEMORY_OPS = {
    1: "priority_list", 2: "set_priority", 7: "set_limits", 8: "get_limits",
    14: "elevate", 15: "unelevate", 16: "set_managed", 17: "get_managed",
    35: "priority_list_v2", 100: "group", 101: "vm_pressure", 102: "pressure_level",
    103: "available_level", 104: "swap_usage", 105: "spawn_attributes",
    106: "priority_assertion", 107: "get_level",
}
REQUESTS = ("service", "app", "pane", "web", "terminal")
DECISIONS = ("initial", "alternate", "denied", "task_failed")
LOOKUPS = ("requested", "with_port", "without_port", "other")
SERVICE = ("sent", "reply", "abandoned", "unclassified")
FIELDS = {
    "lookup": "role service stage count",
    "service": "role service stage call elapsedMs count",
    "admission": "kind decision limit inside outside exited pending capacity crowded throttle count",
    "fileport": "used peak capacity attempts failures errno",
    "necp": "role op err count",
    "delegated": "role count",
    "memory": "role op err count",
}
PATTERNS = {
    name: re.compile(name + "".join(r" " + key + r"=(0|[1-9][0-9]{0,9})" for key in keys.split()))
    for name, keys in FIELDS.items()
}


def summarize(lines):
    data = {}

    def sample(category, key, count, **maxima):
        bucket = data.setdefault(category, {}).setdefault(key, {})
        bucket["sample_rows"] = bucket.get("sample_rows", 0) + 1
        for field, value in dict(counter_max=count, **maxima).items():
            bucket[field] = max(bucket.get(field, 0), value)

    for line in lines:
        prefix, sep, body = line.rstrip("\r\n").partition("macOS compat ")
        if not sep or (prefix and not prefix.endswith(" ")):
            continue
        name = body.partition(" ")[0]
        if name not in PATTERNS or not (match := PATTERNS[name].fullmatch(body)):
            continue
        values = tuple(map(int, match.groups()))
        if max(values) > 0xffffffff:
            continue
        if name == "fileport":
            used, peak, capacity, attempts, failures, error = values
            if used <= peak <= capacity <= 128 and attempts and failures <= attempts and error <= 4095:
                sample(name, f"capacity_{capacity}.errno_{error}", attempts,
                       peak_used=peak, failure_counter_max=failures)
            continue
        if not values[-1]:
            continue
        if name == "admission":
            kind, decision, limit, inside, outside, exited, pending, headroom, crowded, throttle, count = values
            if (kind >= len(REQUESTS) or decision >= len(DECISIONS) or not 0 < limit < 512 or
                    inside > limit or outside > 512 - limit or inside + outside + exited + pending > 512 or
                    headroom > 3 or crowded > 1 or throttle > 1):
                continue
            space = "inside" if inside else "outside" if outside else "full"
            key = f"{REQUESTS[kind]}.{DECISIONS[decision]}.{space}"
            sample(name, key, count, free_inside_max=inside, free_outside_max=outside,
                   exited_max=exited, pending_max=pending, saw_crowded=crowded, saw_throttle=throttle)
            continue
        role = values[0]
        if name == "memory":
            _, op, err, count = values
            # Shared counters separate success and failure only. The
            # observed errno is a sample, not an independent counter.
            if role < len(MEMORY_ROLES) and op in MEMORY_OPS and err <= 255:
                key = f"{MEMORY_ROLES[role]}.{MEMORY_OPS[op]}." + ("error" if err else "ok")
                sample(name, key, count)
                if err:
                    errors = data[name][key].setdefault("observed_errno", [])
                    if err not in errors:
                        errors.append(err)
                        errors.sort()
            continue
        if not 1 <= role < len(ROLES):
            continue
        if name in ("lookup", "service"):
            _, service, stage, *timing, count = values
            if not 1 <= service <= 13 or stage > 3:
                continue
            phase = (LOOKUPS if name == "lookup" else SERVICE)[stage]
            key = f"{ROLES[role]}.{service}.{phase}"
            if timing:
                call, elapsed = timing
                if call and (stage or not elapsed):
                    sample(name, key, count, elapsed_ms_max=elapsed)
            else:
                sample(name, key, count)
        elif role >= 3:
            if name == "delegated":
                sample(name, ROLES[role], values[-1])
            else:
                _, op, err, count = values
                if op in (1, 4, 8, 9, 16, 17, 19, 26) and err <= 255:
                    sample(name, f"{ROLES[role]}.op_{op}.err_{err}", count)
    return data


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("log", type=argparse.FileType("r", encoding="utf-8", errors="replace"),
                        nargs="?", default=sys.stdin)
    print(json.dumps(summarize(parser.parse_args().log), indent=2, sort_keys=True))
