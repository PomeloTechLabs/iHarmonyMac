// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cassert>
#include <filesystem>
#include <fstream>
#include "guest_context.h"
#include "bsd.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
// The file tests use real path resolution, open, stat and exec cleanup.
// Unrelated device and PTY handlers should never run in this fixture.
char g_exe_path[1024]{};
int create_host_thread(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*) { std::abort(); }
namespace iokit { bool disk_node(const char*, bool*, uint32_t*) { std::abort(); } }
namespace setup_disk {
inline ino_t image_inode = 0;
bool enabled() { return image_inode != 0; }
bool is_image(const struct stat& info) { return enabled() && info.st_ino == image_inode; }
int open_image(int) { std::abort(); }
}
namespace proc {
int32_t self_pid() { return 401; }
int signal_terminal_job(int32_t, int32_t, uint64_t, int) { std::abort(); }
}
namespace kevent { int duplicate_fd(int, int, int, int) { std::abort(); } }
namespace fsevents { int open_device() { std::abort(); } }
namespace audit_device { int open_device(int) { std::abort(); } }
namespace hostlink { int audio_open(bool) { std::abort(); } }
namespace loader { bool macos_profile() { return true; } }
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace proc { Cred& cred() { static Cred current{}; return current; } }
}
