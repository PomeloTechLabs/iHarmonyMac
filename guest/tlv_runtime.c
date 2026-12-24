// SPDX-License-Identifier: GPL-3.0-or-later
// SDK C ABI bridge for thread-local destruction, GCD, pthreads and dyld
// notifications. A callback stays in the ABI of its creator.
#include <mach-o/dyld.h>
#include <dispatch/dispatch.h>
#include <Block.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdatomic.h>
#include <pthread.h>
#include <errno.h>
#include <notify.h>
#include <stdio.h>

#include "block_info.h"
#include "zone_bridge.h"
extern void mine_plain_block_copy_helpers(void *, const void *, const void *);
extern void mine_plain_block_dispose(const void *, const void *);

extern void mine_finish_tlv(void *);
extern void mine_register_tlv(void *);
extern void mine_call_once(void *);
extern void mine_run_once(dispatch_once_t *, void *);
extern void mine_run_sync(dispatch_queue_t, void *);
extern void mine_run_wait(dispatch_queue_t, void *, int);
extern void mine_barrier_sync(dispatch_queue_t, void *);
extern void mine_barrier_async(dispatch_queue_t, void *);
extern void mine_submit(dispatch_group_t, dispatch_queue_t, void *);
extern void mine_notify_f(dispatch_group_t, dispatch_queue_t, void *);
extern void mine_after_f(dispatch_time_t, dispatch_queue_t, void *);
extern void mine_apply(size_t, dispatch_queue_t, void *);
extern void mine_iteration(void *, size_t);
extern void mine_dispose_and_call(void *);
extern void *mine_thread_entry(void *);
extern int mine_start(pthread_t *, const pthread_attr_t *, void *);

// The dyld APIs have no context argument or unregister operation. Keep one
// stable native entry per subscription, including during the initial replay.
typedef void (*image_fn)(const struct mach_header *, intptr_t);
extern void mine_image_event(unsigned, const struct mach_header *, intptr_t);
extern void mine_watch_image(unsigned index, int remove);
#define EIGHT(F, n) F(n,0) F(n,1) F(n,2) F(n,3) F(n,4) F(n,5) F(n,6) F(n,7)
#define SLOTS(F) EIGHT(F,0) EIGHT(F,1) EIGHT(F,2) EIGHT(F,3) \
                 EIGHT(F,4) EIGHT(F,5) EIGHT(F,6) EIGHT(F,7)
enum { capacity = 64 };

// The system owns the order, repetition and lifetime of registrations.
// As for pthread key destructors, keep the client pointers in the plain
// module and pass only indices through the native registration boundary.
typedef void (*fork_fn)(void);
extern int mine_register_fork(unsigned, unsigned, unsigned);
extern unsigned mine_fork_index(fork_fn);
extern void mine_invoke_fork(unsigned);

// A pthread key destructor receives only its value. Bind an immutable
// native entry to each distinct plain function, so foreign images can
// still get/set/delete the actual key and pthreads controls iteration.
typedef void (*destructor_fn)(void *);
enum { destructor_count=512 };
extern int mine_create_key(pthread_key_t *,unsigned);
extern unsigned mine_destructor_slot(destructor_fn);
extern void mine_destroy_value(unsigned,void *);

// Source handlers, queue-specific destructors and object finalizers share
// the dispatch_function_t ABI. Bind by function, never by object. Leave
// the original context, key, replacement and lifetime with libdispatch.
enum { dispatch_count=512 };
extern unsigned mine_dispatch_slot(dispatch_function_t);
extern void mine_dispatch_call_f(unsigned,void *);
extern void mine_native_finalizer(dispatch_object_t,unsigned);
extern void mine_native_specific(dispatch_queue_t,const void *,void *,unsigned);

enum work_kind { run, group_run, notify, after, barrier };
extern void mine_block_work(void *);
extern void mine_enqueue(enum work_kind, dispatch_group_t, dispatch_queue_t, dispatch_time_t, void *, const void *);

