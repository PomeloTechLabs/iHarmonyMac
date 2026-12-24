// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// The single-display Dock can expose only a screen-sized window. Both
// the importer's empty persistent-others array and a missing array mean
// zero stacks. Finder and Trash still occupy one slot each.
typedef struct {
    double step, size, width;
} MineDockStrip;

// Track the native strip, independently of the number of windows guessed
// from LaunchServices. Coordinates are in screen points. A candidate edge
// needs a matching transition on the other side of the display.
typedef bool (*MineDockHit)(void *context, double x);
static inline double mine_dock_snap(double edge, double expected, double step, double radius) {
    const double delta = (edge-expected)*2/step;
    const double slot = expected+(int)(delta+(delta<0 ? -.5 : .5))*step/2;
    return edge >= slot-radius && edge <= slot+radius ? slot : edge;
}

static inline double mine_dock_left(double width, double expected, double last, double step,
                                    MineDockHit hit, void *context, bool moving) {
    if (!hit || step < 48 || expected < 16 || expected >= width/2) return expected;
    if (last < 16 || last >= width/2) last = expected;
    // Follow fractional progress more closely. Allow a few points for the
    // native rounded end and tooltips once aligned on a slot boundary.
    const double pitch = (last-expected)*2/step;
    const double tolerance = !moving && pitch==(int)pitch ? 5 : 2;
    const bool inner = hit(context, last + tolerance);
    const bool outer = hit(context, last - tolerance);
    // If the timer misses its last tick, 495 may already bracket 494.
    // Leaving it at 495 indefinitely hides a confirmed miniature at 494.
    if (inner && !outer) return mine_dock_snap(last,expected,step,2);
    // Two queries can land on different native frames. Never spring back
    // to the old layout estimate during the short motion interval.
    const double fallback = moving ? last : expected;
    if (!inner && outer) return fallback;
    // A departure from a settled slot normally needs only the two left
    // probes above and a short bracket on the right. Do not make the
    // first frame wait for a binary search when both edges agree.
    if (moving && (pitch==0 || pitch==1 || pitch==-1)) {
        double dir=inner ? -1 : 1;
        double edge=last+dir*4;
        if (edge>=16 && edge<=width/2-step && hit(context,width-last-dir*7)!=inner)
            return hit(context,width-last-dir)==inner ? edge : fallback;
    }
    // A stationary Dock takes two probes. Search only after a boundary
    // moves, never scanning a row of icons or reading any screen content.
    // Start one half-pitch away, in the direction just observed.
    // Most layout changes insert or remove exactly one slot.
    double lo = inner ? last-step/2-6 : last+tolerance;
    double hi = inner ? last-tolerance : last+step/2+6;
    // At 60 Hz a 34 pt transition typically advances by 2-4 pt per
    // observation. Bracket a short move first to avoid a full sequence
    // of synchronous WindowServer queries across multiple frames.
    if (moving && inner && !hit(context,last-6)) lo=last-6;
    else if (inner && (lo<8 || hit(context,lo))) lo=8;
    if (moving && !inner && hit(context,last+6)) hi=last+6;
    else if (!inner && (hi>width/2 || !hit(context,hi))) hi=width/2;
    for (unsigned i = 0; i < 10 && hi-lo > 2; ++i) {
        double mid = (lo+hi)/2;
        if (hit(context, mid)) hi = mid;
        else lo = mid;
    }
    double edge = (double)(int)((lo+hi+1)/2);
    if (edge < 16 || edge > width/2-step || edge < expected-3*step ||
        edge > expected+3*step || !hit(context, width-edge-6) ||
        hit(context, width-edge+6)) return fallback;
    // Snap near a whole pitch change to avoid one-pixel drift at rest.
    return mine_dock_snap(edge,expected,step,moving ? 2 : 4);
}

// A single slot changes the left inset by half a pitch in about 350 ms.
// During minimize even one synchronous hit test can take >300 ms.
// Interpolate only from a measured departure. Finish the short slide
// before checking the edge so the artwork cannot freeze one step short.
typedef struct {
    double from, first, to;
    uint64_t start;
} MineDockSlide;

