#!/usr/bin/env python3
"""Measure login session ownership inside logind, using a single decoded boot."""
import argparse
from datetime import datetime
import json
from pathlib import Path
import re


def analyze(text):
    def one(pattern, optional=False):
        items = list(re.finditer(r"^(\S+Z) " + pattern, text, re.MULTILINE))
        if not items and optional:
            return None
        if len(items) != 1:
            raise ValueError(f"expected one session attempt, got {len(items)} matches for {pattern}")
        match = items[0]
        return (datetime.fromisoformat(match[1].replace("Z", "+00:00")), *match.groups()[1:])

    start, server, session = one(r"(\d+) com\.apple\.login SOStartSessionWithOptions: exit: sessionID = (\d+)")
    manager = rf"{server} com\.apple\.login\b.*"
    set_at, client = one(manager + r"SM_RegisterSessionOwner:reply:.*Setting session owner for PID: (\d+)")
    lookup = one(manager + rf"Attempted to access a non-exist[ae]nt sessionID: {session},", optional=True)
    created, = one(manager + rf"_sessionWithAuditSessionID returned session: .*SessionID: {session}\b")
    reply, rc = one(rf"{client} com\.apple\.login LFSMRegisterSessionOwner: exit: result = (\d+)")
    if abs((set_at - start).total_seconds()) > 120 or reply < set_at or created < start:
        raise ValueError("mismatched session timestamps")
    return dict(logind=int(server), loginwindow=int(client), session=int(session), owner_result=int(rc),
                server_request_to_session_ms=round((created - set_at).total_seconds() * 1000, 3),
                server_missing_session=bool(lookup and set_at <= lookup[0] <= reply),
                reply_after_start_return=reply > start)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("events", type=Path, nargs="+")
    for file in parser.parse_args().events:
        print(file.name, json.dumps(analyze(file.read_text(encoding="utf-8"))))