#if defined(MINE_TLV_REGISTER)
#include <ptrauth.h>
__attribute__((used)) static const char module_id[]="Mine.TLV.v23.register";
extern void *_NSConcreteMallocBlock[];
struct mine_wrapped_descriptor {
  unsigned long reserved;
  unsigned long size;
  void (* __ptrauth(ptrauth_key_asia, 1, 0) copy)(void *, const void *);
  void (* __ptrauth(ptrauth_key_asia, 1, 0) dispose)(const void *);
  const char *signature;
  const char *layout;
  const void *orig_desc;
  struct mine_wrapped_descriptor *next;
};
static pthread_mutex_t block_desc_lock = PTHREAD_MUTEX_INITIALIZER;
static struct mine_wrapped_descriptor *block_desc_buckets[256];
static void mine_native_block_dispose(const void *block) {
  const void *raw_desc = NULL;
  memcpy(&raw_desc, (const char *)block + 24, sizeof raw_desc);
  const struct mine_wrapped_descriptor *wd =
      (const struct mine_wrapped_descriptor *)ptrauth_strip(raw_desc, ptrauth_key_asda);
  mine_plain_block_dispose(block, wd->orig_desc);
}
static const void *wrap_block_descriptor(const struct mine_block_info *info) {
  const unsigned bucket = (unsigned)(((uintptr_t)info->orig_desc >> 4) & 255u);
  pthread_mutex_lock(&block_desc_lock);
  for (struct mine_wrapped_descriptor *cur = block_desc_buckets[bucket]; cur; cur = cur->next) {
    if (cur->orig_desc == info->orig_desc && cur->size == info->size &&
        cur->reserved == info->reserved && cur->signature == info->signature &&
        cur->layout == info->layout) {
      pthread_mutex_unlock(&block_desc_lock);
      return cur;
    }
  }
  struct mine_wrapped_descriptor *wd = malloc(sizeof *wd);
  if (!wd) abort();
  wd->reserved = info->reserved;
  wd->size = info->size;
  wd->copy = NULL;
  wd->dispose = mine_native_block_dispose;
  wd->signature = info->signature;
  wd->layout = info->layout;
  wd->orig_desc = info->orig_desc;
  wd->next = block_desc_buckets[bucket];
  block_desc_buckets[bucket] = wd;
  pthread_mutex_unlock(&block_desc_lock);
  return wd;
}
// Promote a verified plain ARM64 stack Block to a real _NSConcreteMallocBlock
// with a compiler-signed ISA and (when needed) a signed dispose trampoline.
// Global, already-heap, and native ARM64e Blocks go straight to _Block_copy
// so hardware authentication is never bypassed.
void *mine_copy_block(const void *src) {
  struct mine_block_info info;
  if (!mine_plain_block_info(src, &info)) return _Block_copy(src);
  char *dst = malloc(info.size);
  if (!dst) return NULL;
  memcpy(dst, src, info.size);
  unsigned flags = (info.flags & ~0xffffu) | (1u << 24) | 2u;
  memcpy(dst + 8, &flags, sizeof flags);
  if (info.flags & (1u << 25)) {
    const void *wd = wrap_block_descriptor(&info);
    memcpy(dst + 24, &wd, sizeof wd);
    mine_plain_block_copy_helpers(dst, src, info.orig_desc);
  }
  void * __ptrauth(ptrauth_key_objc_isa_pointer, 1, ptrauth_string_discriminator("isa")) *isa_slot =
      (void * __ptrauth(ptrauth_key_objc_isa_pointer, 1, ptrauth_string_discriminator("isa")) *)dst;
  *isa_slot = _NSConcreteMallocBlock;
  return dst;
}
// Plain captures run via the context-taking SDK entry points. Forward
// native or unrecognized Blocks unchanged to the original system API.
void mine_enqueue(enum work_kind kind, dispatch_group_t group, dispatch_queue_t queue,
                  dispatch_time_t when, void *saved, const void *original) {
  dispatch_block_t block=(dispatch_block_t)original;
  switch (kind) {
    case barrier:
      if (saved) dispatch_barrier_async_f(queue,saved,mine_block_work);
      else dispatch_barrier_async(queue,block);
      break;
    case run:
      if (saved) dispatch_async_f(queue,saved,mine_block_work);
      else dispatch_async(queue,block);
      break;
    case group_run:
      if (saved) dispatch_group_async_f(group,queue,saved,mine_block_work);
      else dispatch_group_async(group,queue,block);
      break;
    case notify:
      if (saved) dispatch_group_notify_f(group,queue,saved,mine_block_work);
      else dispatch_group_notify(group,queue,block);
      break;
    case after:
      if (saved) dispatch_after_f(when,queue,saved,mine_block_work);
      else dispatch_after(when,queue,block);
      break;
  }
}
#if !defined(__arm64e__)
#error Registration must be built for the system ABI
#endif
static void finish(void *record) { mine_finish_tlv(record); }
void mine_register_tlv(void *record) {
  _tlv_atexit(finish, record);
}
static void invoke_once(void *record) { mine_call_once(record); }
void mine_run_once(dispatch_once_t *token, void *record) {
  dispatch_once_f(token, record, invoke_once);
}
void mine_run_sync(dispatch_queue_t queue, void *record) {
  dispatch_sync_f(queue, record, invoke_once);
}
// The SDK waits for completion but retains asynchronous execution semantics
// (queue attributes, target queue and barriers). The record cannot escape.
void mine_run_wait(dispatch_queue_t queue, void *record, int barrier) {
  if (barrier) dispatch_barrier_async_and_wait_f(queue,record,invoke_once);
  else dispatch_async_and_wait_f(queue,record,invoke_once);
}
static void invoke_async(void *record) { mine_dispose_and_call(record); }
void mine_barrier_sync(dispatch_queue_t queue, void *record) {
  dispatch_barrier_sync_f(queue, record, invoke_once);
}
void mine_barrier_async(dispatch_queue_t queue, void *record) {
  dispatch_barrier_async_f(queue, record, invoke_async);
}
void mine_submit(dispatch_group_t group, dispatch_queue_t queue, void *record) {
  if (group) dispatch_group_async_f(group, queue, record, invoke_async);
  else dispatch_async_f(queue, record, invoke_async);
}
void mine_notify_f(dispatch_group_t group, dispatch_queue_t queue, void *record) {
  dispatch_group_notify_f(group, queue, record, invoke_async);
}
void mine_after_f(dispatch_time_t when, dispatch_queue_t queue, void *record) {
  dispatch_after_f(when, queue, record, invoke_async);
}
static void invoke_iteration(void *record, size_t index) { mine_iteration(record, index); }
void mine_apply(size_t count, dispatch_queue_t queue, void *record) {
  dispatch_apply_f(count, queue, record, invoke_iteration);
}
static void *start_thread(void *record) { return mine_thread_entry(record); }
int mine_start(pthread_t *thread, const pthread_attr_t *attr, void *record) {
  return pthread_create(thread, attr, start_thread, record);
}
#define FORK_ENTRY(n,i) static void fork_##n##i(void) { mine_invoke_fork((n)*8+(i)); }
SLOTS(FORK_ENTRY)
#undef FORK_ENTRY
#define FORK_NAME(n,i) fork_##n##i,
int mine_register_fork(unsigned prepare, unsigned parent, unsigned child) {
  static const fork_fn entries[]={ SLOTS(FORK_NAME) NULL };
  _Static_assert(sizeof entries/sizeof *entries==capacity+1,"fork callback count");
  if (prepare>capacity || parent>capacity || child>capacity) return ENOMEM;
  return pthread_atfork(entries[prepare],entries[parent],entries[child]);
}
#undef FORK_NAME
#define COLUMN(F,n,i) F(n,i,0) F(n,i,1) F(n,i,2) F(n,i,3) F(n,i,4) F(n,i,5) F(n,i,6) F(n,i,7)
#define ROW(n,i) COLUMN(DEFINE_DESTRUCTOR,n,i)
#define DEFINE_DESTRUCTOR(n,i,j) static void destroy_##n##i##j(void *value) { \
  mine_destroy_value((n)*64+(i)*8+(j),value); }
