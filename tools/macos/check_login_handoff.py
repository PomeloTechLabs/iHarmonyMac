#!/usr/bin/env python3
"""Read one boot's filtered host, unified and launchd logs without printing payloads."""
import argparse
import json
import re
from datetime import datetime, timedelta, timezone
from pathlib import Path


def one(text, pattern, name, required=False):
    matches = list(re.finditer(pattern, text, re.MULTILINE))
    if len(matches) > 1 or (required and not matches):
        raise ValueError(f"{name}: found {len(matches)} matches, select a single boot and attempt")
    return matches[0] if matches else None


def analyze(host, events, launchd):
    boot = one(host, r"macOS boot session ([0-9A-Fa-f-]+)", "boot", True)
    child = one(host, r"macOS exec domain pid (\d+) session (\d+) program SetupAssistantSpringboard\b",
                "springboard exec", True)
    pid, session = child.groups()
    # Host PID and Darwin PID differ. Match the Darwin job and its owning domain.
    job = one(launchd, rf"^.*?\((loginwindow/(\d+)/application\.SetupAssistantSpringboard\.[^ ]+) \[{pid}\]\)"
              rf" .*Successfully spawned SetupAssistantSpringboard\[{pid}\]", "launchd job", True)
    label, owner = job.groups()
    one(host, rf"macOS exec domain pid {owner} session \d+ program loginwindow\b", "loginwindow", True)
    lookup = one(events, rf"^\S+ {pid} com\.apple\.login LFSMCopySessionAgentEndpoint: exit: result = (\d+)",
                 "endpoint")
    if lookup:
        # The decoded event file is UTC. launchd uses its own time zone.
        # Fail closed on mismatched captures, even when Darwin reused the PID.
        end = datetime.fromisoformat(lookup[0].split()[0].replace("Z", "+00:00"))
        local = timezone(timedelta(hours=8))
        stamp = host[host.rfind("\n", 0, child.start()) + 1:][:18]
        start = datetime.strptime(f"{end.astimezone(local).year}-{stamp}",
                                  "%Y-%m-%d %H:%M:%S.%f").replace(tzinfo=local)
        if not -2 <= (end - start).total_seconds() <= 120:
            raise ValueError("endpoint timestamp does not match the Pro S exec time (UTC+8)")

    def result(name):
        match = one(events, rf"^\S+ {owner} com\.apple\.login {name}: exit: result = (\d+)", name)
        return int(match[1]) if match else None

    window = launchd[job.start():]

    def exit_reason(domain):
        match = one(window, rf"\({domain}\) <[^>]+>: exited due to ([^,\n]+)", "job exit")
        return match[1] if match else None

    return dict(boot=boot[1], loginwindow_pid=int(owner), springboard_pid=int(pid),
                exec_session=int(session), owner_result=result("LFSMRegisterSessionOwner"),
                agent_result=result("LFSMRegisterSessionAgent"),
                endpoint_result=int(lookup[1]) if lookup else None,
                springboard_exit=exit_reason(rf"{re.escape(label)} \[{pid}\]"),
                loginwindow_exit=exit_reason(rf"system/com\.apple\.loginwindow\.[^ ]+ \[{owner}\]"),
                user248_seen="(user/248)" in window, gui248_seen="(gui/248)" in window)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    for key in ("host", "events", "launchd"):
        parser.add_argument(key, type=Path)
    args = parser.parse_args()
    try:
        print(json.dumps(analyze(*(p.read_text(encoding="utf-8-sig", errors="replace")
                                   for p in (args.host, args.events, args.launchd))), indent=2))
    except ValueError as error:
        parser.error(str(error))
