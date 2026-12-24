// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdlib.h>
#ifndef __arm64e__
#error Native capture ownership belongs to the SDK registration module
#endif

// Copying the native Block retains the opaque caller record. The last
// owner returns it to the module that knows the caller's capture ABI.
// No plain Block descriptor is copied or interpreted in the SDK ABI.
namespace mine {
template<void (*Release)(void *)>
class __attribute__((visibility("hidden"))) NativeCaptureOwner {
  struct Record { unsigned references; void *payload; };
  Record *r;
public:
  explicit NativeCaptureOwner(void *payload) : r(static_cast<Record *>(malloc(sizeof(Record)))) {
    if (!r) abort();
    *r={1,payload};
  }
  NativeCaptureOwner(const NativeCaptureOwner& src) : r(src.r) {
    __atomic_add_fetch(&r->references,1,__ATOMIC_RELAXED);
  }
  NativeCaptureOwner& operator=(const NativeCaptureOwner&)=delete;
  ~NativeCaptureOwner() {
    if (!__atomic_sub_fetch(&r->references,1,__ATOMIC_ACQ_REL)) {
      Release(r->payload);
      free(r);
    }
  }
  void *get() const { return r->payload; }
};
} // namespace mine