SLOTS(ROW)
#undef ROW
#define ROW(n,i) COLUMN(DESTRUCTOR_ENTRY,n,i)
#define DESTRUCTOR_ENTRY(n,i,j) destroy_##n##i##j,
int mine_create_key(pthread_key_t *key,unsigned slot) {
  static const destructor_fn entries[]={ SLOTS(ROW) };
  _Static_assert(sizeof entries/sizeof *entries==destructor_count,"destructor count");
  if (slot>destructor_count) return EAGAIN;
  return pthread_key_create(key,slot==destructor_count ? NULL : entries[slot]);
}
#undef ROW
#define ROW(n,i) COLUMN(DEFINE_SOURCE,n,i)
#define DEFINE_SOURCE(n,i,j) static void source_##n##i##j(void *value) { \
  mine_dispatch_call_f((n)*64+(i)*8+(j),value); }
SLOTS(ROW)
#undef ROW
#define ROW(n,i) COLUMN(SOURCE_ENTRY,n,i)
#define SOURCE_ENTRY(n,i,j) source_##n##i##j,
static const dispatch_function_t dispatch_entries[]={ SLOTS(ROW) };
_Static_assert(sizeof dispatch_entries/sizeof *dispatch_entries==dispatch_count,"dispatch callback count");
#undef ROW
static dispatch_function_t native_dispatch_entry(unsigned index) {
  // These two C setters have neither a Block variant nor an error return.
  // Never silently drop the cleanup or substitute a previous callback.
  if (index>dispatch_count) abort();
  return index==dispatch_count ? NULL : dispatch_entries[index];
}
void mine_native_finalizer(dispatch_object_t object,unsigned index) {
  dispatch_set_finalizer_f(object,native_dispatch_entry(index));
}
void mine_native_specific(dispatch_queue_t queue,const void *key,void *value,unsigned index) {
  dispatch_queue_set_specific(queue,key,value,native_dispatch_entry(index));
}
#define NATIVE_SOURCE(kind) \
  void mine_native_##kind(dispatch_source_t s,unsigned index) { \
    dispatch_source_set_##kind##_handler_f(s,native_dispatch_entry(index)); \
  }
