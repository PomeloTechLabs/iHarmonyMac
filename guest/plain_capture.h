// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#if defined(__arm64e__)
#error Capture storage belongs to the plain ABI
#endif
#include <Block.h>
#include "guest_image.h"
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#if defined(__cplusplus)
namespace mine_plain_capture {
#endif
// Clang Block Implementation Specification. The saved context is never
// returned as an Objective-C object or passed to a native Block API.
struct Capture {
  void *isa;
  unsigned flags, reserved;
  void (*invoke)(void);
  const struct Description {
    unsigned long reserved, size;
    void (*copy)(void *, const void *);
    void (*dispose)(const void *);
  } *desc;
};
enum { helpers=1u<<25, global=1u<<28, small=1u<<22, noescape=1u<<23, needs_free=1u<<24,
       has_signature=1u<<30, extended_layout=1u<<31 };
// Copying a plain stack Block and handing its description to a native
// registrar must agree on the owner of every callback. A descriptor is
// data, and its image can be different from the caller's module.
static inline const struct Capture *mine_plain_stack(const void *data) {
  const struct Capture *c=(const struct Capture *)data;
  if (!c || (c->flags & (small|noescape|global|needs_free)) ||
      c->isa!=_NSConcreteStackBlock || !c->desc) return NULL;
  const void *owner=mine_plain_image(c->desc,NULL);
  if (!owner || !mine_plain_callback((const void *)c->invoke,owner) ||
      c->desc->size<sizeof *c || c->desc->size>(1u<<20)) return NULL;
  if ((c->flags & helpers) && (!mine_plain_callback((const void *)c->desc->copy,owner) ||
                               !mine_plain_callback((const void *)c->desc->dispose,owner))) return NULL;
  return c;
}
static inline void *mine_capture_save(const void *data) {
  const struct Capture *c=(const struct Capture *)data;
  if (!c || (c->flags & (small|noescape))) return NULL;
  if (c->flags & needs_free) {
    // A plain ARM64 heap block already lives on the heap with a signed ISA.
    // Retain it atomically via _Block_copy's heap fast path without touching invoke.
    return mine_plain_callback((const void *)c->invoke, NULL) ? _Block_copy(c) : NULL;
  }
  if (c->flags & global) {
    // A constant object's class is bound by the guest loader. Ask the SDK
    // for its class rather than treating an Objective-C isa as a raw address.
    const void *owner=mine_plain_image(c->desc,NULL);
    if ((c->flags & helpers) || !owner || !mine_plain_callback((const void *)c->invoke,owner) ||
        !mine_plain_image(c,owner) || c->desc->size!=sizeof *c) return NULL;
#if defined(__OBJC__)
    return (c->isa==_NSConcreteGlobalBlock ||
            (__bridge void *)object_getClass((__bridge id)c)==_NSConcreteGlobalBlock) ? (void *)c : NULL;
#else
    // Constant plain Blocks have static lifetime. The C adapters use
    // the validated invoke field only, never an Objective-C message.
    return (void *)c;
#endif
  }
  if (!mine_plain_stack(c)) return NULL;
  struct Capture *saved=(struct Capture *)malloc(c->desc->size);
  if (!saved) abort();
  memcpy(saved,c,c->desc->size);
  if (c->flags & helpers) c->desc->copy(saved,c);
  return saved;
}
static inline void mine_capture_release(void *record) {
  struct Capture *c=(struct Capture *)record;
  if (!c || (c->flags & global)) return;
  if (c->flags & needs_free) {
    _Block_release(c);
    return;
  }
  if (c->flags & helpers) c->desc->dispose(c);
  free(c);
}
#if defined(__cplusplus)
} // namespace mine_plain_capture
#endif
