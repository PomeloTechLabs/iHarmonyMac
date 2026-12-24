// SPDX-License-Identifier: GPL-3.0-or-later
// Registration and cancellation belong to libnotify and libdispatch. Let the compiler
// retain the plain context for the lifetime of every native Block copy.
#include <notify.h>
#include "native_capture_owner.h"

#ifndef __arm64e__
#error Native notification registration only
#endif

extern "C" void mine_notify_call(void *,int);
extern "C" void mine_notify_free(void *);
extern "C" void mine_source_invoke(void *);
extern "C" bool mine_region_invoke(const void *,dispatch_data_t,size_t,const void *,size_t);

using Owner = mine::NativeCaptureOwner<mine_notify_free>;

extern "C" uint32_t mine_notify_register(const char *name,int *token,dispatch_queue_t queue,
                                          void *saved,const void *original) {
  if (!saved) return notify_register_dispatch(name,token,queue,(notify_handler_t)original);
  Owner owner(saved);
  return notify_register_dispatch(name,token,queue,^(int t) { mine_notify_call(owner.get(),t); });
}

// Both single-shot completions and repeatedly delivered sources are
// owned by the last native copy, including cancellation without delivery.
template <typename Setter>
static auto install_handler(Setter setter, void *saved, const void *original) {
  if (!saved) return setter((dispatch_block_t)original);
  Owner owner(saved);
  return setter(^{ mine_source_invoke(owner.get()); });
}

extern "C" dispatch_block_t mine_block_create(dispatch_block_flags_t flags,bool explicit_qos,
                                              dispatch_qos_class_t qos,int priority,
                                              void *saved,const void *original) {
  return install_handler([&](dispatch_block_t handler) {
    return explicit_qos ? dispatch_block_create_with_qos_class(flags,qos,priority,handler)
                        : dispatch_block_create(flags,handler);
  },saved,original);
}
extern "C" void mine_block_perform(dispatch_block_flags_t flags,void *callback,bool plain) {
  if (plain) dispatch_block_perform(flags,^{ mine_source_invoke(callback); });
  else dispatch_block_perform(flags,(dispatch_block_t)callback);
}
extern "C" void mine_block_notify(const void *work, dispatch_queue_t queue,
                                    void *saved, const void *original) {
  // work is the original dispatch_block_create object. Its identity
  // carries completion and cancellation state, so only wrap the observer.
  install_handler([&](dispatch_block_t handler) {
    dispatch_block_notify((dispatch_block_t)work,queue,handler);
  },saved,original);
}
extern "C" dispatch_data_t mine_data_create(const void *data,size_t length,dispatch_queue_t queue,
                                             void *saved,const void *original) {
  return install_handler([&](dispatch_block_t handler) {
    return dispatch_data_create(data,length,queue,handler);
  },saved,original);
}
extern "C" bool mine_data_apply(dispatch_data_t data,const void *callback,bool plain) {
  // The SDK guarantees a synchronous traversal. Preserve early termination,
  // offsets and the region's original lifetime without retaining the caller.
  if (!plain) return dispatch_data_apply(data,(dispatch_data_applier_t)callback);
  return dispatch_data_apply(data, ^bool(dispatch_data_t region,size_t offset,
                                          const void *buffer,size_t length) {
    return mine_region_invoke(callback,region,offset,buffer,length);
  });
}

#define SOURCE_SETTER(kind) \
  extern "C" void mine_source_##kind(dispatch_source_t source, void *saved, const void *original) { \
    install_handler([&](dispatch_block_t handler) { \
      dispatch_source_set_##kind##_handler(source,handler); \
    },saved,original); \
  }
SOURCE_SETTER(event)
SOURCE_SETTER(cancel)
SOURCE_SETTER(registration)
#undef SOURCE_SETTER