NATIVE_SOURCE(event)
NATIVE_SOURCE(cancel)
NATIVE_SOURCE(registration)
#undef NATIVE_SOURCE
#define OBSERVER(n,i) static void observe_##n##i(const struct mach_header *h, intptr_t slide) { \
  mine_image_event((n)*8+(i), h, slide); }
SLOTS(OBSERVER)
#define ENTRY(n,i) observe_##n##i,
void mine_watch_image(unsigned index, int remove) {
  static const image_fn entries[] = { SLOTS(ENTRY) };
  _Static_assert(sizeof(entries)/sizeof(entries[0]) == capacity, "observer count");
  if (index >= capacity) abort();
  if (remove) _dyld_register_func_for_remove_image(entries[index]);
  else _dyld_register_func_for_add_image(entries[index]);
}
#else
#if defined(__arm64e__)
#error The callback belongs to a plain ARM64 client
#endif
#include "plain_capture.h"
extern void mine_assign_field(void *,const void *,int);
extern void mine_dispose_field(const void *,int);
struct tlv_record {
  void (*destroy)(void *);
  void *value;
};
// Synchronous calls use the caller's stack. Never send a plain Block
// through a system API which might copy it or retain its captures.
struct apply_record {
  void *context;
  void (*function)(void *, size_t);
  void (^block)(size_t);
};
struct once_record {
  void *context;
  dispatch_function_t function;
  dispatch_block_t block;
};
struct work_record {
  dispatch_function_t function;
  void *argument;
};
struct thread_record {
  void *(*start)(void *);
  void *argument;
};
#if defined(MINE_TLV_CALL)
#include <objc/objc.h>
__attribute__((used)) static const char module_id[]="Mine.TLV.v23.call";
int mine_plain_block_info(const void *src, struct mine_block_info *out) {
  if (!out) return 0;
  const struct Capture *c = mine_plain_stack(src);
  if (!c) return 0;
  const char *signature = NULL, *layout = NULL;
  if (c->flags & has_signature) {
    const char *const *ext = (const char *const *)((const char *)c->desc + ((c->flags & helpers) ? 32 : 16));
    signature = ext[0];
    if (c->flags & extended_layout) layout = ext[1];
  }
  *out = (struct mine_block_info){
    .reserved = c->desc->reserved,
    .size = c->desc->size,
    .signature = signature,
    .layout = layout,
    .orig_desc = c->desc,
    .flags = c->flags,
  };
  return 1;
}
void mine_plain_block_copy_helpers(void *dst, const void *src, const void *orig_desc) {
  const struct Description *d = (const struct Description *)orig_desc;
  d->copy(dst, src);
}
void mine_plain_block_dispose(const void *block, const void *orig_desc) {
  const struct Description *d = (const struct Description *)orig_desc;
  d->dispose(block);
}
// A captured Block field has exactly one owner, the compiler-generated
// copy/destroy pair. ARC may use objc_release instead of _Block_object_dispose.
// Keeping a second list of captured children would release heap Blocks twice.
// These entry points import libSystem directly and must never call the bridge.
void mine_assign_field(void *dst,const void *src,int flags) {
  _Block_object_assign(dst,src,flags);
}
void mine_dispose_field(const void *src,int flags) {
  _Block_object_dispose(src,flags);
}
void mine_notify_call(void *ptr,int token) { ((notify_handler_t)ptr)(token); }
void mine_notify_free(void *ptr) { mine_capture_release(ptr); }
// Metal passes an Objective-C receiver, not a dispatch context. Only
// this plain module may copy the client's captures or invoke its Block.
void *mine_save_metal_handler(const void *block) { return mine_capture_save(block); }
void mine_invoke_metal_handler(void *saved, id buffer) {
  ((void (^)(id))saved)(buffer);
}
void mine_source_invoke(void *ptr) { ((dispatch_block_t)ptr)(); }
bool mine_region_invoke(const void *ptr,dispatch_data_t region,size_t offset,
                        const void *buffer,size_t length) {
  return ((dispatch_data_applier_t)ptr)(region,offset,buffer,length);
}
void mine_block_work(void *ptr) {
  dispatch_block_t block=(dispatch_block_t)ptr;
  block();
  mine_capture_release(ptr);
}
static _Atomic(image_fn) observers[capacity];
static _Atomic(fork_fn) fork_functions[capacity];
_Static_assert(ATOMIC_POINTER_LOCK_FREE==2, "fork callbacks need lock-free reads");
unsigned mine_fork_index(fork_fn fn) {
  if (!fn) return capacity;
  for (unsigned i=0;i<capacity;++i) {
    fork_fn current=atomic_load_explicit(&fork_functions[i],memory_order_acquire);
    if (!current && atomic_compare_exchange_strong(&fork_functions[i],&current,fn)) return i;
    if (current==fn) return i;
  }
  return capacity+1;
}
void mine_invoke_fork(unsigned slot) {
  // The child may run before exec. No locking, allocation or image lookup.
  if (slot>=capacity) abort();
  fork_fn fn=atomic_load_explicit(&fork_functions[slot],memory_order_acquire);
  if (!fn) abort();
  fn();
}
static _Atomic(destructor_fn) destructors[destructor_count];
static _Atomic(dispatch_function_t) dispatch_functions[dispatch_count];
static unsigned callback_index(_Atomic(dispatch_function_t) *table,unsigned size,dispatch_function_t fn) {
  if (!fn) return size;
  for (unsigned i=0;i<size;++i) {
    dispatch_function_t current=atomic_load_explicit(&table[i],memory_order_acquire);
    if (!current && atomic_compare_exchange_strong(&table[i],&current,fn)) return i;
    if (current==fn) return i;
  }
  return size+1;
}
unsigned mine_dispatch_slot(dispatch_function_t fn) {
  return callback_index(dispatch_functions,dispatch_count,fn);
}
void mine_dispatch_call_f(unsigned slot,void *value) {
  if (slot>=dispatch_count) abort();
  dispatch_function_t fn=atomic_load_explicit(&dispatch_functions[slot],memory_order_acquire);
  fn(value);
}
unsigned mine_destructor_slot(destructor_fn fn) {
  return callback_index(destructors,destructor_count,fn);
}
void mine_destroy_value(unsigned slot,void *value) {
  if (slot>=destructor_count) abort();
  destructor_fn fn=atomic_load_explicit(&destructors[slot],memory_order_acquire);
  fn(value);
}
static atomic_uint next;
void mine_image_event(unsigned index, const struct mach_header *h, intptr_t slide) {
  if (index >= capacity) abort();
  image_fn fn = atomic_load_explicit(&observers[index], memory_order_acquire);
  fn(h, slide);
}
unsigned mine_reserve_observer(image_fn fn) {
  unsigned index = atomic_fetch_add_explicit(&next, 1, memory_order_relaxed);
  if (index >= capacity || !fn) abort();
  atomic_store_explicit(&observers[index], fn, memory_order_release);
  return index;
}
void mine_iteration(void *ptr, size_t index) {
  const struct apply_record *entry = ptr;
  if (entry->function) entry->function(entry->context, index);
  else entry->block(index);
}
void mine_call_once(void *ptr) {
  struct once_record *entry = ptr;
  if (entry->function) entry->function(entry->context);
  else entry->block();
}
// Release the cookie before entering application code, including clients
// which call pthread_exit or end up cancelled in the callback.
void mine_dispose_and_call(void *ptr) {
  struct work_record job = *(struct work_record *)ptr;
  free(ptr);
  job.function(job.argument);
}
void *mine_thread_entry(void *ptr) {
  struct thread_record job = *(struct thread_record *)ptr;
  free(ptr);
  return job.start(job.argument);
}
void mine_finish_tlv(void *ptr) {
  struct tlv_record entry = *(struct tlv_record *)ptr;
  free(ptr);
  entry.destroy(entry.value);
}
#else
__attribute__((used)) static const char module_id[]="Mine.TLV.v23.abi";
// The call module binds to libSystem directly. Tail calls preserve the
// requesting image for caller-relative lookups (RTLD_NEXT, RTLD_SELF).
extern void *mine_dynamic_lookup(void *, const char *);
void *dlsym(void *handle, const char *name) {
  __attribute__((musttail)) return mine_dynamic_lookup(handle, name);
}
void *_Block_copy(const void *block) { return mine_copy_block(block); }
void _Block_object_assign(void *dst,const void *src,int flags) {
  // BLOCK_FIELD_IS_BLOCK. Promote only a verified plain stack Block.
  // Heap, global and byref fields retain the SDK's ownership semantics.
  if (flags == 7) {
    struct mine_block_info info;
    if (mine_plain_block_info(src, &info)) {
      void *copied = mine_copy_block(src);
      memcpy(dst, &copied, sizeof copied);
      return;
    }
  }
  mine_assign_field(dst,src,flags);
}
void _Block_object_dispose(const void *src,int flags) { mine_dispose_field(src,flags); }
extern uint32_t mine_notify_register(const char *,int *,dispatch_queue_t,void *,const void *);
uint32_t notify_register_dispatch(const char *name,int *token,dispatch_queue_t q,notify_handler_t b) {
  void *saved = mine_capture_save(b);
  static atomic_uint reports;
  if (getenv("MINE_TRACE_NOTIFY_ABI") && atomic_load_explicit(&reports, memory_order_relaxed) < 64 &&
      atomic_fetch_add_explicit(&reports, 1, memory_order_relaxed) < 64) {
    const int original = errno;
    fputs(saved ? "Mine notify ABI: plain callback captured\n" : "Mine notify ABI: original callback forwarded\n",
          stderr);
    errno = original;
  }
  return mine_notify_register(name,token,q,saved,b);
}
void dispatch_async(dispatch_queue_t q,dispatch_block_t b) {
  mine_enqueue(run,NULL,q,0,mine_capture_save(b),b);
}
extern dispatch_block_t mine_block_create(dispatch_block_flags_t,bool,dispatch_qos_class_t,int,
                                          void *,const void *);