static inline double mine_dock_position(MineDockSlide *s, uint64_t now, double width,
                                        double expected, double last, double step,
                                        MineDockHit hit, void *context, bool moving) {
    const uint64_t duration=350000000;
    if (s->start && moving && hit && now>=s->start && now-s->start<duration+70000000 &&
        (expected==s->from || expected==s->to) && (s->to-s->from)*2==(s->to>s->from ? step : -step)) {
        double sign=s->to>s->from ? 1 : -1;
        // A delayed probe can already be halfway through the slide.
        // Once the target has been drawn, check the next transition
        // instead of ignoring it for another full half-duration.
        if (now-s->start<duration && last!=s->to) {
            double guess=s->first+(s->to-s->from)*((double)(now-s->start)/duration);
            return (s->to-guess)*sign<=1 ? s->to : (int)(guess+.5);
        }
        double edge=mine_dock_left(width,expected,last,step,hit,context,true);
        // Slightly ahead of a slow native frame. Wait for it to catch up
        // without a small backwards jump. A real reversal takes priority.
        if ((edge-last)*sign<0 && (edge-last)*sign>=-6) return last;
        *s=(MineDockSlide){0};
        return edge;
    }
    *s=(MineDockSlide){0};
    double x=mine_dock_left(width,expected,last,step,hit,context,moving);
    if (!hit || !now || step<48 || x==last) return x;
    const double to=last+(x<last ? -step : step)/2;
    const double distance=x<last ? last-x : x-last;
    if ((expected==last || expected==to) && distance>=3 && distance<=step/4 &&
        to>=16 && to<=width/2-step)
        *s=(MineDockSlide){last,x,to,now};
    return x;
}

// Avoid plist, icon and window-list I/O in the middle of a slide. One
// delayed 250 ms scan at most, even with continuous launches or clicks.
static inline bool mine_defer_dock_layout(uint64_t now, uint64_t moved, bool *deferred) {
    *deferred = !*deferred && moved && now >= moved && now-moved < 90000000;
    return *deferred;
}

// One offscreen window can also be an ordered-out document. Ask the
// native Dock only during a bounded interval after that identity changes.
typedef struct {
    uint32_t dock, window;
    int pid;
    double narrow, wide;
    uint64_t since, last;
    unsigned samples, matches;
} MineDockEdge;

static inline bool mine_sample_edge(MineDockEdge *edge, uint64_t now, uint32_t dock,
                                    int pid, uint32_t window, double narrow, double wide) {
    if (!dock || pid <= 1 || !window || narrow <= 0 || wide - narrow < 48 || !now) {
        *edge = (MineDockEdge){0};
        return false;
    }
    if (edge->dock != dock || edge->pid != pid || edge->window != window ||
        edge->narrow != narrow || edge->wide != wide || now < edge->last) {
        *edge = (MineDockEdge){dock,window,pid,narrow,wide,now,0,0,0};
    }
    if (edge->samples >= 7 || now - edge->since > 3500 ||
        (edge->last && now-edge->last < 220)) return false;
    edge->last = now;
    ++edge->samples;
    return true;
}

// Bits 0/1: both edges just inside the smaller strip. Bits 2/3: between
// the two widths. Bits 4/5: outside both. Discard asymmetric evidence.
static inline void mine_observe_edge(MineDockEdge *edge, unsigned hits) {
    edge->matches = hits == 3 ? edge->matches + 1 : 0;
}

typedef enum { MineShowTile, MineHoldTile, MineNoTile } MineTileAction;

// While the transition is in progress, keep painting the measured
// width without committing a change to the restoration cache. Only
// settled, consecutive samples may forget a visible -> hidden transition.
static inline MineTileAction mine_tile_action(const MineDockEdge *edge, uint64_t now) {
    if (!edge->matches || now < edge->since || now-edge->since > 3500) return MineShowTile;
    if (edge->last-edge->since >= 1000 && edge->matches >= 2) return MineNoTile;
    return edge->samples < 7 ? MineHoldTile : MineShowTile;
}

// A terminated foreground app can leave the menu without an owner. Keep
// the exact window directly behind it, never a guessed default app. An
// active app closing a document, hiding or minimizing is still alive.
typedef struct {
    int owner, next;
    uint32_t window;
    uint64_t seen, vacant;
} MineMenuHandoff;

