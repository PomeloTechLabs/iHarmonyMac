// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stdint.h>

// Fixed values exchanged by the Aqua helper and the local runtime. Never
// export titles, window IDs, paths, or the contents of the user's Dock.
#define MINE_DOCK_STATUS "mine.desktop.dock"
enum MineDockStatus {
    MineDockWaiting = 1, MineDockWindow, MineDockOverlay, MineDockCustom,
    MineDockRequested, MineDockFailed, MineDockAccepted
};

// Probe only during initial login. Once a native Dock has appeared, a
// fullscreen transition, user action or change of Spaces must not launch it.
typedef struct {
    uint64_t start, last;
    bool finished;
    unsigned attempts;
} MineDockStartup;

typedef struct {
    bool complete, finder, dock, menu, updating;
} MineDesktopProcesses;

static inline bool mine_request_finder(MineDesktopProcesses p, unsigned seconds) {
    return seconds >= 15 && seconds < 30 && p.complete && p.menu && !p.updating && !p.finder && !p.dock;
}

static inline bool mine_probe_dock(MineDockStartup *s, uint64_t now_ms, bool visible, bool automatic_hide) {
    if (visible || automatic_hide) s->finished = true;
    if (s->finished || !now_ms) return false;
    if (!s->start) s->start = now_ms;
    if (now_ms < s->start || now_ms - s->start >= 60000) {
        s->finished = true;
        return false;
    }
    if (now_ms - s->start < 12000 || now_ms < s->last || now_ms - s->last < 3000) return false;
    s->last = now_ms;
    return true;
}

static inline bool mine_request_dock(MineDockStartup *s, bool complete, bool finder, bool dock) {
    if (s->finished || !complete || !finder || dock) return false;
    ++s->attempts;
    s->finished = true;
    return true;
}

// Only retry a command that could not be submitted. A successful launch,
// auto-hide or a visible window always ends the probe. Preserve both clocks
// so each retry waits for the next sample within the original minute.
static inline void mine_dock_spawn_busy(MineDockStartup *s) {
    if (s->attempts && s->attempts < 3) s->finished = false;
}