extern void mine_block_perform(dispatch_block_flags_t,void *,bool);
extern void mine_block_notify(const void *,dispatch_queue_t,void *,const void *);
extern dispatch_data_t mine_data_create(const void *,size_t,dispatch_queue_t,void *,const void *);
extern bool mine_data_apply(dispatch_data_t,const void *,bool);
// SDK noescape callbacks borrow the current frame. Classify only the
// invoke target, since the compiler is free to omit copy/dispose helpers.
static bool plain_invoke(const void *callback) {
  const struct Capture *block=(const struct Capture *)callback;
  return block && mine_plain_callback((const void *)block->invoke,NULL);
}
dispatch_block_t dispatch_block_create(dispatch_block_flags_t flags,dispatch_block_t work) {
  return mine_block_create(flags,false,0,0,mine_capture_save(work),work);
}
dispatch_block_t dispatch_block_create_with_qos_class(dispatch_block_flags_t flags,
                                                      dispatch_qos_class_t qos,int priority,
                                                      dispatch_block_t work) {
  return mine_block_create(flags,true,qos,priority,mine_capture_save(work),work);
}
void dispatch_block_perform(dispatch_block_flags_t flags,DISPATCH_NOESCAPE dispatch_block_t work) {
  mine_block_perform(flags,work,plain_invoke(work));
}
void dispatch_block_notify(dispatch_block_t work,dispatch_queue_t q,dispatch_block_t callback) {
  mine_block_notify(work,q,mine_capture_save(callback),callback);
}
dispatch_data_t dispatch_data_create(const void *buffer,size_t length,dispatch_queue_t q,
                                     dispatch_block_t destructor) {
  // The SDK recognizes these by identity. They are not client captures.
  const bool special=destructor==DISPATCH_DATA_DESTRUCTOR_DEFAULT ||
                     destructor==DISPATCH_DATA_DESTRUCTOR_FREE ||
                     destructor==DISPATCH_DATA_DESTRUCTOR_MUNMAP;
  return mine_data_create(buffer,length,q,special ? NULL : mine_capture_save(destructor),destructor);
}
bool dispatch_data_apply(dispatch_data_t data,DISPATCH_NOESCAPE dispatch_data_applier_t applier) {
  return mine_data_apply(data,applier,plain_invoke(applier));
}
#define SOURCE_SETTER(kind) \
  extern void mine_source_##kind(dispatch_source_t, void *, const void *); \
  void dispatch_source_set_##kind##_handler(dispatch_source_t source, dispatch_block_t block) { \
    mine_source_##kind(source, mine_capture_save(block), block); \
  }