// The desktop has no layer-zero window. Limit its handoff to initial
// login or a confirmed exit immediately after a visible foreground app.
typedef struct {
    uint64_t start, seen, vacant;
    int owner, front, finder;
    unsigned requests;
    bool logged_in;
} MineDesktopHandoff;

static inline bool mine_desktop_handoff(MineDesktopHandoff *s, uint64_t ms, int active,
                                         int front, int finder, bool exited, bool safe) {
    if (!ms || (s->start && (ms<s->start || ms<s->seen || ms<s->vacant))) {
        *s = (MineDesktopHandoff){.logged_in=true};
        return false;
    }
    if (!s->start) s->start=ms;
    if (active>1) {
        *s=(MineDesktopHandoff){.start=s->start,.seen=ms,.owner=active,.logged_in=true};
        return false;
    }
    if (s->owner && ms-s->seen>6000) s->owner=0;
    if (ms-s->start>35000) s->logged_in=true;
    if (!safe || front<=1 || finder<=1 || front==finder ||
        (s->owner ? !exited : s->logged_in) || s->requests>=2) {
        s->vacant=0;
        return false;
    }
    if (!s->vacant || s->front!=front || s->finder!=finder) {
        s->front=front;
        s->finder=finder;
        s->vacant=ms;
    }
    if (ms-s->vacant < (s->requests ? 1500u : 750u)) return false;
    ++s->requests;
    s->vacant=ms;
    return true;
}

static inline bool mine_menu_handoff(MineMenuHandoff *state, uint64_t ms,
                                     int front, int top, uint32_t window,
                                     int behind, uint32_t back_window,
                                     bool exited, bool blocked) {
    if (ms && !blocked && front > 1 && front == top && behind > 1 &&
        behind != top && back_window) {
        *state = (MineMenuHandoff){front, behind, back_window, ms, 0};
        return false;
    }
    if (blocked || !state->seen || ms < state->seen || ms - state->seen > 4000 ||
        (front > 0 && front != state->owner) ||
        top != state->next || window != state->window) {
        *state = (MineMenuHandoff){0};
        return false;
    }
    if (!exited) {
        state->vacant = 0;
        return false;
    }
    if (!state->vacant || ms < state->vacant) state->vacant = ms;
    if (ms - state->vacant < 500) return false;
    *state = (MineMenuHandoff){0};
    return true;
}

static inline MineDockStrip mine_dock_strip(double display, double tile, size_t pinned,
                                           size_t running, size_t stacks, size_t minimized) {
    double count = 2.0 + pinned + running + stacks + minimized;
    double step = (display - 136.0) / count;
    if (step > tile + 4.0) step = tile + 4.0;
    if (step < 12.0 || tile > 128.0) return (MineDockStrip){0};
    return (MineDockStrip){step, step - 4.0, count * step + 48.0};
}

// Origin is the lower left of the icon's square in the AppKit overlay.
// Keep each identified window's preview visible even as siblings come
// and go. Only unidentified slots need a centred window placeholder.
typedef struct { double x, y, size; } MineDockBadge;
static inline MineDockBadge mine_dock_badge(double tile, bool identified) {
    const bool corner = identified && tile >= 24;
    const double size = (int)(tile * (corner ? .50 : .85) + .5);
    const double inset = (tile-size)/2;
    return (MineDockBadge){corner ? tile-size : inset, corner ? 0 : inset, size};
}

// Fit the document's outline into its native slot. Bound very long or
// narrow panels so the title bar remains recognisable at Dock scale.
typedef struct { double width, height; } MineDockOutline;
static inline MineDockOutline mine_dock_outline(double tile, double width, double height) {
    if (tile < 24) return (MineDockOutline){0};
    double ratio = width>0 && height>0 ? width/height : 1.5;
    if (ratio < .72) ratio = .72;
    if (ratio > 1.9) ratio = 1.9;
    double w = ratio < 1 ? tile*ratio : tile;
    return (MineDockOutline){(int)(w+.5), (int)(w/ratio+.5)};
}

// A panel may have no normal-layer window in any scan, even though it
// contributes a full minimized slot. Never persist a guessed owner. Only
// reconcile whole slots after the two native edges have stopped moving.
typedef struct {
    uint32_t dock;
    double expected, measured, step;
    uint64_t since;
    unsigned extra;
} MineDockGap;

