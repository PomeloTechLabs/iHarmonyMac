// SPDX-License-Identifier: GPL-3.0-or-later
// Build together with source_runtime.c. Only opaque records cross the ABI.
// CF may temporarily retain the context again while a timer is firing.
#include <CoreFoundation/CoreFoundation.h>
#include <stdlib.h>


typedef CFRunLoopObserverContext Observer;
typedef CFRunLoopTimerContext Timer;
typedef void (^Handler)(CFRunLoopTimerRef);
typedef void (^ObserverHandler)(CFRunLoopObserverRef,CFRunLoopActivity);
typedef void (^LoopAction)(void);

extern CFRunLoopObserverRef mine_observe(CFAllocatorRef,CFOptionFlags,Boolean,CFIndex,void *,int);
extern CFRunLoopTimerRef mine_timer(CFAllocatorRef,CFAbsoluteTime,CFTimeInterval,CFOptionFlags,CFIndex,void *,int);
extern void mine_loop_post(CFRunLoopRef,CFTypeRef,void *,const void *);
extern CFRunLoopObserverRef mine_loop_watch(CFAllocatorRef,CFOptionFlags,Boolean,CFIndex,void *,const void *);
extern CFRunLoopTimerRef mine_loop_timer(CFAllocatorRef,CFAbsoluteTime,CFTimeInterval,CFOptionFlags,CFIndex,void *,const void *);
extern void mine_read_observer(CFRunLoopObserverRef,void *);
extern void mine_read_timer(CFRunLoopTimerRef,void *);
extern void mine_event_read(const void *,void *);
extern const void *mine_event_retain(const void *);
extern void mine_event_release(const void *);
extern CFStringRef mine_event_description(const void *);
extern void mine_event_observe(CFRunLoopObserverRef,CFRunLoopActivity,void *);
extern void mine_event_fire(CFRunLoopTimerRef,void *);

#if defined(MINE_SOURCE_REGISTER)
#if !defined(__arm64e__)
#error Expected native SDK ABI
#endif
CFRunLoopObserverRef mine_observe(CFAllocatorRef a,CFOptionFlags mask,Boolean repeat,
                                   CFIndex order,void *record,int desc) {
  Observer c={0,record,mine_event_retain,mine_event_release,desc?mine_event_description:NULL};
  return CFRunLoopObserverCreate(a,mask,repeat,order,mine_event_observe,&c);
}
CFRunLoopTimerRef mine_timer(CFAllocatorRef a,CFAbsoluteTime date,CFTimeInterval interval,
                             CFOptionFlags flags,CFIndex order,void *record,int desc) {
  // CF accepts a dormant timer with no callback. Preserve NULL rather
  // than registering an adapter which would call a missing function.
  Timer c={0,record,mine_event_retain,mine_event_release,(desc&1)?mine_event_description:NULL};
  return CFRunLoopTimerCreate(a,date,interval,flags,order,(desc&2)?mine_event_fire:NULL,&c);
}
void mine_read_observer(CFRunLoopObserverRef obj,void *out) {
  Observer *c=out;
  CFRunLoopObserverGetContext(obj,c);
  if (c && c->info && c->retain==mine_event_retain && c->release==mine_event_release)
    mine_event_read(c->info,out);
}
void mine_read_timer(CFRunLoopTimerRef obj,void *out) {
  Timer *c=out;
  CFRunLoopTimerGetContext(obj,c);
  if (c && c->info && c->retain==mine_event_retain && c->release==mine_event_release)
    mine_event_read(c->info,out);
}
#else
#include "plain_capture.h"
typedef struct {
  Timer context;
  CFRunLoopObserverCallBack observer;
  CFRunLoopTimerCallBack timer;
} Event;
_Static_assert(sizeof(Observer)==sizeof(Timer),"CF context size");
#if defined(MINE_SOURCE_CALL)
void mine_event_dispose(void *p) { mine_capture_release(p); }
void mine_event_action(void *p) { ((LoopAction)p)(); }
void mine_event_observation(void *p,CFRunLoopObserverRef o,CFRunLoopActivity activity) {
  ((ObserverHandler)p)(o,activity);
}
void mine_event_tick(void *p,CFRunLoopTimerRef timer) { ((Handler)p)(timer); }
const void *mine_event_retain(const void *ptr) {
  Event *copy=malloc(sizeof *copy);
  if (!copy) abort();
  *copy=*(const Event *)ptr;
  Timer *c=&copy->context;
  if (c->retain) c->info=(void *)c->retain(c->info);
  return copy;
}
void mine_event_release(const void *ptr) {
  const Event *event=ptr;
  if (event->context.release) event->context.release(event->context.info);
  free((void *)ptr);
}
CFStringRef mine_event_description(const void *ptr) {
  const Event *event=ptr;
  return event->context.copyDescription(event->context.info);
}
void mine_event_observe(CFRunLoopObserverRef obj,CFRunLoopActivity mode,void *ptr) {
  const Event *event=ptr;
  event->observer(obj,mode,event->context.info);
}
void mine_event_fire(CFRunLoopTimerRef obj,void *ptr) {
  const Event *event=ptr;
  event->timer(obj,event->context.info);
}
void mine_event_read(const void *ptr,void *out) {
  const Event *event=ptr;
  memcpy(out,&event->context,sizeof(Timer));
}
#else
CFRunLoopObserverRef CFRunLoopObserverCreate(CFAllocatorRef a,CFOptionFlags mask,Boolean repeat,
    CFIndex order,CFRunLoopObserverCallBack fn,Observer *c) {
  if (!fn || (c && c->version)) return NULL;
  Event e={.observer=fn};
  if (c) memcpy(&e.context,c,sizeof *c);
  return mine_observe(a,mask,repeat,order,&e,e.context.copyDescription!=NULL);
}
CFRunLoopTimerRef CFRunLoopTimerCreate(CFAllocatorRef a,CFAbsoluteTime date,CFTimeInterval interval,
    CFOptionFlags flags,CFIndex order,CFRunLoopTimerCallBack fn,Timer *c) {
  if (c && c->version) return NULL;
  Event e={.timer=fn};
  if (c) e.context=*c;
  return mine_timer(a,date,interval,flags,order,&e,(e.context.copyDescription?1:0)|(fn?2:0));
}
void CFRunLoopObserverGetContext(CFRunLoopObserverRef obj,Observer *c) { mine_read_observer(obj,c); }
void CFRunLoopTimerGetContext(CFRunLoopTimerRef obj,Timer *c) { mine_read_timer(obj,c); }

void CFRunLoopPerformBlock(CFRunLoopRef rl,CFTypeRef mode,LoopAction fn) {
  mine_loop_post(rl,mode,mine_capture_save(fn),fn);
}
CFRunLoopObserverRef CFRunLoopObserverCreateWithHandler(CFAllocatorRef a,CFOptionFlags mask,
    Boolean repeat,CFIndex order,ObserverHandler fn) {
  return mine_loop_watch(a,mask,repeat,order,mine_capture_save(fn),fn);
}
CFRunLoopTimerRef CFRunLoopTimerCreateWithHandler(CFAllocatorRef a,CFAbsoluteTime date,
    CFTimeInterval interval,CFOptionFlags flags,CFIndex order,Handler fn) {
  return mine_loop_timer(a,date,interval,flags,order,mine_capture_save(fn),fn);
}
#endif
#endif