SOURCE_SETTER(event)
SOURCE_SETTER(cancel)
SOURCE_SETTER(registration)
#undef SOURCE_SETTER
void dispatch_set_finalizer_f(dispatch_object_t object,dispatch_function_t fn) {
  mine_native_finalizer(object,mine_dispatch_slot(fn));
}
void dispatch_queue_set_specific(dispatch_queue_t queue,const void *key,void *value,
                                 dispatch_function_t destructor) {
  mine_native_specific(queue,key,value,mine_dispatch_slot(destructor));
}
// A full table still permits new handlers through Block capture. For that
// uncommon case use the SDK contract: event at installation, others at call.
#define SOURCE_FUNCTION(kind,snapshot) \
  extern void mine_native_##kind(dispatch_source_t,unsigned); \
  void dispatch_source_set_##kind##_handler_f(dispatch_source_t s, dispatch_function_t fn) { \
    unsigned index=mine_dispatch_slot(fn); \
    if (index<=dispatch_count) { mine_native_##kind(s,index); return; } \
    void *context=snapshot ? dispatch_get_context(s) : NULL; \
    dispatch_source_set_##kind##_handler(s, ^{ fn(snapshot ? context : dispatch_get_context(s)); }); \
  }
SOURCE_FUNCTION(event,1)
SOURCE_FUNCTION(cancel,0)
SOURCE_FUNCTION(registration,0)
#undef SOURCE_FUNCTION
void dispatch_barrier_async(dispatch_queue_t q, dispatch_block_t b) {
  mine_enqueue(barrier,NULL,q,0,mine_capture_save(b),b);
}
void dispatch_group_async(dispatch_group_t g,dispatch_queue_t q,dispatch_block_t b) {
  mine_enqueue(group_run,g,q,0,mine_capture_save(b),b);
}
void dispatch_group_notify(dispatch_group_t g,dispatch_queue_t q,dispatch_block_t b) {
  mine_enqueue(notify,g,q,0,mine_capture_save(b),b);
}
void dispatch_after(dispatch_time_t t,dispatch_queue_t q,dispatch_block_t b) {
  mine_enqueue(after,NULL,q,t,mine_capture_save(b),b);
}

