// SPDX-License-Identifier: GPL-3.0-or-later
// LLVM 20 libc++ creates exactly one pthread key for __thread_struct.
// Register the destructor with the system pthread library in its native ABI.
// This module is paired only with thread.cpp from the same LLVM build.
#include <pthread.h>
#if defined(MINE_THREAD_OWNER)
#include <thread>
extern "C" void mine_destroy_thread(void* value) {
  delete static_cast<std::__thread_struct*>(value);
}
#else
#ifdef MINE_MAIN_RUNTIME
// Resolve just this C entry from the application that owns the thread
// object. Pulling in the system C++ runtime would coalesce weak vtables.
extern "C" void mine_destroy_thread(void*);
static void destroy_thread_struct(void* value) {
  mine_destroy_thread(value);
}
#else
#include <thread>

static void destroy_thread_struct(void* value) {
  delete static_cast<std::__thread_struct*>(value);
}
#endif

extern "C" int mine_cxx_thread_key(pthread_key_t* key, void (*)(void*)) {
  return pthread_key_create(key, destroy_thread_struct);
}
#endif
