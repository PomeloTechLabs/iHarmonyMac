// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_dock.h"
#include <libproc.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    pid_t finder, dock, backdrop;
} MineAquaPids;

static inline MineDesktopProcesses mine_desktop_snapshot(uid_t uid, MineAquaPids *ids) {
    MineDesktopProcesses result = {0};
    if (ids) *ids = (MineAquaPids){0};
    pid_t pids[512];
    int bytes = proc_listpids(PROC_UID_ONLY, uid, pids, sizeof pids);
    if (bytes <= 0 || bytes >= (int)sizeof pids || bytes % sizeof(pid_t)) return result;
    result.complete = true;
    for (unsigned i = 0; i < (unsigned)bytes / sizeof(pid_t); ++i) {
        if (pids[i] <= 0) continue;
        char path[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (proc_pidpath(pids[i], path, sizeof path) <= 0) {
            result.complete = false;
            continue;
        }
        if (!strcmp(path, "/System/Library/CoreServices/Finder.app/Contents/MacOS/Finder")) {
            result.finder = true;
            // During a restart, no unique process owns this role yet.
            if (ids) ids->finder = ids->finder ? -1 : pids[i];
        }
        if (!strcmp(path, "/System/Library/CoreServices/Dock.app/Contents/MacOS/Dock")) {
            result.dock = true;
            if (ids) ids->dock = pids[i];
        }
        if (ids && !strcmp(path, "/Library/mine-desktop-backdrop")) ids->backdrop = pids[i];
        if (!strcmp(path, "/System/Library/CoreServices/MenuBarAgent.app/Contents/MacOS/MenuBarAgent")) result.menu = true;
        if (!strcmp(path, "/System/Library/CoreServices/UserAccountUpdater")) result.updating = true;
    }
    return result;
}

static inline MineDesktopProcesses mine_desktop_processes(void) {
    return mine_desktop_snapshot(getuid(), NULL);
}