static inline unsigned mine_dock_gap(MineDockGap *gap, uint64_t now, uint32_t dock,
                                     double width, double expected, double measured, double step,
                                     MineDockHit hit, void *context) {
    double d=expected-measured;
    if (!now || !dock || !hit || step<48 || measured<44 || expected>=width/2 ||
        d<step/2-1 || d>step*1.5+1) {
        *gap=(MineDockGap){0};
        return 0;
    }
    unsigned extra=(unsigned)(2*d/step+.5);
    double error=d-extra*step/2;
    if (error>1 || error< -1) {
        *gap=(MineDockGap){0};
        return 0;
    }
    if (gap->dock!=dock || gap->expected!=expected || gap->measured!=measured ||
        gap->step!=step || now<gap->since) {
        *gap=(MineDockGap){dock,expected,measured,step,now,0};
        return 0;
    }
    if (gap->extra || now-gap->since<500) return gap->extra;
    if (!hit(context,measured+8) || hit(context,measured-8) ||
        !hit(context,width-measured-8) || hit(context,width-measured+8)) {
        gap->since=now;
        return 0;
    }
    return gap->extra=extra;
}

// Keep the position of a missed insertion across earlier restores and
// later additions. Keys combine the live PID and window number. Zero is a
// visual gap only and never enters the document cache or a click target.
enum { MineDockSlotLimit=32 };
typedef struct {
    uint64_t keys[MineDockSlotLimit];
    unsigned count;
} MineDockSlots;

static inline bool mine_dock_slots(MineDockSlots *state, const uint64_t *windows,
                                   unsigned n, unsigned gaps) {
    if (n>MineDockSlotLimit || gaps>MineDockSlotLimit-n || (!windows && n)) {
        *state=(MineDockSlots){0};
        return false;
    }
    MineDockSlots next={0};
    unsigned applied=0;
    for (unsigned i=0;i<state->count;++i) {
        uint64_t key=state->keys[i];
        if (!key) {
            if (!gaps) continue;
            --gaps;
        } else {
            if (applied==n || key!=windows[applied]) continue;
            ++applied;
        }
        next.keys[next.count++]=key;
    }
    while (applied<n) next.keys[next.count++]=windows[applied++];
    next.count+=gaps;
    *state=next;
    return true;
}

// The document is flipped. Keep row zero at the top when the clip view
// grows, including the intermediate sizes during a Spaces transition.
typedef struct {
    size_t columns;
    double cell, icon, row, top, height;
} MineAppsLayout;

// A drag needs no new window list on every 250 ms timer tick. Still
// refresh during a long hold, and scan on the first tick after release.
static inline bool mine_defer_dock_scan(bool ready, bool pressed, unsigned *skipped) {
    if (!ready || !pressed || *skipped >= 11) {
        *skipped = 0;
        return false;
    }
    ++*skipped;
    return true;
}

// A window in another Space can still have its normal document bounds.
// Don't infer minimization while our grid covers the desktop. After it
// closes, let two timer ticks pass for the old Space to become visible.
static inline bool mine_defer_apps_space(bool changing, bool fullscreen, bool active,
                                         unsigned *settle) {
    if (changing || (fullscreen && active)) {
        *settle = 2;
        return true;
    }
    if (!*settle) return false;
    --*settle;
    return true;
}

// Preserve a window through one missing snapshot during a layer
// transition. A number reused by another process is never the same window.
static inline bool mine_forget_window(int old_pid, int current_pid, bool missing_before) {
    return current_pid ? current_pid != old_pid : missing_before;
}

// Accept a new modal panel only after it appeared in the active regular
// application. A minimized ID can survive a transient change of layer.
static inline bool mine_document_layer(bool modal, bool shown, bool active,
                                       bool observed, bool minimized) {
    if (!shown && observed && minimized) return true;
    return modal && (observed || (shown && active));
}

// On our single display a fullscreen Space keeps the whole display frame
// when left behind. A zoomed document still excludes the menu or the Dock.
// Do not use a near-match here: ordinary windows may touch any screen edge.
static inline bool mine_fullscreen_space(double x, double y, double w, double h,
                                         double screen_w, double screen_h) {
    return screen_w > 0 && screen_h > 0 && x == 0 && y == 0 &&
           w == screen_w && h == screen_h;
}