#undef dispatch_once_f
#undef dispatch_once
extern unsigned mine_reserve_observer(image_fn);
void _dyld_register_func_for_add_image(image_fn fn) {
  mine_watch_image(mine_reserve_observer(fn), 0);
}
void _dyld_register_func_for_remove_image(image_fn fn) {
  mine_watch_image(mine_reserve_observer(fn), 1);
}
void dispatch_once_f(dispatch_once_t *token, void *context, dispatch_function_t function) {
  struct once_record entry = {context, function, NULL};
  mine_run_once(token, &entry);
}
void dispatch_once(dispatch_once_t *token, DISPATCH_NOESCAPE dispatch_block_t block) {
  struct once_record entry = {NULL, NULL, block};
  mine_run_once(token, &entry);
}
void dispatch_sync_f(dispatch_queue_t queue, void *arg, dispatch_function_t function) {
  struct once_record entry = {arg, function, NULL};
  mine_run_sync(queue, &entry);
}
void dispatch_sync(dispatch_queue_t queue, DISPATCH_NOESCAPE dispatch_block_t block) {
  struct once_record entry = {NULL, NULL, block};
  mine_run_sync(queue, &entry);
}
void dispatch_async_and_wait_f(dispatch_queue_t queue, void *context, dispatch_function_t fn) {
  struct once_record entry = {context, fn, NULL};
  mine_run_wait(queue, &entry, 0);
}
void dispatch_async_and_wait(dispatch_queue_t queue, DISPATCH_NOESCAPE dispatch_block_t block) {
  struct once_record entry = {NULL, NULL, block};
  mine_run_wait(queue, &entry, 0);
}
void dispatch_barrier_async_and_wait_f(dispatch_queue_t queue, void *context, dispatch_function_t fn) {
  struct once_record entry = {context, fn, NULL};
  mine_run_wait(queue, &entry, 1);
}
void dispatch_barrier_async_and_wait(dispatch_queue_t queue, DISPATCH_NOESCAPE dispatch_block_t block) {
  struct once_record entry = {NULL, NULL, block};
  mine_run_wait(queue, &entry, 1);
}
void dispatch_barrier_sync_f(dispatch_queue_t queue, void *arg, dispatch_function_t function) {
  struct once_record entry = {arg, function, NULL};
  mine_barrier_sync(queue, &entry);
}
void dispatch_barrier_sync(dispatch_queue_t queue, DISPATCH_NOESCAPE dispatch_block_t block) {
  struct once_record entry = {NULL, NULL, block};
  mine_barrier_sync(queue, &entry);
}
static struct work_record *save_work(void *arg, dispatch_function_t function) {
  struct work_record *entry = malloc(sizeof *entry);
  if (!entry) abort();
  *entry = (struct work_record){function, arg};
  return entry;
}
void dispatch_barrier_async_f(dispatch_queue_t queue, void *arg, dispatch_function_t function) {
  mine_barrier_async(queue, save_work(arg, function));
}
void dispatch_async_f(dispatch_queue_t queue, void *arg, dispatch_function_t function) {
  mine_submit(NULL, queue, save_work(arg, function));
}
void dispatch_group_async_f(dispatch_group_t group, dispatch_queue_t queue,
                            void *arg, dispatch_function_t function) {
  mine_submit(group, queue, save_work(arg, function));
}
void dispatch_group_notify_f(dispatch_group_t group, dispatch_queue_t queue,
                             void *arg, dispatch_function_t function) {
  mine_notify_f(group, queue, save_work(arg, function));
}
void dispatch_after_f(dispatch_time_t when, dispatch_queue_t queue,
                      void *arg, dispatch_function_t function) {
  mine_after_f(when, queue, save_work(arg, function));
}
// Both forms join all iterations before returning. Keep the record on the
// caller's stack, including when the system runs iterations on other workers.
void dispatch_apply_f(size_t count, dispatch_queue_t queue, void *arg,
                      void (*function)(void *, size_t)) {
  struct apply_record entry = {arg, function, NULL};
  mine_apply(count, queue, &entry);
}
void dispatch_apply(size_t count, dispatch_queue_t queue,
                    DISPATCH_NOESCAPE void (^block)(size_t)) {
  struct apply_record entry = {NULL, NULL, block};
  mine_apply(count, queue, &entry);
}
int pthread_key_create(pthread_key_t *key,destructor_fn fn) {
  return mine_create_key(key,mine_destructor_slot(fn));
}
int pthread_atfork(fork_fn prepare, fork_fn parent, fork_fn child) {
  if ((prepare && !mine_plain_callback((const void *)prepare,NULL)) ||
      (parent && !mine_plain_callback((const void *)parent,NULL)) ||
      (child && !mine_plain_callback((const void *)child,NULL))) return EINVAL;
  return mine_register_fork(mine_fork_index(prepare),mine_fork_index(parent),mine_fork_index(child));
}
int pthread_create(pthread_t *thread, const pthread_attr_t *attr,
                   void *(*start)(void *), void *arg) {
  struct thread_record *entry = malloc(sizeof *entry);
  if (!entry) return EAGAIN;
  *entry = (struct thread_record){start, arg};
  int result = mine_start(thread, attr, entry);
  if (result) free(entry);
  return result;
}
void _tlv_atexit(void (*destroy)(void *), void *value) {
  struct tlv_record *entry = malloc(sizeof *entry);
  if (!entry) abort();
  *entry = (struct tlv_record){destroy, value};
  mine_register_tlv(entry);
}
#endif
#endif
