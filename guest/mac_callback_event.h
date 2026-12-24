// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// One fixed-size, numeric-only record shared by the two diagnostic registrars
// and iKernel. A serial is local to a callback kind in one exec.
#include <stdint.h>
#define MINE_CALLBACK_EVENT "mine.abi.callback"
enum MineCallbackKind {
    MineMonitor=1, MineCancel, MineConnectionPath, MineConnectionState,
    MineSend, MineReceive, MineSession, MineViability, MineBetterPath,
    MineCallbackLimit
};
enum MineCallbackPhase {
    MineWrap=1, MinePassthrough, MineClear, MineEnter, MineReturned, MineReleased, MineReady
};
typedef struct {
    uint8_t kind, serial, phase, detail;
} MineCallbackEvent;
static inline int mine_valid_event(MineCallbackEvent e) {
    if (e.phase==MineReady)
        return (e.kind==MineMonitor || e.kind==MineSession) && !e.serial && !e.detail;
    if (!e.kind || e.kind>=MineCallbackLimit || !e.serial || e.serial>32 ||
        !e.phase || e.phase>MineReleased) return 0;
    if (e.phase!=MineEnter) return !e.detail;
    switch (e.kind) {
    case MineMonitor: case MineConnectionPath: return e.detail<128;
    case MineConnectionState: return e.detail<16;
    case MineReceive: case MineSession: return e.detail<8;
    case MineCancel: return !e.detail;
    default: return e.detail<=1;
    }
}

#if defined(MINE_TRACE_CALLBACKS)
#include <errno.h>
#include <stdatomic.h>
#include <sys/sysctl.h>
static inline void mine_emit_callback(MineCallbackEvent ticket, unsigned phase, unsigned detail) {
    if (!ticket.serial && phase!=MineReady) return;
    static atomic_uint events[MineCallbackLimit];
    if (atomic_load_explicit(&events[ticket.kind],memory_order_relaxed)>=64 ||
        atomic_fetch_add_explicit(&events[ticket.kind],1,memory_order_relaxed)>=64) return;
    ticket.phase=phase;
    ticket.detail=detail;
    const int saved=errno;
    sysctlbyname(MINE_CALLBACK_EVENT,NULL,NULL,&ticket,sizeof ticket);
    errno=saved;
}
static inline MineCallbackEvent mine_begin_callback(unsigned kind,unsigned phase) {
    static atomic_uint serials[MineCallbackLimit];
    if (atomic_load_explicit(&serials[kind],memory_order_relaxed)>=32)
        return (MineCallbackEvent){0};
    unsigned n=atomic_fetch_add_explicit(&serials[kind],1,memory_order_relaxed);
    if (n>=32) return (MineCallbackEvent){0};
    MineCallbackEvent ticket={(uint8_t)kind,(uint8_t)(n+1),0,0};
    mine_emit_callback(ticket,phase,0);
    return ticket;
}
// Distinguish an unused callback API from an observer that never loaded.
__attribute__((constructor)) static void mine_callback_ready(void) {
#if defined(MINE_PATH_REGISTER)
    const unsigned kind=MineMonitor;
#else
    const unsigned kind=MineSession;
#endif
    mine_emit_callback((MineCallbackEvent){kind,0,0,0},MineReady,0);
}
#define MINE_CALLBACK_FIELD @package MineCallbackEvent observation;
#define MINE_REGISTER(owner,kind,block) do { \
    if (owner) (owner)->observation=mine_begin_callback(kind,MineWrap); \
    else mine_begin_callback(kind,(block) ? MinePassthrough : MineClear); \
} while (0)
#define MINE_ENTER(owner,detail) mine_emit_callback((owner)->observation,MineEnter,(detail))
#define MINE_RETURN(owner) mine_emit_callback((owner)->observation,MineReturned,0)
#define MINE_RELEASE() mine_emit_callback(observation,MineReleased,0)
#else
#define MINE_CALLBACK_FIELD
#define MINE_REGISTER(owner,kind,block) ((void)0)
#define MINE_ENTER(owner,detail) ((void)0)
#define MINE_RETURN(owner) ((void)0)
#define MINE_RELEASE() ((void)0)
#endif
