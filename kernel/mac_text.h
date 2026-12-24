// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstring>
#include <new>
#include <sys/mman.h>
#include <unistd.h>

namespace idroid::mactext {
// One in-memory handoff between the panel reader and the preview desktop.
// The generation makes a tardy pasteboard acknowledgement harmless.
struct Mailbox {
  std::atomic_flag busy = ATOMIC_FLAG_INIT;
  unsigned serial, pending, ready, bytes;
  unsigned char data[8192];
};
inline Mailbox* box;
inline void initialize() {
  if (box) return;
  auto p = mmap(nullptr, sizeof(Mailbox), PROT_READ | PROT_WRITE,
                MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  if (p != MAP_FAILED) box = new(p) Mailbox{};
}
inline bool enter() {
  return box && !box->busy.test_and_set(std::memory_order_acquire);
}
inline void leave() { box->busy.clear(std::memory_order_release); }
inline unsigned receive(void* out, size_t capacity) {
  if (!enter()) return 0;
  unsigned size = 0;
  if (box->pending && box->bytes && capacity >= box->bytes + 4) {
    memcpy(out, &box->pending, 4);
    memcpy(static_cast<char*>(out) + 4, box->data, box->bytes);
    size = box->bytes + 4;
    memset(box->data, 0, box->bytes);
    box->bytes = 0;
  }
  leave();
  return size;
}
inline bool accept(unsigned id) {
  if (!id || !enter()) return false;
  bool current = box->pending == id && !box->bytes;
  if (current) box->ready = id;
  leave();
  return current;
}
inline bool submit(const void* data, unsigned size) {
  if (!size || size > sizeof(box->data) || !enter()) return false;
  if (box->pending) { leave(); return false; }
  if (!++box->serial) ++box->serial;
  auto id = box->pending = box->serial;
  box->bytes = size;
  memcpy(box->data, data, size);
  leave();
  for (int n = 0; n < 410; ++n) {
    usleep(2000);
    if (!enter()) continue;
    bool ok = box->ready == id;
    if (ok || n >= 400) {
      memset(box->data, 0, box->bytes);
      box->pending = box->ready = box->bytes = 0;
      leave();
      return ok;
    }
    leave();
  }
  return false;
}
} // namespace idroid::mactext
