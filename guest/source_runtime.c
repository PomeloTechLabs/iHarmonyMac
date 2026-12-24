// SPDX-License-Identifier: GPL-3.0-or-later
// Keep the caller's v0 callbacks on the plain side. The system runtime owns
// its own context and calls only functions compiled for the native SDK ABI.
#include <CoreFoundation/CoreFoundation.h>
#include <stdlib.h>
typedef CFRunLoopSourceContext Source;
enum { describe=1, schedule=2, cancel=4, perform=8 };
extern CFRunLoopSourceRef mine_source_create(CFAllocatorRef,CFIndex,void *,unsigned);
extern void mine_source_get(CFRunLoopSourceRef,void *);
extern const void *mine_source_retain(const void *);
extern void mine_source_release(const void *);
extern CFStringRef mine_source_description(const void *);
extern Boolean mine_source_equal(const void *,const void *);
extern CFHashCode mine_source_hash(const void *);
extern void mine_source_schedule(void *,CFRunLoopRef,CFRunLoopMode);
extern void mine_source_cancel(void *,CFRunLoopRef,CFRunLoopMode);
extern void mine_source_perform(void *);
extern void mine_source_read(const void *,void *);

#if defined(MINE_SOURCE_REGISTER) != defined(__arm64e__)
#error Wrong target ABI
#endif
#if defined(MINE_SOURCE_CALL)
__attribute__((used)) static const char module_id[]="Mine.Source.v9.call";
const void *mine_source_retain(const void *info) {
  Source *saved=malloc(sizeof *saved);
  if (!saved) abort();
  *saved=*(const Source *)info;
  if (saved->retain) saved->info=(void *)saved->retain(saved->info);
  return saved;
}
void mine_source_release(const void *info) {
  const Source *s=info;
  if (s->release) s->release(s->info);
  free((void *)s);
}
CFStringRef mine_source_description(const void *info) {
  const Source *s=info;
  return s->copyDescription(s->info);
}
Boolean mine_source_equal(const void *a,const void *b) {
  const Source *lhs=a,*rhs=b;
  if (lhs->perform!=rhs->perform || lhs->equal!=rhs->equal || lhs->hash!=rhs->hash) return false;
  return lhs->equal ? lhs->equal(lhs->info,rhs->info) : lhs->info==rhs->info;
}
CFHashCode mine_source_hash(const void *info) {
  const Source *s=info;
  return s->hash ? s->hash(s->info) : (CFHashCode)s->info;
}
void mine_source_schedule(void *info,CFRunLoopRef rl,CFRunLoopMode mode) {
  Source *s=info;
  s->schedule(s->info,rl,mode);
}
void mine_source_cancel(void *info,CFRunLoopRef rl,CFRunLoopMode mode) {
  Source *s=info;
  s->cancel(s->info,rl,mode);
}
void mine_source_perform(void *info) {
  Source *s=info;
  s->perform(s->info);
}
void mine_source_read(const void *info,void *out) { *(Source *)out=*(const Source *)info; }

#elif defined(MINE_SOURCE_REGISTER)
__attribute__((used)) static const char module_id[]="Mine.Source.v9.register";
CFRunLoopSourceRef mine_source_create(CFAllocatorRef a,CFIndex order,void *ptr,unsigned flags) {
  if (!ptr || ((Source *)ptr)->version!=0) return CFRunLoopSourceCreate(a,order,ptr);
  Source context={0,ptr,mine_source_retain,mine_source_release,
    flags&describe ? mine_source_description : NULL,mine_source_equal,mine_source_hash,
    flags&schedule ? mine_source_schedule : NULL,flags&cancel ? mine_source_cancel : NULL,
    flags&perform ? mine_source_perform : NULL};
  return CFRunLoopSourceCreate(a,order,&context);
}
void mine_source_get(CFRunLoopSourceRef src,void *out) {
  Source *context=out;
  CFRunLoopSourceGetContext(src,context);
  if (context && context->version==0 && context->retain==mine_source_retain &&
      context->release==mine_source_release) mine_source_read(context->info,out);
}
#else
__attribute__((used)) static const char module_id[]="Mine.Source.v9.abi";
CFRunLoopSourceRef CFRunLoopSourceCreate(CFAllocatorRef a,CFIndex order,Source *s) {
  unsigned flags=0;
  if (s && !s->version)
    flags=(s->copyDescription?describe:0)|(s->schedule?schedule:0)|
          (s->cancel?cancel:0)|(s->perform?perform:0);
  return mine_source_create(a,order,s,flags);
}
void CFRunLoopSourceGetContext(CFRunLoopSourceRef src,Source *out) {
  mine_source_get(src,out);
}
#endif
