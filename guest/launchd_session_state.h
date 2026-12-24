// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdbool.h>

typedef struct {
    int finder, dock;
} MineSessionState;

// When a single application is restarted its sibling still belongs to
// the same GUI domain. Require both identities to change before rearming.
static inline bool mine_session_request(MineSessionState *s, int finder, int dock, int helper) {
    if (finder <= 1 || dock <= 1 || finder == dock) return false;
    bool next = finder != s->finder && dock != s->dock;
    s->finder = finder;
    s->dock = dock;
    return next && helper <= 0;
}