// AppKit publishes a separate normal-layer title/toolbar surface for a
// fullscreen tab group. It follows the menu when it slides into view.
// Never use this shape by itself to classify a floating document.
static inline bool mine_space_toolbar(double x, double y, double w, double h,
                                       double screen_w, double menu) {
    return screen_w > 0 && x == 0 && w == screen_w && y >= 0 && y <= menu &&
           h >= 60 && h <= 96;
}

// At login, inactive tabs can have the frame of a normal, unminimized
// window. Require a saved match for unseen siblings of a fullscreen Space.
static inline bool mine_space_excluded(bool space, bool toolbar, bool observed, bool saved) {
    return space && (toolbar || (!observed && !saved));
}

// AppKit can swap two layer-zero windows when switching tabs. An identical
// frame alone is insufficient: two freestanding windows may overlap. Keep
// the inactive identity through minimization of the selected tab, and
// preserve independent documents with an existing or saved Dock slot.
static inline bool mine_inactive_tab(bool known, bool minimized, bool saved,
                                     bool same_frame, bool new_peer, bool observed) {
    if (minimized || saved) return false;
    return known || (same_frame && (new_peer || !observed));
}

// A frame hint from a previous login may select the inactive tab instead
// of its sibling. An equal frame is only grounds to remeasure, never to
// remove a slot. Do not pick between several ambiguous restorations.
static inline bool mine_recheck_restored(unsigned candidates, unsigned added,
                                         size_t before, size_t after) {
    return candidates==1 && !added && after && before==after;
}

// A closed preferences window can stay in the window list indefinitely,
// with unchanged bounds. Check the cursor only at the first transition
// inside another visible window of the same app. Distances are in points
// from the top left. Keep the yellow minimize control outside the hit box.
static inline bool mine_closed_panel(bool was_visible, bool contained, double x, double y) {
    return was_visible && contained &&
           x >= 7 && x <= 24 && y >= 7 && y <= 34;
}

// A dynamic tile has no persistent Dock GUID. Treat its app directory
// identity as opaque, local cache data, never as a path or a launch request.
typedef struct {
    uint64_t device, inode, created, nanos;
} MineDockApp;

static inline bool mine_miniature_owner(bool shown, bool observed, bool pinned, bool saved) {
    return shown || observed || pinned || saved;
}

// The set of windows at login includes ordinary offscreen tabs. Time
// alone cannot identify a minimized window, even before the first frame.
typedef struct {
    int pid;
    uint64_t since;
} MineDockCandidate;
static inline bool mine_restore_candidate(MineDockCandidate *prior, bool saved,
                                          bool hidden, int pid, uint64_t now) {
    bool same = pid == prior->pid && prior->since && now >= prior->since;
    if (pid <= 1 || !now || hidden || !saved) {
        *prior = (MineDockCandidate){0};
        return false;
    }
    if (!same) *prior = (MineDockCandidate){pid, now};
    return now - prior->since >= 1500000000ull;
}

static inline MineAppsLayout mine_apps_layout(double width, double height, size_t count) {
    size_t columns = width >= 104 ? (size_t)(width / 104) : 1;
    if (columns > 10) columns = 10;
    double cell = width / columns;
    double icon = cell * .47;
    if (icon < 48) icon = 48;
    if (icon > 96) icon = 96;
    double row = icon + 42;
    double content = row * (count / columns + !!(count % columns));
    double document = content + 16 > height ? content + 16 : height;
    double top = columns == 10 ? (document - content) / 2 : 8;
    return (MineAppsLayout){columns, cell, icon, row, top, document};
}

// CGWindow bounds for minimized documents are their last visible bounds.
// Geometry only helps classify a new window. Moving another document
// over an existing one cannot change the identity of the latter.
static inline bool mine_toolbar_panel(bool tracked_document, bool previous_panel,
                                      bool shown, bool attached, bool seeded) {
    if (tracked_document) return false;
    // At login a minimized document still has its saved frame. Overlap
    // alone must not exclude it from the pinned-app restoration checks.
    return shown ? attached : (previous_panel || (seeded && attached));
}
