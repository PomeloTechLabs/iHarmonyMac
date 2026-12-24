// SPDX-License-Identifier: GPL-3.0-or-later
#include <CoreFoundation/CoreFoundation.h>
#include "native_capture_owner.h"

extern "C" void mine_event_dispose(void *);
extern "C" void mine_event_action(void *);
extern "C" void mine_event_observation(void *,CFRunLoopObserverRef,CFRunLoopActivity);
extern "C" void mine_event_tick(void *,CFRunLoopTimerRef);

using Owner = mine::NativeCaptureOwner<mine_event_dispose>;

// Keep mode arrays, callback ordering, one-shot invalidation and object
// lifetime in CoreFoundation. A native Block goes through unchanged.
extern "C" void mine_loop_post(CFRunLoopRef rl,CFTypeRef mode,void *saved,const void *original) {
  if (!saved) return CFRunLoopPerformBlock(rl,mode,(void (^)(void))original);
  Owner owner(saved);
  CFRunLoopPerformBlock(rl,mode,^{ mine_event_action(owner.get()); });
}

extern "C" CFRunLoopObserverRef mine_loop_watch(CFAllocatorRef a,CFOptionFlags mask,
    Boolean repeat,CFIndex order,void *saved,const void *original) {
  using Handler = void (^)(CFRunLoopObserverRef,CFRunLoopActivity);
  if (!saved) return CFRunLoopObserverCreateWithHandler(a,mask,repeat,order,(Handler)original);
  Owner owner(saved);
  return CFRunLoopObserverCreateWithHandler(a,mask,repeat,order,
      ^(CFRunLoopObserverRef observer,CFRunLoopActivity activity) {
        mine_event_observation(owner.get(),observer,activity);
      });
}

extern "C" CFRunLoopTimerRef mine_loop_timer(CFAllocatorRef a,CFAbsoluteTime date,
    CFTimeInterval interval,CFOptionFlags flags,CFIndex order,void *saved,const void *original) {
  using Handler = void (^)(CFRunLoopTimerRef);
  if (!saved) return CFRunLoopTimerCreateWithHandler(a,date,interval,flags,order,(Handler)original);
  Owner owner(saved);
  return CFRunLoopTimerCreateWithHandler(a,date,interval,flags,order,
      ^(CFRunLoopTimerRef timer) { mine_event_tick(owner.get(),timer); });
}
