// SPDX-License-Identifier: GPL-3.0-or-later

// IOSurface, as IOSurface.framework's client sees the kernel (IOSurfaceRootUserClient):
// surfaces are files beside the guest root that every process maps by id, a table of them
// sits in the shared arena. Each file starts with one page of state shared by all clients
// (seed, use count, ...) followed by the pixels.
//
// With a GPU whose host has a surface RAM (kernel/gpu.h), a surface is a part of that one file
// instead, laid out the same, so the GPU works on its pixels in place: the host's device keeps
// its own copy of a surface it draws into, and a CPU's lock of the surface (the lock trap) is
// where that copy reaches the pixels.
#pragma once
#include <cstdint>
#include <sys/types.h>
#include <string>
#include <vector>

namespace idroid::iosurface {

struct Plane {
  uint64_t width, height, offset, bytes_per_row, size;
  uint16_t bytes_per_element;
  uint8_t element_width, element_height;
};

// The creation properties that decide a surface's layout (0: derive it).
struct Props {
  uint64_t width, height, bytes_per_row, alloc_size;
  uint32_t pixel_format, plane_count, cache_mode;
  uint16_t bytes_per_element;
  uint8_t element_width, element_height;
  Plane planes[4];
};

// Creates the shared table (first process, before any fork).
void init();
#if !defined(NDEBUG) || (defined(__OHOS__) && defined(MINE_TECH_PREVIEW))
struct OwnerSample {
  int task=-1;
  int32_t pid{};
  uint64_t epoch{}, sole_kib{}, active_kib{};
};
OwnerSample pressure_owner();
#endif
#ifndef NDEBUG
void report_owners();
#endif
// Forgets this process's mappings (exec: the address space is gone).
void reset();
// In a fork's child: a lock a thread of the parent's held is not held here.
void reset_after_fork();
void port_gone(uint32_t id);
// A task's mappings can outlive all its threads. Transfer their ledger
// before the IPC slot is reused, release the pixels outside the IPC lock.
struct ClientRow;
struct ClientExit {
  ClientExit() = default;
  ClientExit(const ClientExit&) = delete;
  ClientExit& operator=(const ClientExit&) = delete;
  void take(int slot, bool retiring);
  // Single consumer in the session owner. Pass false to close the
  // queue and finish all previously transferred rows before shutdown.
  static void collect(bool running);
  ~ClientExit();
 private:
  ClientRow* counts = nullptr;
  int task = -1;
};
pid_t fork_clients(int child, pid_t (*run)());

// A user-client method (io_connect_method on IOSurfaceRoot). props is set for selector 0.
// Returns an IOReturn; struct_out is resized to the bytes produced.
int32_t method(uint32_t selector, const std::vector<uint64_t>& in, const std::string& struct_in,
               const Props* props, std::vector<uint64_t>& out, std::vector<uint8_t>& struct_out);

// iokit_user_client_trap on IOSurfaceRoot: index and its arguments. Returns an IOReturn.
uint64_t trap(uint32_t index, const uint64_t* p);

// For the framebuffer: takes a reference to the surface (as the display does to the
// buffer it shows) and gives its layout and its pixels in this process, which stay mapped
// until unhold. False if there is no such surface.
bool hold(uint32_t id, Props* layout, void** base);
void unhold(uint32_t id);

// For the GPU (the bundle's ask for a surface's block in place): where the pixels of surface
// `id`, which this process maps at `base` and asks `length` bytes of, lie in the surface RAM,
// as whole pages. False for a surface that lies in none, or is not that. The surface's CPU
// locks go to the GPU's host from here on. Keep both the mapping and
// backing allocation until the host has answered registration.
class GpuPages {
  uint32_t held = 0;
 public:
  uint64_t offset = 0, length = 0;
  bool may_defer = false;
  GpuPages(uint32_t id, uint64_t base, uint64_t required);
  ~GpuPages();
  GpuPages(const GpuPages&) = delete;
  GpuPages& operator=(const GpuPages&) = delete;
  explicit operator bool() const { return held != 0; }
};
// Before this process reads the pixels of surface `id` without a lock of the client's (the
// panel link's scan of the front buffer): they hold what the GPU drew.
bool cpu_reads(uint32_t id, bool require_ready = false);
// Only a process with a live mapping can query the two CPU write seeds.
bool panel_offset(uint32_t id, uint64_t length, uint64_t* offset);
bool write_seeds(uint32_t id, uint64_t* started, uint64_t* finished);

}  // namespace idroid::iosurface
