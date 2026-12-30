// SPDX-License-Identifier: GPL-3.0-or-later

// gpu-host: the GPU's host process for ikernel's guests.
//
//   gpu-host [-v] [--display RELAY [--mode WxH]] [--surface-ram MiB] SOCKET
//                                                   ("@name": the abstract namespace)
//
// It holds reims-vgpu's graphics device (libreims_vgpu, on this host's Vulkan) and does for
// each guest process what the guest's accelerator kext does on a Mac: the device's start, the
// control ring (every create, destroy, grant and close, and their answers), the region's
// blocks, the context numbers and resource-id chunks, the queues' doorbells and the wake of a
// process's completion thread. A guest process reaches it through ikernel (kernel/gpu.cpp,
// kernel/gpu_link.h), which carries the calls of its Metal bundle on the accelerator's user
// client here as they are, and maps the region's blocks the process is given out of the
// region's file.
//
// Shared events cross processes as the kext carries them (RgfxSharedEventUserClient.hpp): a
// port's Export and Import are posted here, and the driver takes the device's
// SHARED_EVENT_NAMES. The display's part in them is here too: a context of this process's own
// holds each event a swap names, so it learns the values the GPU gives it and sets it once
// the swap's surface is off the glass (kEventWait, kEventSignal).
//
// With --display the panel's pictures go to the screen as the GPU drew them (display_out.hpp,
// kernel/display_link.h): the device has a window, an image reader's, and a swap's surface is
// presented to it (kPresent) by the IOSurface's id, as the framebuffer driver presents one.
//
// IOSurfaces go in place (surface blocks, the kext's RgfxAcceleratorContexts.cpp and
// RgfxAcceleratorLocks.cpp): the surfaces' memory is one file of this process's making, the
// "surface RAM", which ikernel allocates every surface from (kSurfaceRam) and the device has as
// its guest's memory map. A surface's block names its pages there, cached: the GPU keeps its
// own copy of the surface, and the pages and that copy meet only at a CPU lock of the surface
// (kSurfaceLock) and at the block's release. No frame is copied to or from the pages.
//
// What it does not do yet, and answers kIOReturnUnsupported: pages blocks, the Shared pool and
// Private blocks, scanouts, batches, deferred and shared pipeline answers,
// shared textures, surface blocks that are copies (the three-input form), uncached blocks in
// place and dormant blocks. The driver negotiates ordering, shared events and optional refill.
//
// The kext's rules it follows are those of reims-vgpu's guest/kext/src (RgfxAccelerator*.cpp),
// and it builds that tree's plain headers.
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <unwind.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "reims_graphics_wire.h"
#include "reims_vgpu.h"

#include "RgfxContextSlots.hpp"
#include "RgfxFeatures.hpp"
#include "RgfxIdChunks.hpp"
#include "RgfxQueuePublish.hpp"
#include "RgfxRegionSpans.hpp"
#include "RgfxSharedEventPorts.hpp"
#include "RgfxSubmitGate.hpp"
#include "RgfxSurfaceRefill.hpp"
#include "RgfxUserClientABI.hpp"

#include "gpu_link.h"
#include "surface_pages.hpp"

#if defined(__OHOS__)
#include <hilog/log.h>
#include <malloc.h>
#include <native_window/external_window.h>
class DisplayOut;
#include "mac_video.h"
#include "mac_gpu_workers.h"
#include "mac_panel_recovery.h"
extern "C" void rvg_ohos_video(const uint64_t*, void (*)(uint8_t*, const uint8_t*), const uint8_t*) __attribute__((weak));
extern "C" void rvg_ohos_set_native_window(void*) __attribute__((weak));
extern "C" uint64_t rvg_ohos_presented() __attribute__((weak));
extern "C" uint64_t rvg_ohos_draw_progress() __attribute__((weak));
extern "C" uint64_t rvg_ohos_draw_ticket() __attribute__((weak));
extern "C" uint64_t rvg_ohos_wait_draw(uint64_t, uint64_t, uint32_t) __attribute__((weak));
extern "C" uint64_t rvg_ohos_wait_presented(uint64_t, uint32_t) __attribute__((weak));
extern "C" uint32_t rvg_ohos_compiling() __attribute__((weak));
extern "C" void rvg_ohos_session_idle(const RvgGraphicsDevice*) __attribute__((weak));
static const std::atomic<uint64_t>* panel_surface;
static uint64_t bound_surface;
static char ohos_adapter[RGFX_DEVICE_NAME_LEN + 1];
extern "C" __attribute__((visibility("default"))) const char* idroid_gpu_name() { return ohos_adapter; }
extern "C" __attribute__((visibility("default"))) uint32_t idroid_gpu_compiling() {
  return rvg_ohos_compiling ? rvg_ohos_compiling() : 0;
}
// Registered once before the GPU host creates any workers. Only fixed
// host format strings with numerical fields are eligible for export.
static void (*panel_event)(const char*);
extern "C" __attribute__((visibility("default"))) void idroid_panel_event(void (*sink)(const char*)) {
  panel_event = sink;
}
static std::atomic<uint64_t>* panel_presents;
static uint32_t panel_width, panel_height;
extern "C" __attribute__((visibility("default"))) void idroid_ohos_panel(
    const std::atomic<uint64_t>* surface, uint32_t w, uint32_t h, std::atomic<uint64_t>* presents) {
  panel_presents = presents;
  panel_surface = surface;
  panel_width = w;
  panel_height = h;
}
extern "C" void rvg_ohos_set_log(void (*write)(const uint8_t*, size_t));
extern "C" int rvg_ohos_dup_region(const RvgGraphicsDevice* device);
extern "C" uint64_t rvg_ohos_control_submit_offset();
#else
#include "display_out.hpp"
#endif

// SIGUSR2: every thread's frames (module + offset), for a call that never comes back from the
// library or the driver. Each thread writes its own, one at a time.
namespace threads {
const int kSignal = SIGRTMIN + 7;
std::atomic<int> g_pending{0};

struct Frames { uintptr_t pc[48]; int n; };
_Unwind_Reason_Code step(struct _Unwind_Context* c, void* arg) {
  auto* f = static_cast<Frames*>(arg);
  if (f->n >= 48) return _URC_END_OF_STACK;
  f->pc[f->n++] = _Unwind_GetIP(c);
  return _URC_NO_REASON;
}

void on_signal(int) {
  int saved = errno;
  Frames f{};
  _Unwind_Backtrace(step, &f);
  char line[8192];
  char name[32] = "?";
  int fd = open("/proc/thread-self/comm", O_RDONLY | O_CLOEXEC);
  if (fd >= 0) {
    ssize_t n = read(fd, name, sizeof name - 1);
    if (n > 0) name[n - 1] = 0;
    close(fd);
  }
  int at = snprintf(line, sizeof line, "gpu-host: thread %d (%s):\n", static_cast<int>(syscall(SYS_gettid)), name);
  for (int i = 2; i < f.n && at < static_cast<int>(sizeof line) - 200; ++i) {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(f.pc[i]), &info) && info.dli_fname) {
      const char* base = strrchr(info.dli_fname, '/');
      at += snprintf(line + at, sizeof line - at, "  %s+%#lx %s\n", base ? base + 1 : info.dli_fname,
                     static_cast<unsigned long>(f.pc[i] - reinterpret_cast<uintptr_t>(info.dli_fbase)),
                     info.dli_sname ? info.dli_sname : "");
    } else {
      at += snprintf(line + at, sizeof line - at, "  %#lx\n", static_cast<unsigned long>(f.pc[i]));
    }
  }
  (void)!write(2, line, at);
  g_pending.store(0);
  errno = saved;
}

void dump_all() {
  DIR* d = opendir("/proc/self/task");
  if (!d) return;
  int self = static_cast<int>(syscall(SYS_gettid));
  while (dirent* e = readdir(d)) {
    int tid = atoi(e->d_name);
    if (tid <= 0 || tid == self) continue;
    g_pending.store(1);
    if (syscall(SYS_tgkill, getpid(), tid, kSignal) != 0) continue;
    for (int i = 0; i < 500 && g_pending.load(); ++i) usleep(1000);
  }
  closedir(d);
}

void install() {
  struct sigaction sa {};
  sa.sa_handler = on_signal;
  sa.sa_flags = SA_RESTART;
  sigaction(kSignal, &sa, nullptr);
}
}  // namespace threads

namespace {

using namespace idroid;

constexpr int32_t kIOReturnSuccess = 0;
constexpr int32_t kIOReturnInternalError = static_cast<int32_t>(0xE00002BC);
constexpr int32_t kIOReturnNoMemory = static_cast<int32_t>(0xE00002BD);
constexpr int32_t kIOReturnNoResources = static_cast<int32_t>(0xE00002BE);
constexpr int32_t kIOReturnBadArgument = static_cast<int32_t>(0xE00002C2);
constexpr int32_t kIOReturnExclusiveAccess = static_cast<int32_t>(0xE00002C5);
constexpr int32_t kIOReturnUnsupported = static_cast<int32_t>(0xE00002C7);
constexpr int32_t kIOReturnNotOpen = static_cast<int32_t>(0xE00002CD);
constexpr int32_t kIOReturnTimeout = static_cast<int32_t>(0xE00002D6);
constexpr int32_t kIOReturnNotReady = static_cast<int32_t>(0xE00002D8);
constexpr int32_t kIOReturnAborted = static_cast<int32_t>(0xE00002EB);

// The guest's page: a block's granularity, as the arm64 kext's.
constexpr uint64_t kPage = 0x4000;
// The largest lifecycle message and answer (ReimsGraphics.hpp).
constexpr uint32_t kLifecycleMessageMax = RGFX_CONTROL_RING_DATA_SIZE / 2;
constexpr uint32_t kLifecycleReplyMax = 128;
constexpr uint32_t kContextNumberLimit = uint32_t{1} << (64 - RGFX_CONTEXT_OBJ_ID_SHIFT);
// The display's context's one block: its listen queue's two rings, each a half of it.
constexpr uint64_t kDisplayBlock = 0x10000;
// The surface RAM's place among the device's guest physical addresses (none is 0), and a
// surface block's parts (RgfxSurfaceBlocks.hpp): the span its holders map, the hold room, the
// runs, one run a surface here.
constexpr uint64_t kSurfaceRamBase = 0x100000000ull;
constexpr uint64_t kSurfaceSpan = kPage;
constexpr uint64_t kSurfaceRunsFrom = kSurfaceSpan + RGFX_SURFACE_HOLD_ROOM;
constexpr uint64_t kSurfaceTotal = kSurfaceRunsFrom + 0x1000;
constexpr uint64_t kSurfaceTaken = (kSurfaceTotal + kPage - 1) & ~(kPage - 1);
constexpr uint64_t kSurfaceClientsAt = 12, kSurfaceGenAt = 16;  // in the block's header
constexpr uint32_t kDisplayRing = 0x4000;
// The record ikernel reads a device from (kernel/gpu.cpp).
struct Record {
  uint32_t magic;
  uint32_t wire_version;
  uint64_t region_size;
  uint64_t features;
  uint64_t taken;
  uint32_t features_ext;
  uint32_t device_info_size;
  uint32_t video_caps_size;
  uint32_t surface_row_alignment;
};
constexpr uint32_t kRecordMagic = 0x56444749;

bool g_verbose = false;
bool g_trace = false;  // --trace: a line for each command buffer the GPU completed, with what it holds
bool g_trace_draws = false;  // --trace-draws: --trace, with each render pass's fragment functions
bool g_batch = true;  // --no-batch: the bundle's messages one a call, as before SubmitBatch

void say(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char line[512];
#if defined(__OHOS__)
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (panel_event && !strncmp(fmt, "OHOS panel ", 11) && !strstr(fmt, "%s")) {
    const auto event = std::string_view(fmt + 11);
    if (event.starts_with("fallback surface ") || event.starts_with("draw shown ") ||
        event.starts_with("readback ") || event.starts_with("recovered surface ") ||
        event.starts_with("direct ") || event.starts_with("writer ") || event.starts_with("nv12 samples=") ||
        event.starts_with("control waiting ") || event.starts_with("control finished ") ||
        event.starts_with("answer id=") || event.starts_with("request id=")) {
      panel_event(line);
    }
  }
  OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "IHarmony", "gpu-host: %{public}s", line);
#else
  va_list again;
  va_copy(again, ap);
  const int n = vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  if (n >= static_cast<int>(sizeof line)) {  // a long one (--trace's lines)
    std::string all(static_cast<size_t>(n) + 1, 0);
    vsnprintf(&all[0], all.size(), fmt, again);
    fprintf(stderr, "gpu-host: %s\n", all.c_str());
  } else {
    fprintf(stderr, "gpu-host: %s\n", line);
  }
  va_end(again);
#endif
}
#define VERBOSE(...) \
  do { \
    if (g_verbose) say(__VA_ARGS__); \
  } while (0)

// Adapted from tiann/iDroid bea7ecf and dfac508. This host has its own
// IOSurface storage and accepts only cached in-place blocks. CACHE_EVERY
// describes that policy to the guest bundle, not a new device operation.
constexpr bool cache_in_place(uint64_t offered, uint64_t ram) {
  return ram && (offered & RGFX_FEATURE_SURFACE_PAGES) && (offered & RGFX_FEATURE_SURFACE_CACHE);
}
constexpr uint64_t ordered_features(uint64_t offered, bool cached) {
  const uint64_t mask = RGFX_FEATURE_SHARED_EVENT_NAMES | RGFX_FEATURE_COMMIT_ORDER |
                        (cached ? RGFX_FEATURE_SURFACE_ORDER | RGFX_FEATURE_SURFACE_DEFERRED : 0);
  return offered & mask;
}
constexpr uint64_t bundle_features(uint64_t offered, uint64_t taken, bool cached) {
  // The host owns ATTACH. Do not ask the guest driver to implement it too.
  const uint64_t word = (offered & 7) | (taken & ~uint64_t{7 | RGFX_FEATURE_SURFACE_DEFERRED});
  return cached ? word | uint64_t{RGFX_FEATURE_SURFACE_CACHE_EVERY} : word;
}

uint64_t load64(volatile uint8_t* p) {
  return __atomic_load_n(reinterpret_cast<volatile uint64_t*>(p), __ATOMIC_SEQ_CST);
}
uint32_t load32(volatile uint8_t* p) {
  return __atomic_load_n(reinterpret_cast<volatile uint32_t*>(p), __ATOMIC_SEQ_CST);
}
void store64(volatile uint8_t* p, uint64_t v) {
  __atomic_store_n(reinterpret_cast<volatile uint64_t*>(p), v, __ATOMIC_SEQ_CST);
}
void store32(volatile uint8_t* p, uint32_t v) {
  __atomic_store_n(reinterpret_cast<volatile uint32_t*>(p), v, __ATOMIC_SEQ_CST);
}

constexpr uint64_t kProducer = offsetof(RgfxRingHeader, producer);
constexpr uint64_t kConsumer = offsetof(RgfxRingHeader, consumer);
constexpr uint64_t kConsumerIdle = offsetof(RgfxRingHeader, consumer_idle);
constexpr uint64_t kArmed = offsetof(RgfxRingHeader, armed);

template <typename T>
std::vector<uint8_t> bytes_of(const T& message) {
  const uint8_t* p = reinterpret_cast<const uint8_t*>(&message);
  return std::vector<uint8_t>(p, p + sizeof(T));
}

// Whether the peer of a connection that owes us nothing has gone: it sends nothing while its
// call is in flight, so anything to read is its end.
bool peer_gone(int fd) {
  pollfd p = {fd, POLLIN, 0};
  if (poll(&p, 1, 0) <= 0) return false;
  char c;
  ssize_t n = recv(fd, &c, 1, MSG_PEEK | MSG_DONTWAIT);
  return n == 0 || (n < 0 && errno != EAGAIN && errno != EINTR);
}

struct Queue {
  RgfxQueueCreate create;
  uint64_t last_producer = 0;  // the completion ring's producer at the last look
  uint64_t completed = 0;      // the last command buffer its completion ring says is complete
#if defined(__OHOS__) && !defined(NDEBUG)
  uint64_t watched = 0;        // one outstanding late writer, under lock_
#endif
  uint64_t posted_seen = 0;    // -v: the submission ring's producer at the last look (0: none yet)
};

// A surface's block in place: the region block that names its pages, and who holds it.
struct SurfaceBlock {
  uint32_t surface = 0;  // its IOSurfaceID
  uint64_t offset = 0;   // the block's, in the region
  uint64_t size = 0;     // the bytes its holders use
  uint64_t serial = 0;
  uint64_t ram_offset = 0, length = 0;  // its pages in the surface RAM
  std::map<uint64_t, int> holds;        // client -> its asks not yet let go
  bool making = true;                   // its SURFACE_PAGES is not answered yet
  bool deferred = false;                 // device cache exists, pages not attached
  uint32_t context = 0;
  bool failed_release = false;         // device never confirmed writeback
  bool releasing = false;               // its BLOCK_RELEASE is not answered yet
  uint64_t cpu_gen = 0;                 // its count of read-write CPU locks
  bool syncing = false;                 // a CPU lock of it is making its pages current
  bool written = false;                 // a command buffer wrote it since the pages were last made current
  std::vector<std::pair<uint64_t, uint64_t>> writes;  // (queue, seqno) of the buffers that write it, not retired
};

// A shared event's port, by its name: what the kext keeps of one (RgfxPortName), and the
// display's event made of it.
struct EventPort {
  bool exporting = false;
  bool exported = false;
  uint64_t display_obj = 0;  // the display's own event of the name, 0 while it has none
  uint64_t value = 0;        // the event's value as the display's listen queue told it
};

// A guest process's client: its context, its blocks and its queues.
struct Client {
  uint64_t id = 0;
  uint64_t key = 0;
  std::string name;  // its process, for the log
  int connections = 0;
  int calls = 0;  // in flight
  std::atomic<bool> closed{false};  // its close has begun: no call starts
  bool has_context = false;
  uint32_t context = 0;
  uint32_t first_unit = 0, units = 0;  // its run of the GPU's addresses (RgfxContextSlots.hpp)
  std::map<uint64_t, uint64_t> blocks;  // region offset -> bytes
  std::vector<Queue> queues;
  uint64_t creating_queue = 0;
  uint64_t wakes = 0;
  // A second's command buffers, for the log: how many completed, and the GPU's time for them.
  uint64_t gpu_buffers = 0, gpu_ns = 0, gpu_longest_ns = 0, gpu_first_ns = 0, gpu_last_ns = 0;
  uint64_t counted_completions = 0;
  std::map<uint64_t, std::pair<uint64_t, uint64_t>> calls_noted;  // op << 32 | selector -> count, microseconds
  std::map<uint32_t, uint64_t> submits_noted;  // -v: a Submit's message type -> count
  std::chrono::steady_clock::time_point calls_since;
  // And what was in the command buffers it posted meanwhile: encoders by kind, draws, bytes.
  uint64_t posted_buffers = 0, posted_bytes = 0, passes = 0, computes = 0, blits = 0, draws = 0, dispatches = 0;
};

class Host {
 public:
  bool start(DisplayOut* display, uint64_t surface_ram_bytes) {
    display_out_ = display;
    RvgMemoryRange ram_range = {};
    RvgMemoryMap ram_map = {&ram_range, 1};
    void* ram_mapping = MAP_FAILED;
    if (surface_ram_bytes) {
      // The surfaces' memory: a file ikernel's processes map their surfaces from, all of it
      // mapped here for the device, for as long as the process lives.
      ram_fd_ = static_cast<int>(syscall(SYS_memfd_create, "idroid-surfaces", MFD_CLOEXEC));
      if (ram_fd_ >= 0 && ftruncate(ram_fd_, static_cast<off_t>(surface_ram_bytes)) == 0)
        ram_mapping = mmap(nullptr, surface_ram_bytes, PROT_READ | PROT_WRITE,
                           MAP_SHARED | MAP_NORESERVE, ram_fd_, 0);
      if (ram_mapping == MAP_FAILED) {
        say("no surface RAM of %llu MiB (%s): surfaces are copied", (unsigned long long)(surface_ram_bytes >> 20),
            strerror(errno));
        if (ram_fd_ >= 0) close(ram_fd_);
        ram_fd_ = -1;
      } else {
        ram_base_ = static_cast<uint8_t*>(ram_mapping);
        ram_size_ = surface_ram_bytes;
        ram_range.physical_address = kSurfaceRamBase;
        ram_range.physical_length = surface_ram_bytes;
        ram_range.host_address = ram_mapping;
      }
    }
    RvgGraphicsCallbacks cb = {};
    cb.struct_size = sizeof cb;
    cb.ctx = this;
    cb.raise_interrupt = &Host::raise;
    RvgGraphicsDeviceConfig config = {};
    config.struct_size = sizeof config;
    config.callbacks = &cb;
    config.guest_arch = RVG_GUEST_ARCH_ARM64;
    // The display's window, the image reader's: the library draws what is presented into it.
#if defined(__OHOS__)
    RvgWindowConfig window = {};
    if (panel_surface && rvg_ohos_set_native_window && rvg_ohos_presented && rvg_ohos_wait_presented) {
      OHNativeWindow* output = nullptr;
      uint64_t id = panel_surface->load();
      int rc = OH_NativeWindow_CreateNativeWindowFromSurfaceId(id, &output);
      if (!rc && output) {
        rc = OH_NativeWindow_NativeWindowHandleOpt(output, SET_BUFFER_GEOMETRY,
                                                  int(panel_width), int(panel_height));
        if (!rc) {
          window.struct_size = sizeof window;
          window.mode_width = panel_width;
          window.mode_height = panel_height;
          rvg_ohos_set_native_window(output);
          config.window = &window;
          bound_surface = id;
        }
        OH_NativeWindow_DestroyNativeWindow(output);
      }
      say("OHOS panel %ux%u enabled %d result %d", panel_width, panel_height, bound_surface != 0, rc);
    }
#else
    RvgWindowConfig window = {};
    window.struct_size = sizeof window;
    if (display) {
      window.mode_width = static_cast<uint16_t>(display->width());
      window.mode_height = static_cast<uint16_t>(display->height());
      rvg_android_set_native_window(display->window());
      config.window = &window;
    }
#endif
    if (ram_size_) config.memory_map = &ram_map;
    RvgStatus status = rvg_graphics_device_create(&config, &device_);
    if (status != RVG_OK || !device_) {
      say("no graphics device (status %u)", status);
      if (ram_mapping != MAP_FAILED) {
        munmap(ram_mapping, ram_size_);
        close(ram_fd_);
        ram_fd_ = -1;
        ram_base_ = nullptr;
        ram_size_ = 0;
      }
      return false;
    }
    region_ = static_cast<volatile uint8_t*>(rvg_graphics_device_region(device_, &size_));
    // The framebuffer driver's start (ReimsGraphics::start): the device checked, reset, its
    // features taken, the control rings' counts taken as they stand, then the driver ready.
    if (read_reg(RGFX_REG_MAGIC) != RGFX_MAGIC || read_reg(RGFX_REG_VERSION) != RGFX_VERSION) {
      say("not the device, or not wire version %u", RGFX_VERSION);
      return false;
    }
    uint64_t size = (static_cast<uint64_t>(read_reg(RGFX_REG_REGION_SIZE_HI)) << 32) |
                    read_reg(RGFX_REG_REGION_SIZE_LO);
    if (!region_ || size != size_ || size_ <= RGFX_CONTEXT_ALLOCATIONS_OFFSET + RGFX_CURSOR_SPAN) {
      say("a region of %llu bytes, the register says %llu", (unsigned long long)size_,
          (unsigned long long)size);
      return false;
    }
    features_ = (static_cast<uint64_t>(read_reg(RGFX_REG_FEATURES_HI)) << 32) |
                read_reg(RGFX_REG_FEATURES_LO);
    features_ext_ = read_reg(RGFX_REG_FEATURES_EXT);
#if defined(__OHOS__)
    // Both sides of the in-process transport must use the same header.
    control_offset_ = rvg_ohos_control_submit_offset();
    if (!valid_control_offset(control_offset_, kPage, RGFX_RING_HEADER_SIZE,
                              RGFX_CONTROL_RING_DATA_SIZE, RGFX_CONTROL_COMPLETE_OFFSET)) {
      say("OHOS panel control invalid layout");
      return false;
    }
    say("OHOS panel control offset %llu", (unsigned long long)control_offset_);
#endif
    write_reg(RGFX_REG_STATUS, RGFX_STATUS_RESET);
    // The first import cannot order later repaints of an existing tile.
    surfaces_in_place_ = cache_in_place(features_, ram_size_);
    uint64_t wanted = ordered_features(features_, surfaces_in_place_);
#if defined(__OHOS__) && !defined(NDEBUG)
    if (ram_base_ && getenv("MINE_PANEL_REFILL")) wanted |= features_ & uint64_t{RGFX_FEATURE_SURFACE_REFILL};
#endif
    write_reg(RGFX_REG_DRIVER_FEATURES_LO, static_cast<uint32_t>(wanted));
    write_reg(RGFX_REG_DRIVER_FEATURES_HI, static_cast<uint32_t>(wanted >> 32));
    produced_ = load64(ring0_submit() + kProducer);
    consumed_ = load64(ring0_complete() + kConsumer);
    write_reg(RGFX_REG_STATUS, RGFX_STATUS_DRIVER_READY);
    if (read_reg(RGFX_REG_STATUS) != RGFX_STATUS_DRIVER_READY) {
      say("the device did not take DRIVER_READY");
      return false;
    }
    taken_ = (static_cast<uint64_t>(read_reg(RGFX_REG_DRIVER_FEATURES_HI)) << 32) |
             read_reg(RGFX_REG_DRIVER_FEATURES_LO);
    if (surfaces_in_place_ && ram_fd_ >= 0 && (taken_ & RGFX_FEATURE_SURFACE_DEFERRED)) {
      deferred_budget_ = (uint64_t(read_reg(RGFX_REG_DEFERRED_BUDGET_HI)) << 32) |
                         read_reg(RGFX_REG_DEFERRED_BUDGET_LO);
    }
    say("surface deferred budgetMiB=%llu", (unsigned long long)(deferred_budget_ >> 20));
    arm_control();
#if defined(__OHOS__)
    region_fd_ = rvg_ohos_dup_region(device_);
#else
    region_fd_ = find_region_file();
#endif
    if (region_fd_ < 0) {
      say("the region's file is not among this process's");
      return false;
    }
    const uint64_t end = (size_ - RGFX_CURSOR_SPAN) & ~(kPage - 1);
    free_[RGFX_CONTEXT_ALLOCATIONS_OFFSET] = end - RGFX_CONTEXT_ALLOCATIONS_OFFSET;
    service_ = std::thread([this] { service_loop(); });
    RgfxDeviceInfo info;
    memcpy(&info, const_cast<uint8_t*>(region_) + RGFX_DEVICE_INFO_OFFSET, sizeof info);
#if defined(__OHOS__)
    if (info.version == RGFX_DEVICE_INFO_VERSION && info.name_len <= sizeof info.name) {
      memcpy(ohos_adapter, info.name, info.name_len);
      ohos_adapter[info.name_len] = 0;
    }
#endif
    // A context's units hold twice the device's largest buffer.
    context_units_ = rgfxContextUnitsFor(
        info.version == RGFX_DEVICE_INFO_VERSION ? info.sizes[RGFX_DEVICE_INFO_MAX_BUFFER_LENGTH] : 0);
    say("wire %u, region %llu MiB, features 0x%llx ext 0x%x, taken 0x%llx, device info "
        "version %u",
        RGFX_VERSION, (unsigned long long)(size_ >> 20), (unsigned long long)features_,
        features_ext_, (unsigned long long)taken_, info.version);
    say("surface cache every=%u surface order=%u commit order=%u",
        unsigned(surfaces_in_place_), unsigned(bool(taken_ & RGFX_FEATURE_SURFACE_ORDER)),
        unsigned(bool(taken_ & RGFX_FEATURE_COMMIT_ORDER)));
    if (surfaces_in_place_ && info.version == RGFX_DEVICE_INFO_VERSION)
      surface_row_alignment_ = info.linear_row_alignment;
    say("surfaces: %s (surface RAM %llu MiB, image rows %u bytes, linear texture minimum %llu bytes)",
        surfaces_in_place_ ? "in place, cached" : "copied", (unsigned long long)(ram_size_ >> 20),
        surface_row_alignment_,
        (unsigned long long)(info.version == RGFX_DEVICE_INFO_VERSION ? info.min_linear_alignment_bgra8 : 0));
    return true;
  }

  // One connection, to its end.
  void serve(int fd) {
    Client* client = nullptr;
    // Keep input storage per worker. Only the n bytes just received are
    // valid. Every connection gets fresh client state and reply storage.
    constexpr size_t capacity = sizeof(gpulink::Request) + gpulink::kStructMax;
    static thread_local std::unique_ptr<uint8_t[]> packet;
    if (!packet) packet.reset(new (std::nothrow) uint8_t[capacity]);
    if (!packet) { say("no memory for GPU receive buffer"); close(fd); return; }
    std::vector<uint8_t> answer;
    for (;;) {
      ssize_t n;
      do n = recv(fd, packet.get(), capacity, MSG_TRUNC);
      while (n < 0 && errno == EINTR);
      if (n <= 0 || static_cast<size_t>(n)>capacity) break;
      gpulink::Request rq;
      if (static_cast<size_t>(n) < sizeof rq) break;
      memcpy(&rq, packet.get(), sizeof rq);
      if (rq.magic != gpulink::kMagic || rq.scalars_in > gpulink::kScalars ||
          rq.scalars_out > gpulink::kScalars ||
          sizeof rq + rq.struct_in_size != static_cast<size_t>(n))
        break;
      gpulink::Reply rp = {};
      std::vector<uint8_t> struct_out;
      int pass_fd = -1;
      switch (rq.op) {
        case gpulink::kHello: {
          Record r = {};
          r.magic = kRecordMagic;
          r.wire_version = RGFX_VERSION;
          r.region_size = size_;
          r.features = features_;
          r.taken = taken_;
          r.features_ext = features_ext_;
          r.surface_row_alignment = surface_row_alignment_;
          r.device_info_size = sizeof(RgfxDeviceInfo);
          r.video_caps_size = sizeof(RgfxVideoCaps);
          struct_out.resize(sizeof r + r.device_info_size + r.video_caps_size);
          memcpy(struct_out.data(), &r, sizeof r);
          memcpy(struct_out.data() + sizeof r, const_cast<uint8_t*>(region_) + RGFX_DEVICE_INFO_OFFSET,
                 r.device_info_size + r.video_caps_size);
          break;
        }
        case gpulink::kOpen:
          if (client) {
            rp.result = kIOReturnBadArgument;
            break;
          }
          client = new_client(fd);
          rp.client = client->id;
          rp.key = client->key;
          pass_fd = region_fd_;
          break;
        case gpulink::kAttach:
          if (client || !(client = attach(rq.client, rq.key))) rp.result = kIOReturnNotOpen;
          break;
        case gpulink::kEventPort: {
          std::lock_guard<std::mutex> hold(lock_);
          if (!(taken_ & RGFX_FEATURE_SHARED_EVENT_NAMES)) {
            rp.result = kIOReturnUnsupported;
            break;
          }
          rp.scalars_out = 1;
          rp.out[0] = ++event_names_;
          events_[rp.out[0]] = EventPort{};
          break;
        }
        case gpulink::kEventUnname:
          event_unname(rq.in[0]);
          break;
        case gpulink::kEventWait:
          rp.scalars_out = 1;
          rp.result = display_wait(fd, rq.in[0], rq.in[1], rq.in[2], &rp.out[0]);
          break;
        case gpulink::kEventSignal:
          rp.result = display_signal(rq.in[0], rq.in[1]);
          break;
        case gpulink::kPresent:
          rp.scalars_out = rq.scalars_out == 6 ? 6 : 1;
          rp.result = present(static_cast<uint32_t>(rq.in[0]), &rp.out[0],
                              rp.scalars_out == 6 ? &rp.out[1] : nullptr, rq.scalars_in == 13 ? rq.in : nullptr);
          break;
        case gpulink::kSurfaceRam:
          if (!surfaces_in_place_) {
            rp.result = kIOReturnUnsupported;
            break;
          }
          rp.scalars_out = 1;
          rp.out[0] = ram_size_;
          pass_fd = ram_fd_;
          break;
        case gpulink::kSurfaceLock:
          rp.result = surface_lock(fd, static_cast<uint32_t>(rq.in[0]), rq.in[1] != 0, rq.in[2] != 0);
          break;
        case gpulink::kSurfaceGone:
          rp.result = surface_gone(fd, static_cast<uint32_t>(rq.in[0]), rq.scalars_in >= 2 && rq.in[1]);
          break;
        case gpulink::kEventExport:
        case gpulink::kEventImport:
        case gpulink::kMethod:
          if (!client) {
            rp.result = kIOReturnNotOpen;
            break;
          }
          rp.scalars_out = rq.scalars_out;
          rp.result = call(*client, fd, rq, packet.get() + sizeof rq, rp, struct_out);
          if (rp.result != kIOReturnSuccess)
            VERBOSE("client %llu: op %u selector %#x -> %#x", (unsigned long long)client->id, rq.op,
                    rq.selector, rp.result);
          break;
        default:
          rp.result = kIOReturnUnsupported;
      }
      rp.struct_out_size = static_cast<uint32_t>(struct_out.size());
      answer.resize(sizeof rp + struct_out.size());
      memcpy(answer.data(), &rp, sizeof rp);
      if (!struct_out.empty()) memcpy(answer.data() + sizeof rp, struct_out.data(), struct_out.size());
      if (!send_packet(fd, answer, pass_fd)) break;
    }
    if (client) detach(client);
    close(fd);
  }

  // The last records of a ring, as "type/seqno" (an answer's command buffer after ':').
  std::string records(volatile uint8_t* ring, uint64_t data) {
    const uint64_t producer = load64(ring + kProducer);
    std::string all;
    // From the ring's start where it has not wrapped, which a boot's first frames have not.
    if (producer > data) return "wrapped";
    for (uint64_t at = 0; at + 8 <= producer;) {
      uint32_t words[2];
      memcpy(words, const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at), sizeof words);
      if (words[1] < 8 || words[1] % 8) break;
      uint64_t seqno = 0, object = 0;
      if (words[1] >= 16) memcpy(&seqno, const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at + 8), 8);
      if (words[1] >= 24) memcpy(&object, const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at + 16), 8);
      char one[64];
      snprintf(one, sizeof one, "%u/%llu:%llx(%u) ", words[0], (unsigned long long)seqno,
               (unsigned long long)(object & 0xffffffff), words[1]);
      all += one;
      // A command buffer's ops, as "op" or "op[first words of its body]" for the short ones.
      if (words[0] == RGFX_CMD_COMMAND_BUFFER && words[1] >= sizeof(RgfxCommandBuffer)) {
        all += "{";
        const uint8_t* ops = const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at) + sizeof(RgfxCommandBuffer);
        for (uint64_t o = 0; o + sizeof(RgfxOpHeader) <= words[1] - sizeof(RgfxCommandBuffer);) {
          RgfxOpHeader h;
          memcpy(&h, ops + o, sizeof h);
          if (h.len < sizeof h || h.len % 8) break;
          snprintf(one, sizeof one, "%u", static_cast<unsigned>(h.tag));
          all += one;
          if (h.len > sizeof h && h.len <= sizeof h + 32) {
            all += "[";
            for (uint64_t b = sizeof h; b + 8 <= h.len; b += 8) {
              uint64_t v;
              memcpy(&v, ops + o + b, 8);
              snprintf(one, sizeof one, "%llx ", (unsigned long long)v);
              all += one;
            }
            all += "]";
          }
          all += " ";
          o += h.len;
        }
        all += "} ";
      }
      at += words[1];
    }
    if (all.size() > 6000) all = "... " + all.substr(all.size() - 6000);
    return all;
  }

  // SIGUSR1: where every client's rings stand, for a guest that waits and is not answered.
  void dump() {
    {
      std::lock_guard<std::mutex> hold(lock_);
      say("display: context %u, queue %#llx, %zu event ports", display_context_,
          (unsigned long long)display_queue_, events_.size());
      for (const auto& [name, e] : events_)
        if (e.exported || e.display_obj)
          say("  event port %llu:%s display event %#llx value %llu", (unsigned long long)name,
              e.exported ? "" : " not exported,", (unsigned long long)e.display_obj,
              (unsigned long long)e.value);
    }
    std::lock_guard<std::mutex> hold(lock_);
    say("control ring: posted %llu taken by the host %llu (idle %u); answers %llu taken %llu (armed %u); raised %llu",
        (unsigned long long)load64(ring0_submit() + kProducer), (unsigned long long)load64(ring0_submit() + kConsumer),
        load32(ring0_submit() + kConsumerIdle), (unsigned long long)load64(ring0_complete() + kProducer),
        (unsigned long long)load64(ring0_complete() + kConsumer), load32(ring0_complete() + kArmed),
        (unsigned long long)raised_);
    for (const auto& [seqno, w] : waiters_)
      say("  control message %llu (type %u) waits for its answer (type %u)", (unsigned long long)seqno,
          w.sent_type, w.type);
    {
      std::lock_guard<std::mutex> presents(present_lock_);
      for (const auto& [seqno, surface] : presents_)
        say("  the present of surface %u (control message %llu) is not answered", surface,
            (unsigned long long)seqno);
    }
    {
      std::lock_guard<std::mutex> surfaces(surface_lock_);
      say("surfaces: %zu blocks in place; %llu made, %llu locks, %llu downloads", surfaces_.size(),
          (unsigned long long)surface_serials_, (unsigned long long)surface_locks_,
          (unsigned long long)surface_downloads_);
      for (const auto& [id, b] : surfaces_)
        say("  surface %u: block %#llx, %llu KiB at %#llx, %zu holders, generation %llu%s%s%s, %zu writes pending",
            id, (unsigned long long)b.offset, (unsigned long long)(b.length >> 10),
            (unsigned long long)b.ram_offset, b.holds.size(), (unsigned long long)b.cpu_gen,
            b.making ? ", making" : "", b.releasing ? ", releasing" : "", b.written ? ", written" : "",
            b.writes.size());
    }
    for (auto& [id, c] : clients_) {
      say("client %llu (%s): context %llu, %zu queues, %d calls in flight, wakes %llu%s", (unsigned long long)id,
          c->name.c_str(), (unsigned long long)c->context, c->queues.size(), c->calls,
          (unsigned long long)c->wakes, c->closed.load() ? ", closing" : "");
      for (Queue& q : c->queues) {
        volatile uint8_t* submit = region_ + q.create.submit_offset;
        volatile uint8_t* complete = region_ + q.create.complete_offset;
        say("  queue %#llx: posted %llu taken by the host %llu (idle %u); answers %llu taken %llu (armed %u), last look %llu",
            (unsigned long long)q.create.obj_id, (unsigned long long)load64(submit + kProducer),
            (unsigned long long)load64(submit + kConsumer), load32(submit + kConsumerIdle),
            (unsigned long long)load64(complete + kProducer), (unsigned long long)load64(complete + kConsumer),
            load32(complete + kArmed), (unsigned long long)q.last_producer);
        // In pieces: a line of the log holds less than a frame's ops.
        for (const char* which : {"posted", "answers"}) {
          const std::string all = which[0] == 'p' ? records(submit, q.create.submit_data_size)
                                                  : records(complete, q.create.complete_data_size);
          for (size_t at = 0; at < all.size(); at += 700)
            say("    %s: %s", which, all.substr(at, 700).c_str());
        }
      }
    }
  }

#if defined(__OHOS__)
  // Flush pipeline caches and reclaim host surface RAM, Vulkan caches and
  // allocator pages once every guest GPU client has detached after stop.
  void session_idle() {
    for (int i = 0; i < 24; ++i) {
      bool empty = false;
      {
        std::lock_guard<std::mutex> hold(lock_);
        empty = clients_.empty();
      }
      if (empty) break;
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    present_none("session idle");
    {
      std::lock_guard<std::mutex> hold(present_lock_);
      panel_has_video_ = false;
      if (rvg_ohos_video) rvg_ohos_video(nullptr, mac_video::rgba, nullptr);
    }
    if (rvg_ohos_session_idle && device_) rvg_ohos_session_idle(device_);
    bool trimmed_ram = false;
    uint64_t trimmed_region_mib = 0;
    {
      std::lock_guard<std::mutex> shold(surface_lock_);
      std::lock_guard<std::mutex> lhold(lock_);
      if (!clients_.empty() || !surfaces_.empty()) return;
      if (ram_base_ && ram_size_) {
        if (madvise(ram_base_, ram_size_, MADV_REMOVE) == 0) {
          trimmed_ram = true;
        } else if (ram_fd_ >= 0 &&
                   fallocate(ram_fd_, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, 0,
                             static_cast<off_t>(ram_size_)) == 0) {
          trimmed_ram = true;
        }
      }
      if (region_ && region_fd_ >= 0) {
        uint64_t punched = 0;
        for (const auto& [off, len] : free_) {
          if (off >= RGFX_CONTEXT_ALLOCATIONS_OFFSET && len >= kPage &&
              off <= size_ && len <= size_ - off) {
            if (madvise(const_cast<uint8_t*>(region_ + off), len, MADV_REMOVE) == 0 ||
                fallocate(region_fd_, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE,
                          static_cast<off_t>(off), static_cast<off_t>(len)) == 0) {
              punched += len;
            }
          }
        }
        trimmed_region_mib = punched >> 20;
      }
    }
    constexpr int kFlushTcache = -1002;
    constexpr int kPurge = -101;
    constexpr int kPurgeAll = -104;
    (void)mallopt(kFlushTcache, 0);
    (void)mallopt(kPurge, 0);
    (void)mallopt(kPurgeAll, 0);
    say("OHOS GPU session idle trimmed ram=%d region_mib=%llu",
        int(trimmed_ram), (unsigned long long)trimmed_region_mib);
  }
#endif

 private:
  struct Waiter {
    uint32_t type;
    std::vector<uint8_t> reply;
    bool done;
    uint32_t sent_type = 0;  // the message's, for the dump
  };

  // ---- the device --------------------------------------------------------------------------

  uint32_t read_reg(uint32_t offset) { return rvg_graphics_device_mmio_read(device_, offset); }
  void write_reg(uint32_t offset, uint32_t value) {
    rvg_graphics_device_mmio_write_taking(device_, offset, value);
  }
  static constexpr bool valid_control_offset(uint64_t offset, uint64_t page, uint64_t header,
                                             uint64_t data, uint64_t end) {
    return page && offset == page && offset <= end && header <= end - offset &&
           data && data <= end - offset - header;
  }
  volatile uint8_t* ring0_submit() const { return region_ + control_offset_; }
  volatile uint8_t* ring0_complete() const { return region_ + RGFX_CONTROL_COMPLETE_OFFSET; }
  static constexpr bool control_notify(uint64_t sent, uint64_t taken, uint32_t idle, uint64_t capacity) {
    // A nonsensical sleep hint cannot suppress a wake. Only the cursors
    // determine whether the ring has any work to take.
    return (idle == RGFX_CONSUMER_ASLEEP || idle > RGFX_CONSUMER_WALKING) &&
           sent != taken && sent - taken <= capacity;
  }

  // post_lock_ held. A bell has no payload and does not republish bytes.
  void notify_control() {
#if defined(__OHOS__)
    // The original header's locations are no longer protocol data. Only
    // sample the two affected fields and never log the contents.
    if (!control_guard_changed_ && !(seqno_ & 63) &&
        (load64(region_ + kConsumer) || load32(region_ + kConsumerIdle))) {
      control_guard_changed_ = true;
      say("OHOS panel control reserved page changed seq %llu", (unsigned long long)seqno_);
    }
#endif
    const auto idle = load32(ring0_submit() + kConsumerIdle);
    if (idle <= RGFX_CONSUMER_WALKING && !control_anomaly_) {
      if (idle == RGFX_CONSUMER_ASLEEP) write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
      return;
    }
    const auto taken = load64(ring0_submit() + kConsumer);
    const bool ring = control_notify(produced_, taken, idle, RGFX_CONTROL_RING_DATA_SIZE);
    if (ring) write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
    if (idle > RGFX_CONSUMER_WALKING) {
      if (!control_anomaly_) {
        control_anomaly_ = true;
        control_at_ = taken;
        say("OHOS panel control abnormal seq %llu submit %llu/%llu idle %u bell %d",
            (unsigned long long)seqno_, (unsigned long long)produced_, (unsigned long long)taken, idle, ring);
      }
    } else if (taken != control_at_) {
      control_anomaly_ = false;
      say("OHOS panel control advanced seq %llu submit %llu/%llu idle %u from %llu",
          (unsigned long long)seqno_, (unsigned long long)produced_, (unsigned long long)taken,
          idle, (unsigned long long)control_at_);
    }
  }

  void arm_control() {
    store32(ring0_complete() + kArmed, 1);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
  }

  // The region's file: the library maps a memfd of its own and hands out the mapping alone,
  // so it is found among this process's files by the mapping's inode.
  int find_region_file() {
    FILE* maps = fopen("/proc/self/maps", "r");
    if (!maps) return -1;
    unsigned long long inode = 0;
    char line[512];
    while (fgets(line, sizeof line, maps)) {
      unsigned long long lo, hi, off, ino;
      unsigned maj, min;
      char perms[8];
      if (sscanf(line, "%llx-%llx %7s %llx %x:%x %llu", &lo, &hi, perms, &off, &maj, &min, &ino) == 7 &&
          lo == reinterpret_cast<uintptr_t>(region_) && off == 0) {
        inode = ino;
        break;
      }
    }
    fclose(maps);
    if (!inode) return -1;
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) return -1;
    int found = -1;
    while (dirent* e = readdir(dir)) {
      int fd = atoi(e->d_name);
      struct stat st;
      if (e->d_name[0] == '.' || fd == dirfd(dir) || fstat(fd, &st) != 0) continue;
      if (S_ISREG(st.st_mode) && st.st_ino == inode && static_cast<uint64_t>(st.st_size) >= size_) {
        // The same file, not one with its inode number on another filesystem: its first
        // bytes are the control ring's header as the region shows it after a store.
        found = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        break;
      }
    }
    closedir(dir);
    if (found < 0) return -1;
    void* probe = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, found, RGFX_CONTROL_COMPLETE_OFFSET);
    if (probe == MAP_FAILED) {
      close(found);
      return -1;
    }
    const uint32_t before = load32(ring0_complete() + kArmed);
    store32(ring0_complete() + kArmed, before ^ 1);
    const bool same = load32(static_cast<uint8_t*>(probe) + kArmed) == (before ^ 1);
    store32(ring0_complete() + kArmed, before);
    munmap(probe, 4096);
    if (!same) {
      close(found);
      return -1;
    }
    return found;
  }

  static void raise(void* ctx, uint32_t vector) {
    Host* h = static_cast<Host*>(ctx);
    if (vector != RGFX_CONTROL_VECTOR) return;
    // Its own lock, held around no call into the device: the library raises inside a
    // register write too.
    std::lock_guard<std::mutex> hold(h->irq_lock_);
    h->raised_++;
    h->irq_changed_.notify_all();
  }

  // The framebuffer driver's interrupt service: the control ring's answers taken and handed to
  // their waiters, the ring armed and looked at again; then the accelerator's look at the
  // queues' rings (RgfxAccelerator::queueInterrupt), which wakes a process's completion thread
  // for a ring whose producer moved and that holds records the process has not taken.
  void service_loop() {
#if defined(__OHOS__)
    const char* qos_env = getenv("MINE_PANEL_QUEUE_QOS");
    if (!qos_env || strcmp(qos_env, "0") != 0) {
      if (void* qos = dlopen("libqos.so", RTLD_LAZY | RTLD_LOCAL)) {
        using SetQos = int (*)(int);
        if (auto set_qos = reinterpret_cast<SetQos>(dlsym(qos, "OH_QoS_SetThreadQoS"))) {
          const int rc = set_qos(5);  // QOS_USER_INTERACTIVE
          say("OHOS gpu-host service QoS set=%d", rc);
        }
      }
    } else {
      say("OHOS gpu-host service QoS disabled by MINE_PANEL_QUEUE_QOS=0");
    }
#endif
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    uint64_t serviced = 0;
    for (;;) {
      {
        std::unique_lock<std::mutex> hold(irq_lock_);
        irq_changed_.wait(hold, [&] { return raised_ != serviced; });
        serviced = raised_;
      }
      for (;;) {
        uint64_t produced = load64(ring0_complete() + kProducer);
        while (consumed_ != produced) {
          volatile uint8_t* rec = ring0_complete() + RGFX_RING_HEADER_SIZE + consumed_ % data;
          RgfxMsgHeader h = {};
          memcpy(&h, const_cast<uint8_t*>(rec), sizeof(uint32_t) * 2);
          if (h.size < 8 || h.size % 8 || h.size > data - consumed_ % data) {
            say("a broken record on the control completion ring (type %u, size %u)", h.type, h.size);
            abort();
          }
          std::vector<uint8_t> bytes(h.size);
          memcpy(bytes.data(), const_cast<uint8_t*>(rec), h.size);
          consumed_ += h.size;
          store64(ring0_complete() + kConsumer, consumed_);
          if (h.type == RGFX_MSG_PAD || h.size < sizeof h) continue;
          memcpy(&h, bytes.data(), sizeof h);
          if (h.type == RGFX_EVT_COMPLETE && present_answered(h.seqno, bytes)) continue;
          std::lock_guard<std::mutex> hold(lock_);
          auto it = waiters_.find(h.seqno);
          if (it != waiters_.end() && it->second.type == h.type) {
            it->second.reply = std::move(bytes);
            it->second.done = true;
            changed_.notify_all();
          }
        }
        arm_control();
        if (load64(ring0_complete() + kProducer) == consumed_) break;
      }
      take_display_ring();
      std::lock_guard<std::mutex> hold(lock_);
      bool woke = false;
      for (auto& [id, c] : clients_) {
        for (Queue& q : c->queues) {
          volatile uint8_t* complete = region_ + q.create.complete_offset;
          uint64_t producer = load64(complete + kProducer);
          if (g_verbose) note_posted(*c, q);
          if (producer == q.last_producer) continue;
          woke |= note_completed(*c, q, complete, producer);
          q.last_producer = producer;
          if (producer != load64(complete + kConsumer)) {
            c->wakes++;
            woke = true;
          }
        }
      }
      if (woke) changed_.notify_all();
    }
  }

  // The display's listen queue's completion ring (the service thread's): each value another
  // holder gave one of the display's events, taken as the control ring's answers are.
  void take_display_ring() {
    const uint64_t at = display_complete_.load();
    if (!at) return;
    volatile uint8_t* ring = region_ + at;
    for (;;) {
      const uint64_t produced = load64(ring + kProducer);
      while (display_consumed_ != produced) {
        volatile uint8_t* rec = ring + RGFX_RING_HEADER_SIZE + display_consumed_ % kDisplayRing;
        uint32_t words[2];
        memcpy(words, const_cast<uint8_t*>(rec), sizeof words);
        if (words[1] < 8 || words[1] % 8 || words[1] > kDisplayRing - display_consumed_ % kDisplayRing) {
          say("a broken record on the display's ring (type %u, size %u)", words[0], words[1]);
          display_complete_.store(0);
          return;
        }
        RgfxEventSignalled s = {};
        if (words[0] == RGFX_EVT_EVENT_SIGNALLED && words[1] >= sizeof s)
          memcpy(&s, const_cast<uint8_t*>(rec), sizeof s);
        display_consumed_ += words[1];
        store64(ring + kConsumer, display_consumed_);
        if (!s.obj_id) continue;
        std::lock_guard<std::mutex> hold(lock_);
        for (auto& [name, e] : events_)
          if (e.display_obj == s.obj_id && e.value < s.value) e.value = s.value;
        changed_.notify_all();
      }
      store32(ring + kArmed, 1);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      if (load64(ring + kProducer) == display_consumed_) break;
    }
  }

  // Posts `message` (its header's type set) on the control ring as the kext's postLifecycle
  // does, stamping its size and seqno, and waits for its answer of `reply_type` where that is
  // not 0: until it comes, or `gone` says the asker has (kIOReturnAborted; the message is
  // posted all the same).
  template <typename Gone>
  int32_t post(std::vector<uint8_t> message, uint32_t reply_type, std::vector<uint8_t>* reply,
               uint64_t* out_seqno, Gone gone, bool presenting = false) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    uint64_t seqno;
    RgfxMsgHeader h = {};
    {
      std::lock_guard<std::mutex> posting(post_lock_);
      memcpy(&h, message.data(), sizeof h);
      h.size = static_cast<uint32_t>(message.size());
      h.seqno = seqno = ++seqno_;
      memcpy(message.data(), &h, sizeof h);
      const uint64_t left = data - produced_ % data;
      const uint64_t pad = left < message.size() ? left : 0;
      // Room for it: the host takes the ring as it is rung.
      for (int spins = 0; data - (produced_ - load64(ring0_submit() + kConsumer)) < pad + message.size();
           spins++) {
        notify_control();
        std::this_thread::sleep_for(std::chrono::microseconds(spins < 100 ? 50 : 1000));
      }
      if (pad) {
        uint32_t words[2] = {RGFX_MSG_PAD, static_cast<uint32_t>(pad)};
        memcpy(const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data), words,
               sizeof words);
        produced_ += pad;
      }
      memcpy(const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data),
             message.data(), message.size());
      produced_ += message.size();
      if (reply_type != 0) {
        std::lock_guard<std::mutex> hold(lock_);
        waiters_[seqno] = Waiter{reply_type, {}, false, h.type};
      }
#if defined(__OHOS__)
      // Mark before the device can see the record. A fast reply will
      // wait for post_present to insert the exact ID under present_lock_.
      if (presenting) present_candidates_.fetch_or(present_bit(seqno), std::memory_order_release);
#else
      (void)presenting;
#endif
      store64(ring0_submit() + kProducer, produced_);
      __atomic_thread_fence(__ATOMIC_SEQ_CST);
      notify_control();
    }
    if (out_seqno) *out_seqno = seqno;
    if (reply_type == 0) return kIOReturnSuccess;
    std::unique_lock<std::mutex> hold(lock_);
    int32_t r = kIOReturnSuccess;
#if defined(__OHOS__)
    auto check_at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    unsigned misses = 0;
#endif
    while (!waiters_[seqno].done) {
      changed_.wait_for(hold, std::chrono::milliseconds(200));
      if (waiters_[seqno].done) break;
      hold.unlock();  // (the caller's question may post)
      const bool is_gone = gone();
#if defined(__OHOS__)
      // A lifecycle reply can be the last work before the next display
      // submission. Recheck both rings here even if nobody is presenting.
      if (!is_gone && std::chrono::steady_clock::now() >= check_at) {
        panel_progress(seqno, true, h.type, ++misses);
        check_at = std::chrono::steady_clock::now() + std::chrono::seconds(1);
      }
#endif
      hold.lock();
      if (is_gone && !waiters_[seqno].done) {
        r = kIOReturnAborted;
        break;
      }
    }
#if defined(__OHOS__) && !defined(NDEBUG)
    if (misses) say("OHOS panel control finished id=%llu type=%u checks=%u result=%d",
                    (unsigned long long)seqno, h.type, misses, r);
#endif
    if (r == kIOReturnSuccess && reply) *reply = std::move(waiters_[seqno].reply);
    waiters_.erase(seqno);
    return r;
  }
  int32_t post(std::vector<uint8_t> message, uint32_t reply_type = 0, std::vector<uint8_t>* reply = nullptr) {
    return post(std::move(message), reply_type, reply, nullptr, [] { return false; });
  }

  // Posts `count` whole messages lying back to back at `messages`, each header's type and size
  // set, which no one waits for, on the control ring in their order under one hold of it, and
  // rings its doorbell once after them (the kext's postRun).
  void post_run(const uint8_t* messages, uint32_t count) {
    const uint64_t data = RGFX_CONTROL_RING_DATA_SIZE;
    std::lock_guard<std::mutex> posting(post_lock_);
    for (uint32_t i = 0; i < count; i++) {
      RgfxMsgHeader h = {};
      memcpy(&h, messages, sizeof h);
      h.seqno = ++seqno_;
      const uint64_t left = data - produced_ % data;
      const uint64_t pad = left < h.size ? left : 0;
      // Room for it: the host takes what is published so far as the ring is rung.
      for (int spins = 0; data - (produced_ - load64(ring0_submit() + kConsumer)) < pad + h.size; spins++) {
        store64(ring0_submit() + kProducer, produced_);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        notify_control();
        std::this_thread::sleep_for(std::chrono::microseconds(spins < 100 ? 50 : 1000));
      }
      if (pad) {
        uint32_t words[2] = {RGFX_MSG_PAD, static_cast<uint32_t>(pad)};
        memcpy(const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data), words,
               sizeof words);
        produced_ += pad;
      }
      uint8_t* at = const_cast<uint8_t*>(ring0_submit() + RGFX_RING_HEADER_SIZE + produced_ % data);
      memcpy(at, messages, h.size);
      memcpy(at, &h, sizeof h);
      produced_ += h.size;
      messages += h.size;
    }
    store64(ring0_submit() + kProducer, produced_);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    notify_control();
  }

  static uint32_t status_of(const std::vector<uint8_t>& reply) {
    RgfxComplete complete = {};
    if (reply.size() < sizeof complete) return RGFX_STATUS_INVALID_ARGUMENT;
    memcpy(&complete, reply.data(), sizeof complete);
    return complete.status;
  }

  // ---- clients -----------------------------------------------------------------------------

  // Who is at the other end of `fd`, for the log: its pid and its program's name.
  static std::string peer_name(int fd) {
    ucred cred = {};
    socklen_t len = sizeof cred;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) != 0) return "?";
    char path[64], name[64] = "?";
    snprintf(path, sizeof path, "/proc/%d/comm", cred.pid);
    if (FILE* f = fopen(path, "r")) {
      if (fgets(name, sizeof name, f)) name[strcspn(name, "\n")] = 0;
      fclose(f);
    }
    return std::to_string(cred.pid) + " " + name;
  }

  Client* new_client(int peer) {
    auto c = std::make_unique<Client>();
    c->name = peer_name(peer);
    uint64_t key = 0;
    int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
    if (fd >= 0) {
      if (read(fd, &key, sizeof key) != static_cast<ssize_t>(sizeof key)) key = 0;
      close(fd);
    }
    std::lock_guard<std::mutex> hold(lock_);
    c->id = ++client_ids_;
    c->key = key ^ (c->id * 0x9e3779b97f4a7c15ull);
    c->connections = 1;
    Client* raw = c.get();
    clients_[c->id] = std::move(c);
    VERBOSE("client %llu opened (%s)", (unsigned long long)raw->id, raw->name.c_str());
    return raw;
  }

  Client* attach(uint64_t id, uint64_t key) {
    std::lock_guard<std::mutex> hold(lock_);
    auto it = clients_.find(id);
    if (it == clients_.end() || it->second->key != key || it->second->closed) return nullptr;
    it->second->connections++;
    return it->second.get();
  }

  // A connection of the client's ended: the client's close, at the first that does, and its
  // end at the last.
  void detach(Client* c) {
    bool closer = false;
    {
      std::unique_lock<std::mutex> hold(lock_);
      if (!c->closed) {
        c->closed = true;
        closer = true;
        changed_.notify_all();
        // Its calls in flight leave first: each sees the close at its next look.
        changed_.wait(hold, [&] { return c->calls == 0; });
      }
    }
    if (closer) close_context(*c);
    std::lock_guard<std::mutex> hold(lock_);
    if (--c->connections == 0) {
      VERBOSE("client %llu gone (%s)", (unsigned long long)c->id, c->name.c_str());
      clients_.erase(c->id);
    }
  }

  // The context's close, as the kext's at a process's end: its queues no longer watched and
  // destroyed, its CONTEXT_CLOSE answered, then its id chunks and blocks free again.
  void close_context(Client& c) {
    std::vector<Queue> queues;
    std::map<uint64_t, uint64_t> blocks;
    bool had;
    {
      std::lock_guard<std::mutex> hold(lock_);
      queues.swap(c.queues);
      had = c.has_context;
    }
    if (!had) return;
    for (const Queue& q : queues) {
      RgfxObjectDestroy destroy = {};
      destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
      destroy.obj_id = q.create.obj_id;
      post(bytes_of(destroy));
    }
    RgfxContextClose close = {};
    close.header.type = RGFX_CMD_CONTEXT_CLOSE;
    close.context = c.context;
    std::vector<uint8_t> reply;
    post(bytes_of(close), RGFX_EVT_COMPLETE, &reply);
    const uint32_t status = status_of(reply);
    if (status != RGFX_STATUS_OK)
      say("context %u: its close was answered %u", c.context, status);
    // CONTEXT_CLOSE drops live objects and drains committed commands.
    // Until then a final BLOCK_RELEASE may be refused (span_in_use).
    // Keep the slot reserved until all independent block replies arrive.
    SurfaceDrain drain{status == RGFX_STATUS_OK};
    surface_let_go_all(c, drain);
    std::lock_guard<std::mutex> hold(lock_);
    rgfxIdChunksHand(id_owners_, RGFX_RESOURCE_ID_SMALL_CHUNKS, &c, nullptr);
    blocks.swap(c.blocks);
    for (const auto& [offset, bytes] : blocks) give_block(offset, bytes);
    rgfxContextSlotsGive(slots_, c.first_unit, c.units);
    c.has_context = false;
#if defined(__OHOS__) && !defined(NDEBUG)
    uint64_t bytes = 0;
    for (const auto& block : blocks) bytes += block.second;
    say("OHOS GPU close peer=%s context=%u queues=%zu blocks=%zu returnedKiB=%llu status=%u",
        c.name.c_str(), c.context, queues.size(), blocks.size(), (unsigned long long)(bytes >> 10), status);
    if (drain.freed || drain.failed || drain.shared)
      say("OHOS surface close peer=%s context=%u freed=%u shared=%u failed=%u spansKiB=%llu",
          c.name.c_str(), c.context, drain.freed, drain.shared, drain.failed,
          (unsigned long long)(drain.spans >> 10));
#endif
    VERBOSE("context %u closed (%zu queues, %zu blocks)", c.context, queues.size(), blocks.size());
  }

  // ---- blocks (lock_ held) -----------------------------------------------------------------

  bool take_block(uint64_t bytes, uint64_t align, uint64_t* offset) {
    for (auto it = free_.begin(); it != free_.end(); ++it) {
      const uint64_t at = (it->first + align - 1) & ~(align - 1);
      if (at < it->first || at - it->first > it->second || it->second - (at - it->first) < bytes) continue;
      const uint64_t lo = it->first, len = it->second;
      free_.erase(it);
      if (at > lo) free_[lo] = at - lo;
      if (lo + len > at + bytes) free_[at + bytes] = lo + len - (at + bytes);
      *offset = at;
      return true;
    }
    return false;
  }

  // A block free again, reading zero from here: its pages given back to the system, or
  // cleared where the kernel refuses that.
  void give_block(uint64_t offset, uint64_t bytes) {
    uint8_t* at = const_cast<uint8_t*>(region_) + offset;
    if (madvise(at, bytes, MADV_REMOVE) != 0) memset(at, 0, bytes);
    auto next = free_.lower_bound(offset);
    if (next != free_.end() && next->first == offset + bytes) {
      bytes += next->second;
      next = free_.erase(next);
    }
    if (next != free_.begin()) {
      auto prev = std::prev(next);
      if (prev->first + prev->second == offset) {
        prev->second += bytes;
        return;
      }
    }
    free_[offset] = bytes;
  }

  // Whether [offset, offset + length) lies in one of the client's blocks.
  static bool in_blocks(const Client& c, uint64_t offset, uint64_t length) {
    auto it = c.blocks.upper_bound(offset);
    if (it == c.blocks.begin()) return false;
    --it;
    return offset - it->first <= it->second && length <= it->second - (offset - it->first);
  }

  // ---- a client's calls ----------------------------------------------------------------------

  // Stops watching the client's queue `obj_id` and posts its destroy, where it is one of its
  // queues (the kext's destroyQueueIfTracked).
  bool destroy_queue_if_tracked(Client& c, uint64_t obj_id) {
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = std::find_if(c.queues.begin(), c.queues.end(),
                             [&](const Queue& q) { return q.create.obj_id == obj_id; });
      if (it == c.queues.end()) return false;
      c.queues.erase(it);
    }
    RgfxObjectDestroy destroy = {};
    destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
    destroy.obj_id = obj_id;
    post(bytes_of(destroy));
    return true;
  }

  int32_t call(Client& c, int fd, const gpulink::Request& rq, const uint8_t* struct_in,
               gpulink::Reply& rp, std::vector<uint8_t>& struct_out) {
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (c.closed) return kIOReturnNotOpen;
      c.calls++;
    }
    const auto began = std::chrono::steady_clock::now();
    int32_t r = dispatch(c, fd, rq, struct_in, rp, struct_out);
    const uint64_t took =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - began).count();
    std::lock_guard<std::mutex> hold(lock_);
    c.calls--;
    changed_.notify_all();
    if (g_verbose) note_call(c, rq.op, rq.selector, took);
    return r;
  }

  // -v: once a second while a client calls, its calls by operation and selector: how many, and
  // how long they took here in all (lock_ held).
  void note_call(Client& c, uint32_t op, uint32_t selector, uint64_t micros) {
    const auto now = std::chrono::steady_clock::now();
    if (c.calls_noted.empty()) c.calls_since = now;
    auto& one = c.calls_noted[(uint64_t{op} << 32) | selector];
    one.first++;
    one.second += micros;
    if (now - c.calls_since < std::chrono::seconds(1)) return;
    std::string all;
    uint64_t count = 0, sum = 0;
    for (const auto& [key, v] : c.calls_noted) {
      char text[80];
      snprintf(text, sizeof text, " %u/%#x:%llux%.1fms", static_cast<unsigned>(key >> 32),
               static_cast<unsigned>(key & 0xffffffff), (unsigned long long)v.first, v.second / 1e3);
      all += text;
      count += v.first, sum += v.second;
    }
    if (!c.submits_noted.empty()) all += "; submits by type";
    for (const auto& [type, n] : c.submits_noted) all += " " + std::to_string(type) + ":" + std::to_string(n);
    c.submits_noted.clear();
    say("calls: %s: %llu in %.2f s, %.1f ms here;%s", c.name.c_str(), (unsigned long long)count,
        std::chrono::duration<double>(now - c.calls_since).count(), sum / 1e3, all.c_str());
    c.calls_noted.clear();
  }

  int32_t dispatch(Client& c, int fd, const gpulink::Request& rq, const uint8_t* struct_in,
                   gpulink::Reply& rp, std::vector<uint8_t>& struct_out) {
    const uint64_t* in = rq.in;
    uint64_t* out = rp.out;
    const uint32_t n_in = rq.scalars_in, n_out = rq.scalars_out;
    // A cached image copy can use the copy stride, even when its row
    // cannot back a linear texture directly. Keep linear limits intact.
    const uint64_t word = bundle_features(features_, taken_, surfaces_in_place_);
    auto gone = [&] {
      if (peer_gone(fd)) return true;
      return c.closed.load();
    };
    if (rq.op != gpulink::kMethod) return event_call(c, rq, rp, gone);
    switch (rq.selector) {
      case kRgfxAccelMethodFeatures:
        if (n_in != 0 || n_out != 3) return kIOReturnBadArgument;
        out[0] = word;
        out[1] = kRgfxKextFeatureZeroedBlocks | kRgfxKextFeatureContextSpan | batch_features_ |
                 (taken_ & RGFX_FEATURE_SURFACE_REFILL ? uint64_t{kRgfxKextFeatureSurfaceSeeds} : 0) |
                 (taken_ & RGFX_FEATURE_SHARED_EVENT_NAMES ? uint64_t{kRgfxKextFeatureSharedEvents} : 0);
        out[2] = kRgfxSelectorMap;
        return kIOReturnSuccess;
      case kRgfxAccelMethodDeviceInfo: {
        const uint64_t all = sizeof(RgfxDeviceInfo) + sizeof(RgfxVideoCaps);
        if (n_in != 0 || rq.struct_in_size != 0 ||
            (rq.struct_out_max != sizeof(RgfxDeviceInfo) && rq.struct_out_max != all))
          return kIOReturnBadArgument;
        const uint8_t* info = const_cast<uint8_t*>(region_) + RGFX_DEVICE_INFO_OFFSET;
        struct_out.assign(info, info + rq.struct_out_max);
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodOpenContext: {
        // Five outputs, or a sixth of the span. A bundle that asks for five picks through
        // RGFX_CONTEXT_VA_SPAN, so its context holds that span. The doorbell page is a
        // feature this kext's word lacks.
        const bool span_asked = n_out == 6;
        if (n_in != 0 || (n_out != 5 && !span_asked)) return kIOReturnBadArgument;
        std::lock_guard<std::mutex> hold(lock_);
        if (!c.has_context) {
          const uint32_t want = span_asked ? context_units_ : kRgfxContextOldSpanUnits;
          uint32_t first = 0;
          if (!rgfxContextSlotsTake(slots_, want, true, &first)) {
            say("every context slot is held (%u of %u units free, %u asked)", slots_.freeUnits,
                kRgfxContextUnits, want);
            return kIOReturnNoResources;
          }
          c.first_unit = first;
          c.units = want;
          c.context = next_context_;
          next_context_ = next_context_ + 1 < kContextNumberLimit ? next_context_ + 1 : 1;
          c.has_context = true;
          VERBOSE("client %llu: context %u at unit %u (%u units)", (unsigned long long)c.id, c.context,
                  first, want);
        }
        const uint64_t span = static_cast<uint64_t>(c.units) * RGFX_CONTEXT_VA_UNIT;
        if (!span_asked && span < RGFX_CONTEXT_VA_SPAN) return kIOReturnBadArgument;
        out[0] = c.context;
        out[1] = static_cast<uint64_t>(c.context) << RGFX_CONTEXT_OBJ_ID_SHIFT;
        out[2] = rgfxContextBase(c.first_unit);
        out[3] = 0;  // the window's base: ikernel's, in the process
        out[4] = size_;
        if (span_asked) out[5] = span;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodResourceIds: {
        if (n_out != 1 && n_out != 2) return kIOReturnBadArgument;
        RgfxIdGrant g;
        {
          std::lock_guard<std::mutex> hold(lock_);
          if (!c.has_context) return kIOReturnBadArgument;
          g = rgfxIdChunkGrant(id_owners_, word, &c);
        }
        if (g.first < 0) {
          say("context %u: every resource-id chunk is held", c.context);
          return kIOReturnNoResources;
        }
        // The device learns of the chunk before the process does.
        RgfxResourceIdChunk grant = {};
        grant.header.type = g.type;
        grant.context = c.context;
        grant.chunk = g.chunk;
        post(bytes_of(grant));
        out[0] = g.firstId;
        if (n_out == 2) out[1] = static_cast<uint64_t>(g.units) * RGFX_RESOURCE_ID_SMALL_CHUNK;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodAlloc: {
        if (n_in != 2 || n_out != 1) return kIOReturnBadArgument;
        const uint64_t size = in[0], align = std::max<uint64_t>(in[1], kPage);
        if (size == 0 || size > size_ || (align & (align - 1)) != 0 || align > size_)
          return kIOReturnBadArgument;
        const uint64_t bytes = (size + kPage - 1) & ~(kPage - 1);
        uint64_t offset = 0;
        {
          std::lock_guard<std::mutex> hold(lock_);
          if (!c.has_context) return kIOReturnBadArgument;
          if (!take_block(bytes, align, &offset)) {
            say("context %u: no room for a block of %llu bytes", c.context, (unsigned long long)bytes);
            return kIOReturnNoMemory;
          }
          c.blocks[offset] = bytes;
        }
        // Its grant is on the control ring before the process learns of the block.
        RgfxBlockGrant grant = {};
        grant.header.type = RGFX_CMD_BLOCK_GRANT;
        grant.context = c.context;
        grant.offset = offset;
        grant.size = bytes;
        post(bytes_of(grant));
        out[0] = offset;
        rp.map_offset = offset;
        rp.map_size = bytes;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodFree: {
        if (n_in != 1) return kIOReturnBadArgument;
        uint64_t bytes = 0;
        {
          std::lock_guard<std::mutex> hold(lock_);
          auto it = c.blocks.find(in[0]);
          if (it == c.blocks.end()) return kIOReturnBadArgument;
          bytes = it->second;
          // No longer the client's to name. A queue whose ring lies in it is the client's to
          // destroy first; one left is no longer watched.
          c.blocks.erase(it);
          c.queues.erase(std::remove_if(c.queues.begin(), c.queues.end(),
                                        [&](const Queue& q) {
                                          return q.create.complete_offset >= in[0] &&
                                                 q.create.complete_offset - in[0] < bytes;
                                        }),
                         c.queues.end());
        }
        // Given out again once the device has answered its release OK.
        RgfxBlockRelease release = {};
        release.header.type = RGFX_CMD_BLOCK_RELEASE;
        release.context = c.context;
        release.offset = in[0];
        release.size = bytes;
        std::vector<uint8_t> reply;
        // The device answers once nothing uses the block, and the display uses the block of the
        // surface it shows until it is told another: a release that waits while one is shown has
        // the display show none (the framebuffer's surfaces go as the panel is turned off).
        bool asked = false;
        const auto release_started = std::chrono::steady_clock::now();
        post(bytes_of(release), RGFX_EVT_COMPLETE, &reply, nullptr, [&] {
          if (!asked) asked = present_none("a block's release waits", &release, release_started);
          return false;
        });
        if (status_of(reply) != RGFX_STATUS_OK) {
          say("context %u: the release of the block at %#llx was answered %u; it stays held",
              c.context, (unsigned long long)in[0], status_of(reply));
          return kIOReturnSuccess;
        }
        std::lock_guard<std::mutex> hold(lock_);
        give_block(in[0], bytes);
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodQueueCreate: {
        const bool flagged = n_in == 7;
        if ((n_in != 6 && !flagged) || n_out != (flagged ? 2u : 1u)) return kIOReturnBadArgument;
        if (flagged && in[6] > UINT32_MAX) return kIOReturnBadArgument;
        const uint32_t granted = flagged ? rgfxQueueFlagsGranted(static_cast<uint32_t>(in[6]), word) : 0;
        struct {
          RgfxQueueCreate create;
          RgfxQueueCreateFlags tail;
        } message = {};
        RgfxQueueCreate& open = message.create;
        open.header.type = RGFX_CMD_QUEUE_CREATE;
        open.obj_id = in[0];
        open.submit_offset = in[1];
        open.complete_offset = in[2];
        open.submit_data_size = static_cast<uint32_t>(in[3]);
        open.complete_data_size = static_cast<uint32_t>(in[4]);
        open.priority = static_cast<uint32_t>(in[5]);
        open.vector = RGFX_CONTROL_VECTOR;
        message.tail.flags = granted;
        {
          std::lock_guard<std::mutex> hold(lock_);
          // The queue's id is in the context's range, and each of its rings lies in one of
          // the client's own blocks.
          if (!c.has_context || (open.obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context ||
              !in_blocks(c, open.submit_offset, RGFX_RING_HEADER_SIZE + uint64_t{open.submit_data_size}) ||
              !in_blocks(c, open.complete_offset, RGFX_RING_HEADER_SIZE + uint64_t{open.complete_data_size}))
            return kIOReturnBadArgument;
          // Watched before the device has it, so no completion comes before the watch.
          Queue q;
          q.create = open;
          q.last_producer = load64(region_ + open.complete_offset + kProducer);
          c.queues.push_back(q);
        }
        const uint8_t* p = reinterpret_cast<const uint8_t*>(&message);
        std::vector<uint8_t> reply;
        post(std::vector<uint8_t>(p, p + (granted ? sizeof message : sizeof open)), RGFX_EVT_COMPLETE,
             &reply);
        const uint32_t status = status_of(reply);
        if (status != RGFX_STATUS_OK) {
          std::lock_guard<std::mutex> hold(lock_);
          auto it = std::find_if(c.queues.begin(), c.queues.end(),
                                 [&](const Queue& q) { return q.create.obj_id == open.obj_id; });
          if (it != c.queues.end()) c.queues.erase(it);
        }
        out[0] = status;
        if (flagged) out[1] = granted;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodQueueDestroy:
        if (n_in != 1) return kIOReturnBadArgument;
        destroy_queue_if_tracked(c, in[0]);
        return kIOReturnSuccess;
      case kRgfxAccelMethodSubmit: {
        // No flag: the deferred, shared and answered posts are features this kext's word lacks.
        if (n_in > 1 || (n_in == 1 && in[0] != 0) || n_out != 1) return kIOReturnBadArgument;
        const uint64_t size = rq.struct_in_size;
        if (size < sizeof(RgfxMsgHeader) + sizeof(uint64_t) || size % 8 || size > kLifecycleMessageMax)
          return kIOReturnBadArgument;
        uint32_t type = 0;
        uint64_t obj_id = 0;
        memcpy(&type, struct_in, sizeof type);
        memcpy(&obj_id, struct_in + sizeof(RgfxMsgHeader), sizeof obj_id);
        // Creates and destroys of the client's own objects only.
        if (!c.has_context || !rgfxSubmitAdmitted(type) || (obj_id >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context)
          return kIOReturnBadArgument;
        // A destroy of one of the client's queues goes the way QueueDestroy does.
        if (rgfxSubmitRoutesQueueDestroy(type) && destroy_queue_if_tracked(c, obj_id)) {
          out[0] = 0;
          return kIOReturnSuccess;
        }
        // The region the message names lies in the client's own blocks.
        RgfxRegionSpan spans[kRgfxMaxRegionSpans];
        const int span_count = rgfxRegionSpans(type, struct_in, size, spans);
        if (span_count < 0) return kIOReturnBadArgument;
        {
          std::lock_guard<std::mutex> hold(lock_);
          for (int i = 0; i < span_count; i++)
            if (!in_blocks(c, spans[i].offset, spans[i].length)) return kIOReturnBadArgument;
        }
        // The answers the client waits for (the kext's submitMethod).
        uint32_t reply_type = 0;
        if (rgfxSubmitIsPipelineCreate(type))
          reply_type = RGFX_EVT_PIPELINE_REFLECTION;
        else if (type == RGFX_CMD_HEAP_TEXTURE_SIZE_AND_ALIGN)
          reply_type = RGFX_EVT_SIZE_AND_ALIGN;
        else if (type == RGFX_CMD_SAMPLER_CREATE)
          reply_type = RGFX_EVT_SAMPLER_STATE;
        else if (type == RGFX_CMD_ICB_CREATE)
          reply_type = RGFX_EVT_ICB_STATE;
        else if (type == RGFX_CMD_RATE_MAP_CREATE || type == RGFX_CMD_RATE_MAP_RESET)
          reply_type = RGFX_EVT_RATE_MAP_STATE;
        else if (type == RGFX_CMD_RATE_MAP_QUERY)
          reply_type = RGFX_EVT_RATE_MAP_ANSWER;
        else if (type == RGFX_CMD_FUNCTION_HANDLE_CREATE || type == RGFX_CMD_FUNCTION_TABLE_CREATE)
          reply_type = RGFX_EVT_FUNCTION_POINTER_STATE;
        else if (type == RGFX_CMD_LIBRARY_CREATE || type == RGFX_CMD_LIBRARY_LOOKUP ||
                 type == RGFX_CMD_ARGUMENT_LAYOUT || type == RGFX_CMD_DYNAMIC_LIBRARY_CREATE ||
                 type == RGFX_CMD_PAGES_BUFFER_ADDRESS ||
                 (type == RGFX_CMD_LIBRARY_FROM_REGION && last_library_chunk(struct_in, size)))
          reply_type = RGFX_EVT_COMPLETE;
        if (g_trace) note_texture(struct_in, size);
        if (g_verbose) {
          // For the client's `calls:` line: which messages still come one a call.
          std::lock_guard<std::mutex> hold(lock_);
          c.submits_noted[type]++;
        }
        std::vector<uint8_t> reply;
        uint64_t seqno = 0;
        int32_t r = post(std::vector<uint8_t>(struct_in, struct_in + size), reply_type, &reply, &seqno, gone);
        bool closed_since;
        {
          std::lock_guard<std::mutex> hold(lock_);
          closed_since = c.closed;
        }
        if (rgfxSubmitDestroysBehind(type, true, r == kIOReturnAborted, closed_since)) {
          // Not answered for an asker that has gone, or made for a context that is closing:
          // destroyed, so the device keeps nothing of it.
          RgfxObjectDestroy destroy = {};
          destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
          destroy.obj_id = obj_id;
          post(bytes_of(destroy));
        }
        if (r != kIOReturnSuccess) return r;
        out[0] = seqno;
        const size_t n = std::min<size_t>({reply.size(), rq.struct_out_max, kLifecycleReplyMax});
        struct_out.assign(reply.begin(), reply.begin() + static_cast<ptrdiff_t>(n));
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodSubmitBatch: {
        // The client's messages no one waits for, in one call (the kext's submitBatchMethod):
        // each checked as Submit checks one, all before any is posted.
        const bool publishes = n_in == 3;
        const uint64_t size = rq.struct_in_size;
        if (!c.has_context || (n_in != 0 && !publishes) || n_out != (publishes ? 2u : 1u) || size == 0 ||
            size > kRgfxSubmitBatchBytes || (publishes && (in[2] & ~uint64_t{kRgfxPublishFlags}) != 0))
          return kIOReturnBadArgument;
        auto header_at = [&](uint64_t at) {
          RgfxMsgHeader h;
          memcpy(&h, struct_in + at, sizeof h);
          return h;
        };
        auto obj_at = [&](uint64_t at) {
          uint64_t obj_id = 0;
          memcpy(&obj_id, struct_in + at + sizeof(RgfxMsgHeader), sizeof obj_id);
          return obj_id;
        };
        uint32_t count = 0;
        for (uint64_t at = 0; at < size; count++) {
          if (size - at < sizeof(RgfxMsgHeader) + sizeof(uint64_t)) return kIOReturnBadArgument;
          const RgfxMsgHeader h = header_at(at);
          if (h.size == 0 || h.size != rgfxSubmitBatchSize(h.type) || h.size > size - at)
            return kIOReturnBadArgument;
          if ((obj_at(at) >> RGFX_CONTEXT_OBJ_ID_SHIFT) != c.context) return kIOReturnBadArgument;
          at += h.size;
        }
        if (g_trace)
          for (uint64_t at = 0; at < size; at += header_at(at).size) note_texture(struct_in + at, header_at(at).size);
        auto queue_listed = [&](uint64_t obj_id) {
          std::lock_guard<std::mutex> hold(lock_);
          return std::any_of(c.queues.begin(), c.queues.end(),
                             [&](const Queue& q) { return q.create.obj_id == obj_id; });
        };
        // In their order: the runs between the client's queues' destroys under one hold of the
        // ring each, and each queue's destroy routed as Submit routes it.
        uint64_t from_at = 0, at = 0;
        for (uint32_t i = 0, from = 0; i <= count; i++) {
          if (i < count && !(rgfxSubmitRoutesQueueDestroy(header_at(at).type) && queue_listed(obj_at(at)))) {
            at += header_at(at).size;
            continue;
          }
          if (i > from) post_run(struct_in + from_at, i - from);
          if (i < count) {
            if (!destroy_queue_if_tracked(c, obj_at(at))) post_run(struct_in + at, 1);
            at += header_at(at).size;
          }
          from = i + 1;
          from_at = at;
        }
        // The creates posted for a context that closed since: destroyed behind them.
        if (c.closed.load()) {
          at = 0;
          for (uint32_t i = 0; i < count; i++) {
            if (rgfxSubmitDestroysBehind(header_at(at).type, true, false, true)) {
              RgfxObjectDestroy destroy = {};
              destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
              destroy.obj_id = obj_at(at);
              post(bytes_of(destroy));
            }
            at += header_at(at).size;
          }
        }
        // The queue's command buffer after every message, as the bundle would publish it once
        // the call returned (RgfxQueuePublish.hpp).
        if (publishes) {
          struct Ring {
            volatile uint8_t* header;
            void storeProducer(uint64_t producer) { store64(header + kProducer, producer); }
            void fullFence() { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
            uint32_t consumerIdle() { return load32(header + kConsumerIdle); }
          };
          bool kept = false, rings = false;
          uint32_t word = 0;
          {
            std::lock_guard<std::mutex> hold(lock_);
            auto it = std::find_if(c.queues.begin(), c.queues.end(),
                                   [&](const Queue& q) { return q.create.obj_id == in[0]; });
            if (it != c.queues.end() && it->create.submit_offset <= UINT32_MAX) {
              Ring ring = {region_ + it->create.submit_offset};
              kept = true;
              rings = rgfxQueuePublish(ring, static_cast<uint32_t>(it->create.submit_offset), in[1], in[2], &word);
            }
          }
          const double before = g_trace ? trace_now_ms() : 0;
          if (rings) write_reg(RGFX_REG_DOORBELL, word);
          if (g_trace)
            say("pub %s: producer %llu flags %llu rung %d at %.2f, write took %.2f", c.name.c_str(),
                (unsigned long long)in[1], (unsigned long long)in[2], rings, before, trace_now_ms() - before);
          out[1] = kept ? 1 : 0;
        }
        out[0] = count;
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodDoorbell: {
        if (n_in != 1 || in[0] > UINT32_MAX) return kIOReturnBadArgument;
        // A queue's ring, never the control ring, which is this process's alone.
        if (in[0] == RGFX_CONTROL_RING_ID) return kIOReturnBadArgument;
        if (g_trace) say("bell %s: %llu at %.2f", c.name.c_str(), (unsigned long long)in[0], trace_now_ms());
        write_reg(RGFX_REG_DOORBELL, static_cast<uint32_t>(in[0]));
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodWaitCompletions: {
        if ((n_in != 1 && n_in != 2) || n_out != 1) return kIOReturnBadArgument;
        std::unique_lock<std::mutex> hold(lock_);
        [[maybe_unused]] unsigned stalled = 0;
        while (c.wakes == in[0] && !c.closed) {
          [[maybe_unused]] const auto result = changed_.wait_for(hold, std::chrono::milliseconds(200));
          if (c.wakes != in[0] || c.closed || peer_gone(fd)) break;
#if defined(__OHOS__)
          if (result != std::cv_status::timeout) continue;
          bool rescan = false;
          ++stalled;
          for (const auto& q : c.queues) {
            auto* complete = region_ + q.create.complete_offset;
            const auto produced = load64(complete + kProducer);
            const auto consumed = load64(complete + kConsumer);
            rescan |= unobserved_completion(produced, consumed, q.last_producer, q.create.complete_data_size);
            if (stalled & (stalled - 1)) continue;
            if (!in_blocks(c, q.create.submit_offset, RGFX_RING_HEADER_SIZE + uint64_t{q.create.submit_data_size})) continue;
            auto* submit = region_ + q.create.submit_offset;
            const auto sent = load64(submit + kProducer), taken = load64(submit + kConsumer);
            if (sent == taken && produced == consumed && !rescan) continue;
            say("OHOS panel control client %u stalled %u submit %llu/%llu idle %u reply %llu/%llu armed %u seen %llu",
                c.context, stalled, (unsigned long long)sent, (unsigned long long)taken,
                load32(submit + kConsumerIdle), (unsigned long long)produced,
                (unsigned long long)consumed, load32(complete + kArmed), (unsigned long long)q.last_producer);
          }
          // Let the regular service thread verify the queue and deliver
          // the wake. Never increment c.wakes or consume records here.
          if (rescan) raise(this, RGFX_CONTROL_VECTOR);
#endif
        }
        out[0] = c.wakes;
        if (c.closed) return kIOReturnNotOpen;
        return c.wakes == in[0] ? kIOReturnAborted : kIOReturnSuccess;
      }
      case kRgfxAccelMethodSurfaceBlock:
        // In place alone, as ikernel names the surface's pages in the surface RAM (two inputs
        // more than the bundle's six); a copy is the process's own to keep.
        if (n_in != 8 || n_out != 5) return kIOReturnUnsupported;
        return surface_block(c, in, struct_in, rq.struct_in_size, rp, gone);
      case kRgfxAccelMethodSurfaceBlockRelease:
        if (n_in != 1) return kIOReturnBadArgument;
        return surface_let_go(c, in[0], false);
      case kRgfxAccelMethodSurfaceWrites: {
        // queue, seqno, count, then (block, IOSurfaceID) each: a command buffer's writes of
        // surfaces, which a CPU lock of one waits for.
        uint64_t words[3] = {};
        if (rq.struct_in_size < sizeof words || rq.struct_in_size % 8) return kIOReturnBadArgument;
        memcpy(words, struct_in, sizeof words);
        if (words[2] > (rq.struct_in_size - sizeof words) / 16) return kIOReturnBadArgument;
        std::lock_guard<std::mutex> hold(surface_lock_);
        for (uint64_t i = 0; i < words[2]; ++i) {
          uint64_t pair[2];
          memcpy(pair, struct_in + sizeof words + i * 16, sizeof pair);
          auto it = surfaces_.find(static_cast<uint32_t>(pair[1]));
          if (it == surfaces_.end() || it->second.offset != pair[0]) continue;
          if ((taken_ & RGFX_FEATURE_SURFACE_REFILL) && pair[1] == it->second.surface && it->second.holds.count(c.id))
            surface_seeds(it->second).gpu_write();
          it->second.written = true;
          it->second.writes.emplace_back(words[0], words[1]);
        }
        return kIOReturnSuccess;
      }
      case kRgfxAccelMethodSurfaceRetire: {
        if (n_in != 2) return kIOReturnBadArgument;
        std::lock_guard<std::mutex> hold(surface_lock_);
        for (auto& [id, b] : surfaces_)
          b.writes.erase(std::remove_if(b.writes.begin(), b.writes.end(),
                                        [&](const auto& w) { return w.first == in[0] && w.second <= in[1]; }),
                         b.writes.end());
        surface_changed_.notify_all();
        return kIOReturnSuccess;
      }
      default:
        return kIOReturnUnsupported;
    }
  }

  // ---- shared events' ports -------------------------------------------------------------------

  // A port's Export or Import by the client (the kext's RgfxSharedEventUserClient), posted as
  // the client's own asks are.
  template <typename Gone>
  int32_t event_call(Client& c, const gpulink::Request& rq, gpulink::Reply& rp, Gone gone) {
    const bool exporting = rq.op == gpulink::kEventExport;
    if (rq.scalars_in != 4 || rq.scalars_out != (exporting ? 1u : 2u)) return kIOReturnBadArgument;
    const uint64_t name = rq.in[0], ctx = rq.in[1], event = rq.in[2], listen = rq.in[3];
    if (!rgfxPortIdsInContext(ctx, event, listen)) return kIOReturnBadArgument;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (!c.has_context || c.context != ctx ||
          std::none_of(c.queues.begin(), c.queues.end(),
                       [&](const Queue& q) { return q.create.obj_id == listen; }))
        return kIOReturnBadArgument;
      auto it = events_.find(name);
      if (it == events_.end()) return kIOReturnBadArgument;
      if (exporting) {
        if (it->second.exported || it->second.exporting) return kIOReturnExclusiveAccess;
        it->second.exporting = true;
      } else if (!it->second.exported) {
        return kIOReturnNotReady;
      }
    }
    std::vector<uint8_t> reply;
    if (exporting) {
      const int32_t r = post(bytes_of(rgfxSharedEventNameMessage(event, name, listen)),
                             RGFX_EVT_COMPLETE, &reply, nullptr, gone);
      const uint32_t status = r == kIOReturnSuccess ? status_of(reply) : uint32_t{RGFX_STATUS_REFUSED};
      const bool named = r == kIOReturnSuccess && status == RGFX_STATUS_OK;
      {
        std::lock_guard<std::mutex> hold(lock_);
        auto it = events_.find(name);
        if (it != events_.end()) {
          it->second.exporting = false;
          it->second.exported = named;
        }
      }
      // A name posted and refused, or not answered, may still be taken: let go of behind it.
      if (!named) post(bytes_of(rgfxSharedEventUnnameMessage(name)));
      VERBOSE("context %u: event %#llx is port %llu's (status %u)", c.context,
              (unsigned long long)event, (unsigned long long)name, status);
      rp.out[0] = status;
      return r;
    }
    const int32_t r = post(bytes_of(rgfxSharedEventImportMessage(event, name, listen)),
                           RGFX_EVT_SHARED_EVENT_VALUE, &reply, nullptr, gone);
    if (r == kIOReturnAborted) {
      RgfxObjectDestroy destroy = {};
      destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
      destroy.obj_id = event;
      post(bytes_of(destroy));
    }
    if (r != kIOReturnSuccess) return r;
    RgfxSharedEventValue answer = {};
    if (reply.size() < sizeof answer) return kIOReturnInternalError;
    memcpy(&answer, reply.data(), sizeof answer);
    rp.out[0] = answer.status;
    rp.out[1] = answer.value;
    return kIOReturnSuccess;
  }

  // No process holds the port: its name goes, and the display's event of it.
  void event_unname(uint64_t name) {
    std::lock_guard<std::mutex> display(display_lock_);
    EventPort e;
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end()) return;
      e = it->second;
      events_.erase(it);
      changed_.notify_all();
    }
    if (e.display_obj) {
      RgfxObjectDestroy destroy = {};
      destroy.header.type = RGFX_CMD_OBJECT_DESTROY;
      destroy.obj_id = e.display_obj;
      post(bytes_of(destroy));
    }
    if (e.exported || e.exporting) post(bytes_of(rgfxSharedEventUnnameMessage(name)));
  }

  // ---- surfaces in place --------------------------------------------------------------------

  // The command buffers a queue's completion ring says are complete, from its last look to
  // `producer` (lock_ held, the service thread): true where its count moved.
  static double trace_now_ms() {
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  // --trace: the size of each texture a client's message makes, by its object.
  void note_texture(const uint8_t* message, uint64_t size) {
    RgfxMsgHeader h;
    memcpy(&h, message, sizeof h);
    uint64_t obj_id = 0;
    memcpy(&obj_id, message + sizeof h, sizeof obj_id);
    std::pair<uint32_t, uint32_t> wh = {0, 0};
    uint32_t format = 0;
    // Where a buffer's bytes are in the region, for a kernel's uniforms.
    auto place = [&](uint64_t id, uint64_t at) {
      std::lock_guard<std::mutex> hold(trace_lock_);
      if (where_.size() > 200000) where_.clear();
      where_[id] = at;
    };
    auto placed = [&](uint64_t id, uint64_t* at) {
      std::lock_guard<std::mutex> hold(trace_lock_);
      auto it = where_.find(id);
      if (it != where_.end()) *at = it->second;
      return it != where_.end();
    };
    if (h.type == RGFX_CMD_HEAP_OVER_HOST_MEMORY && size >= sizeof(RgfxHeapOverHostMemory)) {
      RgfxHeapOverHostMemory m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.region_offset);
    } else if (h.type == RGFX_CMD_HEAP_OVER_PAGES && size >= sizeof(RgfxHeapOverPages)) {
      RgfxHeapOverPages m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.block_offset);
    } else if (h.type == RGFX_CMD_BUFFER_OVER_HOST_MEMORY && size >= sizeof(RgfxBufferOverHostMemory)) {
      RgfxBufferOverHostMemory m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.region_offset);
    } else if (h.type == RGFX_CMD_BUFFER_OVER_PAGES && size >= sizeof(RgfxBufferOverPages)) {
      RgfxBufferOverPages m;
      memcpy(&m, message, sizeof m);
      return place(obj_id, m.block_offset + m.offset);
    } else if (h.type == RGFX_CMD_BUFFER_AT_OFFSET && size >= sizeof(RgfxBufferAtOffset)) {
      RgfxBufferAtOffset m;
      memcpy(&m, message, sizeof m);
      uint64_t heap = 0;
      if (placed(m.heap_obj_id, &heap)) place(obj_id, heap + m.offset);
      return;
    } else if (h.type == RGFX_CMD_BUFFER_MANAGED_AT_OFFSET && size >= sizeof(RgfxBufferManagedAtOffset)) {
      RgfxBufferManagedAtOffset m;
      memcpy(&m, message, sizeof m);
      uint64_t heap = 0;
      if (placed(m.heap_obj_id, &heap)) place(obj_id, heap + m.offset);
      return;
    }
    // How the texture was made, for --trace-draws: h in a heap, p on its own, b over a buffer,
    // l linear over a buffer, i an IOSurface's, m managed, s shared, x a shared one opened,
    // v a view.
    char kind = 0;
    bool memoryless = false;  // (MTLStorageModeMemoryless: the letter in upper case)
    if (h.type == RGFX_CMD_TEXTURE_CREATE && size >= sizeof(RgfxTextureCreate)) {
      RgfxTextureCreate m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = m.heap_obj_id ? 'h' : 'p';
      memoryless = ((m.desc.options >> 4) & 0xf) == 3;
    } else if (h.type == RGFX_CMD_TEXTURE_FROM_IOSURFACE && size >= sizeof(RgfxTextureFromIOSurface)) {
      RgfxTextureFromIOSurface m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'i';
    } else if (h.type == RGFX_CMD_MANAGED_TEXTURE_CREATE && size >= sizeof(RgfxManagedTextureCreate)) {
      RgfxManagedTextureCreate m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'm';
    } else if (h.type == RGFX_CMD_TEXTURE_FROM_BUFFER && size >= sizeof(RgfxTextureFromBuffer)) {
      RgfxTextureFromBuffer m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'b';
    } else if (h.type == RGFX_CMD_LINEAR_TEXTURE_FROM_BUFFER && size >= sizeof(RgfxLinearTextureFromBuffer)) {
      RgfxLinearTextureFromBuffer m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 'l';
    } else if (h.type == RGFX_CMD_SHARED_TEXTURE_CREATE && size >= sizeof(RgfxSharedTextureCreate)) {
      RgfxSharedTextureCreate m;
      memcpy(&m, message, sizeof m);
      wh = {m.desc.width, m.desc.height};
      format = m.desc.pixel_format;
      kind = 's';
    } else if (h.type == RGFX_CMD_SHARED_TEXTURE_IMPORT && size >= sizeof(RgfxSharedTextureImport)) {
      kind = 'x';
    } else if (h.type == RGFX_CMD_COMPUTE_PIPELINE_CREATE && size >= sizeof(RgfxComputePipelineCreate)) {
      RgfxComputePipelineCreate m;
      memcpy(&m, message, sizeof m);
      if (m.name_offset > size || m.name_len > size - m.name_offset) return;
      std::lock_guard<std::mutex> hold(trace_lock_);
      if (names_.size() > 20000) names_.clear();
      names_[obj_id] = std::string(reinterpret_cast<const char*>(message) + m.name_offset, m.name_len);
      return;
    } else if (h.type == RGFX_CMD_RENDER_PIPELINE_CREATE && size >= sizeof(RgfxRenderPipelineCreate)) {
      // A render pipeline's fragment function, for --trace-draws.
      RgfxRenderPipelineCreate m;
      memcpy(&m, message, sizeof m);
      if (m.fragment_name_offset > size || m.fragment_name_len > size - m.fragment_name_offset) return;
      std::lock_guard<std::mutex> hold(trace_lock_);
      if (names_.size() > 20000) names_.clear();
      names_[obj_id] = std::string(reinterpret_cast<const char*>(message) + m.fragment_name_offset, m.fragment_name_len);
      return;
    } else if (h.type == RGFX_CMD_TEXTURE_VIEW && size >= sizeof(RgfxTextureView)) {
      RgfxTextureView m;
      memcpy(&m, message, sizeof m);
      std::lock_guard<std::mutex> hold(trace_lock_);
      auto it = sizes_.find(m.parent_obj_id);
      if (it != sizes_.end()) sizes_[obj_id] = it->second;
      formats_[obj_id] = m.pixel_format;
      kinds_[obj_id] = 'v';
      return;
    } else {
      return;
    }
    std::lock_guard<std::mutex> hold(trace_lock_);
    if (sizes_.size() > 200000) sizes_.clear(), formats_.clear(), kinds_.clear();
    sizes_[obj_id] = wh;
    formats_[obj_id] = format;
    kinds_[obj_id] = memoryless ? static_cast<char>(toupper(kind)) : kind;
  }

  bool note_completed(Client& c, Queue& q, volatile uint8_t* complete, uint64_t producer) {
    const uint64_t data = q.create.complete_data_size;
    if (!data || producer - q.last_producer > data) return false;  // (overrun: nothing to read whole)
    bool moved = false;
    for (uint64_t at = q.last_producer; at + 8 <= producer;) {
      uint32_t words[2];
      memcpy(words, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof words);
      if (words[1] < 8 || words[1] % 8 || words[1] > data - at % data) break;
      if (g_trace && words[1] >= sizeof(RgfxMsgHeader)) {
        RgfxMsgHeader h;
        memcpy(&h, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof h);
        say("rec %s: seq %llu %s at %.2f", c.name.c_str(), (unsigned long long)h.seqno,
            words[0] == RGFX_EVT_CB_COMPLETE ? "complete" : words[0] == RGFX_EVT_CB_SUBMITTED ? "submitted" :
            words[0] == RGFX_EVT_CB_SCHEDULED ? "scheduled" : "other", trace_now_ms());
      }
      if (words[0] == RGFX_EVT_CB_COMPLETE && words[1] >= sizeof(RgfxMsgHeader)) {
        RgfxMsgHeader h;
        memcpy(&h, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof h);
        if (h.seqno > q.completed) {
          q.completed = h.seqno;
#if defined(__OHOS__) && !defined(NDEBUG)
          if (q.watched && q.completed >= q.watched) {
            say("OHOS panel writer done q=%llu wanted=%llu completed=%llu",
                (unsigned long long)q.create.obj_id, (unsigned long long)q.watched,
                (unsigned long long)q.completed);
            q.watched = 0;
          }
#endif
          moved = true;
        }
        RgfxCbComplete done;
        if (g_verbose && words[1] >= sizeof done) {
          memcpy(&done, const_cast<uint8_t*>(complete + RGFX_RING_HEADER_SIZE + at % data), sizeof done);
          const auto count = ++c.counted_completions;
          if (count <= 8 || count % 180 == 0 || (done.error_code && count < 16))
            say("GPU completion %s count %llu status %u error %u elapsed ms %.2f", c.name.c_str(),
                (unsigned long long)count, done.status, done.error_code,
                done.gpu_end_ns > done.gpu_start_ns ? (done.gpu_end_ns - done.gpu_start_ns) / 1e6 : -1.0);
          note_gpu_time(c, done.gpu_start_ns, done.gpu_end_ns);
          if (g_trace) {
            std::lock_guard<std::mutex> tracing(trace_lock_);
            if (!trace_base_ns_) trace_base_ns_ = done.gpu_start_ns;
            auto it = posted_text_.find({q.create.obj_id, h.seqno});
            say("cb %s: seq %llu status %u error %u from %.1f ms ran %.1f ms:%s", c.name.c_str(),
                (unsigned long long)h.seqno, done.status, done.error_code,
                (static_cast<double>(done.gpu_start_ns) - static_cast<double>(trace_base_ns_)) / 1e6,
                (done.gpu_end_ns - done.gpu_start_ns) / 1e6, it != posted_text_.end() ? it->second.c_str() : " ?");
            if (it != posted_text_.end()) posted_text_.erase(it);
            if (posted_text_.size() > 4096) posted_text_.clear();
          }
        }
      }
      at += words[1];
    }
    return moved;
  }

  // -v: what a client posted on a queue since the last look (lock_ held, the service thread):
  // its command buffers' encoders and draws, counted for the second's line of the log. The
  // ring's producer is where a record ends, so a look begins where the last one ended.
  void note_posted(Client& c, Queue& q) {
    volatile uint8_t* ring = region_ + q.create.submit_offset;
    const uint64_t data = q.create.submit_data_size;
    const uint64_t producer = load64(ring + kProducer);
    if (!data || !q.posted_seen || producer - q.posted_seen > data) {  // (the first look, or an overrun)
      q.posted_seen = producer;
      return;
    }
    std::vector<uint8_t> record;
    for (uint64_t at = q.posted_seen; at + 8 <= producer;) {
      uint32_t words[2];
      memcpy(words, const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at % data), sizeof words);
      if (words[1] < 8 || words[1] % 8 || words[1] > data - at % data || words[1] > producer - at) break;
      // A command buffer, in the ring or (too large for it) in a block the ring's record names.
      uint64_t seqno = 0;
      bool whole = false;
      if (words[0] == RGFX_CMD_COMMAND_BUFFER && words[1] >= sizeof(RgfxCommandBuffer)) {
        record.resize(words[1]);
        memcpy(record.data(), const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at % data), words[1]);
        RgfxMsgHeader mh;
        memcpy(&mh, record.data(), sizeof mh);
        seqno = mh.seqno;
        whole = true;
      } else if (words[0] == RGFX_CMD_COMMAND_BUFFER_IN_REGION && words[1] >= sizeof(RgfxCommandBufferInRegion)) {
        RgfxCommandBufferInRegion ref;
        memcpy(&ref, const_cast<uint8_t*>(ring + RGFX_RING_HEADER_SIZE + at % data), sizeof ref);
        seqno = ref.header.seqno;
        if (ref.byte_length >= sizeof(RgfxCommandBuffer) && ref.byte_length <= (64u << 20) &&
            ref.region_offset <= size_ && ref.byte_length <= size_ - ref.region_offset) {
          record.resize(ref.byte_length);
          memcpy(record.data(), const_cast<uint8_t*>(region_ + ref.region_offset), ref.byte_length);
          whole = true;
        }
      }
      if (whole) {
        ++c.posted_buffers;
        c.posted_bytes += record.size();
        std::string text;  // --trace: its encoders, and each render pass's first colour and draws
        std::string kernel;  // the compute encoder's, as last set
        uint32_t pass_draws = 0;
        bool in_pass = false;
        uint32_t pipeline_draws = 0;  // the pass's draws when its last pipeline was set
        auto end_pass = [&] {
          if (in_pass) text += ":" + std::to_string(pass_draws) + "d";
          in_pass = false, pass_draws = 0, pipeline_draws = 0;
        };
        for (uint64_t o = sizeof(RgfxCommandBuffer); o + sizeof(RgfxOpHeader) <= record.size();) {
          RgfxOpHeader h;
          memcpy(&h, record.data() + o, sizeof h);
          if (h.len < sizeof h || h.len % 8) break;
          if (h.tag == 1) {
            ++c.passes;
            if (g_trace) {
              end_pass();
              in_pass = true;
              RgfxRenderPassDesc desc = {};
              RgfxRenderPassColorAttachment color = {};
              if (h.len >= sizeof h + sizeof desc) memcpy(&desc, record.data() + o + sizeof h, sizeof desc);
              if (desc.color_count && h.len >= sizeof h + sizeof desc + sizeof color)
                memcpy(&color, record.data() + o + sizeof h + sizeof desc, sizeof color);
              std::pair<uint32_t, uint32_t> wh = {0, 0};
              uint32_t format = 0;
              char kind = '?';
              {
                std::lock_guard<std::mutex> tracing(trace_lock_);
                auto it = sizes_.find(color.texture_obj_id);
                if (it != sizes_.end()) wh = it->second;
                auto f = formats_.find(color.texture_obj_id);
                if (f != formats_.end()) format = f->second;
                auto k = kinds_.find(color.texture_obj_id);
                if (k != kinds_.end() && k->second) kind = k->second;
              }
              char one[96];
              if (g_trace_draws) {  // which texture: the low bits of its object, its format and kind
                snprintf(one, sizeof one, " #%llx/f%u%c", (unsigned long long)(color.texture_obj_id & 0xffff), format, kind);
                text += one;
              }
              snprintf(one, sizeof one, "%sR%ux%u/%c%c%s", g_trace_draws ? "" : " ", wh.first, wh.second,
                       color.load_action == 1 ? 'L' : color.load_action == 2 ? 'C' : '-',
                       color.store_action == 1 ? 'S' : color.store_action == 0 ? '-' : 'r',
                       desc.depth.texture_obj_id || desc.stencil.texture_obj_id ? "+ds" : "");
              text += one;
              // The pass's other colour attachments, each with its index.
              for (uint32_t i = 1; g_trace_draws && i < desc.color_count && i < 8; i++) {
                RgfxRenderPassColorAttachment more = {};
                if (h.len < sizeof h + sizeof desc + (i + 1) * sizeof more) break;
                memcpy(&more, record.data() + o + sizeof h + sizeof desc + i * sizeof more, sizeof more);
                if (!more.texture_obj_id) continue;
                std::lock_guard<std::mutex> tracing(trace_lock_);
                auto f = formats_.find(more.texture_obj_id);
                auto k = kinds_.find(more.texture_obj_id);
                snprintf(one, sizeof one, "+%u#%llx/f%u%c/%c%c", i, (unsigned long long)(more.texture_obj_id & 0xffff),
                         f != formats_.end() ? f->second : 0, k != kinds_.end() && k->second ? k->second : '?',
                         more.load_action == 1 ? 'L' : more.load_action == 2 ? 'C' : '-',
                         more.store_action == 1 ? 'S' : more.store_action == 0 ? '-' : 'r');
                text += one;
              }
            }
          } else if (h.tag == 2) {
            ++c.computes;
            if (g_trace) end_pass(), text += " C";
          } else if (h.tag == 3) {
            ++c.blits;
            if (g_trace) end_pass(), text += " B";
          } else if (g_trace && (h.tag == 5 || h.tag == 6) && h.len >= sizeof h + 16) {
            uint64_t body[2];
            memcpy(body, record.data() + o + sizeof h, sizeof body);
            char one[80];
            snprintf(one, sizeof one, " %s(%llx,%llu)", h.tag == 5 ? "signal" : "wait", (unsigned long long)body[0],
                     (unsigned long long)body[1]);
            end_pass(), text += one;
          } else if (g_trace_draws && h.tag == RGFX_OP_RENDER_SET_RENDER_PIPELINE_STATE && h.len >= sizeof h + 8) {
            // --trace-draws: the fragment function of each pipeline a pass sets, and how many
            // draws it had (the count follows the name of the one before).
            uint64_t id;
            memcpy(&id, record.data() + o + sizeof h, sizeof id);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = names_.find(id);
            if (pass_draws != pipeline_draws) text += "*" + std::to_string(pass_draws - pipeline_draws);
            pipeline_draws = pass_draws;
            text += " {" + (it != names_.end() ? it->second : std::string("?")) + "}";
          } else if (g_trace_draws && h.tag == RGFX_OP_RENDER_SET_FRAGMENT_TEXTURE && h.len >= sizeof h + 16) {
            uint64_t d[2];  // the texture, the index
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = sizes_.find(d[0]);
            auto f = formats_.find(d[0]);
            char one[96];
            auto k = kinds_.find(d[0]);
            snprintf(one, sizeof one, " t%llu=#%llx:%ux%u/f%u%c", (unsigned long long)d[1], (unsigned long long)(d[0] & 0xffff),
                     it != sizes_.end() ? it->second.first : 0, it != sizes_.end() ? it->second.second : 0,
                     f != formats_.end() ? f->second : 0, k != kinds_.end() && k->second ? k->second : '?');
            text += one;
          } else if (g_trace_draws && h.tag == RGFX_OP_RENDER_SET_SCISSOR_RECT && h.len >= sizeof h + 32) {
            uint64_t d[4];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            char one[96];
            snprintf(one, sizeof one, " s%llu,%llu+%llux%llu", (unsigned long long)d[0], (unsigned long long)d[1],
                     (unsigned long long)d[2], (unsigned long long)d[3]);
            text += one;
          } else if (g_trace && h.tag == RGFX_OP_COMPUTE_SET_COMPUTE_PIPELINE_STATE && h.len >= sizeof h + 8) {
            // A compute encoder's kernel, the textures it is given and what it dispatches.
            uint64_t id;
            memcpy(&id, record.data() + o + sizeof h, sizeof id);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = names_.find(id);
            kernel = it != names_.end() ? it->second : std::string("?");
            text += "[" + kernel + "]";
          } else if (g_trace && h.tag == RGFX_OP_COMPUTE_SET_TEXTURE && h.len >= sizeof h + 16) {
            uint64_t id;
            memcpy(&id, record.data() + o + sizeof h, sizeof id);
            std::lock_guard<std::mutex> tracing(trace_lock_);
            auto it = sizes_.find(id);
            auto f = formats_.find(id);
            char one[64];
            snprintf(one, sizeof one, " t%ux%u/f%u", it != sizes_.end() ? it->second.first : 0,
                     it != sizes_.end() ? it->second.second : 0, f != formats_.end() ? f->second : 0);
            text += one;
            if (g_trace_draws) {
              snprintf(one, sizeof one, "#%llx", (unsigned long long)(id & 0xffff));
              text += one;
            }
          } else if (g_trace && h.tag == RGFX_OP_COMPUTE_SET_IMAGEBLOCK_WIDTH && h.len >= sizeof h + 16) {
            uint64_t d[2];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            text += " block" + std::to_string(d[0]) + "x" + std::to_string(d[1]);
          } else if (g_trace && h.tag == RGFX_OP_COMPUTE_SET_THREADGROUP_MEMORY_LENGTH && h.len >= sizeof h + 16) {
            uint64_t d[2];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            text += " mem" + std::to_string(d[0]);
          } else if (g_trace && h.tag == RGFX_OP_COMPUTE_SET_BUFFERS && h.len >= sizeof h + 16) {
            // The kernel's uniforms as the client has them now: the first few of each kernel.
            uint64_t d[2];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            for (uint64_t k = 0; k < d[1] && sizeof h + 16 + (k + 1) * 16 <= h.len; ++k) {
              uint64_t b[2];
              memcpy(b, record.data() + o + sizeof h + 16 + k * 16, sizeof b);
              std::lock_guard<std::mutex> tracing(trace_lock_);
              auto at = where_.find(b[0]);
              if (at == where_.end() || at->second + b[1] + 256 > size_ || shown_[kernel]++ >= 6) continue;
              uint32_t words[64];
              memcpy(words, const_cast<uint8_t*>(region_ + at->second + b[1]), sizeof words);
              std::string all;
              for (uint32_t w : words) {
                float f;
                memcpy(&f, &w, 4);
                char one[40];
                if (w == 0) snprintf(one, sizeof one, " 0");
                else if (w < 65536) snprintf(one, sizeof one, " #%u", w);
                else snprintf(one, sizeof one, " %.6g", f);
                all += one;
              }
              say("uniforms of %s at index %llu:%s", kernel.c_str(), (unsigned long long)(d[0] + k), all.c_str());
            }
          } else if (g_trace && (h.tag == RGFX_OP_COMPUTE_DISPATCH_THREADGROUPS || h.tag == RGFX_OP_COMPUTE_DISPATCH_THREADS) &&
                     h.len >= sizeof h + 48) {
            uint64_t d[6];
            memcpy(d, record.data() + o + sizeof h, sizeof d);
            char one[80];
            snprintf(one, sizeof one, " %s%llux%llu*%llux%llu", h.tag == RGFX_OP_COMPUTE_DISPATCH_THREADS ? "grid" : "groups",
                     (unsigned long long)d[0], (unsigned long long)d[1], (unsigned long long)d[3], (unsigned long long)d[4]);
            text += one;
            ++c.dispatches;
          } else if (g_trace && h.tag == 8) {
            end_pass(), text += " ask";
          } else if (h.tag >= 4102 && h.tag <= 4113) {
            ++c.draws, ++pass_draws;
          } else if (h.tag >= 8205 && h.tag <= 8208) {
            ++c.dispatches;
          }
          o += h.len;
        }
        if (g_trace) {
          end_pass();
          char tail[40];
          snprintf(tail, sizeof tail, " (%zu bytes)", record.size());
          std::lock_guard<std::mutex> tracing(trace_lock_);
          auto summary = text + tail;
          // Log early submissions even when a missing completion would hide their command list.
          if (g_trace_draws && seqno <= 8)
            say("cb posted %s: queue %#llx seq %llu:%s", c.name.c_str(),
                (unsigned long long)q.create.obj_id, (unsigned long long)seqno, summary.c_str());
          posted_text_[{q.create.obj_id, seqno}] = std::move(summary);
        }
      }
      at += words[1];
    }
    q.posted_seen = producer;
  }

  // -v: once a second while a client's command buffers complete, how many did and how long
  // the GPU ran for them (as the device says: its clock's start and end of each).
  void note_gpu_time(Client& c, uint64_t start_ns, uint64_t end_ns) {
    if (!start_ns || end_ns < start_ns) return;
    if (!c.gpu_first_ns) c.gpu_first_ns = start_ns;
    ++c.gpu_buffers;
    c.gpu_ns += end_ns - start_ns;
    if (end_ns - start_ns > c.gpu_longest_ns) c.gpu_longest_ns = end_ns - start_ns;
    if (end_ns > c.gpu_last_ns) c.gpu_last_ns = end_ns;
    if (c.gpu_last_ns - c.gpu_first_ns < 1000000000ull) return;
    VERBOSE("the GPU: %s: %llu command buffers in %.2f s, %.1f ms of the GPU's time (longest %.1f); posted %llu "
            "(%llu KiB): %llu render passes, %llu draws, %llu blit and %llu compute encoders, %llu dispatches",
            c.name.c_str(), (unsigned long long)c.gpu_buffers, (c.gpu_last_ns - c.gpu_first_ns) / 1e9, c.gpu_ns / 1e6,
            c.gpu_longest_ns / 1e6, (unsigned long long)c.posted_buffers, (unsigned long long)(c.posted_bytes >> 10),
            (unsigned long long)c.passes, (unsigned long long)c.draws, (unsigned long long)c.blits,
            (unsigned long long)c.computes, (unsigned long long)c.dispatches);
    c.gpu_buffers = c.gpu_ns = c.gpu_longest_ns = c.gpu_first_ns = c.gpu_last_ns = 0;
    c.posted_buffers = c.posted_bytes = c.passes = c.computes = c.blits = c.draws = c.dispatches = 0;
  }

  // Whether the buffer `seqno` of queue `queue` still runs (lock_ held): not where the queue
  // is gone.
  bool still_runs(uint64_t queue, uint64_t seqno) {
    for (auto& [id, c] : clients_)
      for (const Queue& q : c->queues)
        if (q.create.obj_id == queue) return q.completed < seqno;
    return false;
  }

  // In-place blocks are validated before insertion. Every block's first
  // pixel is preceded by the shared state page (including both seeds).
  gpulink::SurfaceSeeds surface_seeds(const SurfaceBlock& b) const {
    static_assert(kPage == gpulink::SurfaceSeeds::kState);
    return {ram_base_ + (b.ram_offset - kPage)};
  }

  void publish_generation(const SurfaceBlock& b) {
    auto* header = region_ + b.offset;
    if (taken_ & RGFX_FEATURE_SURFACE_REFILL) {
      const auto completed = surface_seeds(b).finished();
      // Install before publishing cpu_gen. The bundle compares generations
      // when settling an older record, so it cannot erase a newer debt.
      store64(header + kRgfxSurfaceRefillOffset,
              rgfxRefillWord(b.cpu_gen, kRgfxRefillOwed, completed));
    }
    store64(header + kSurfaceGenAt, b.cpu_gen);
  }

  // The kext's selector 0x109, in place: the block of the surface in[4], whose pages are the
  // in[7] bytes of the surface RAM from in[6]. A new block names them to the device, cached; a
  // block there is shared with the asker's context.
  template <typename Gone>
  int32_t surface_block(Client& c, const uint64_t* in, const uint8_t* struct_in, uint32_t struct_in_size,
                        gpulink::Reply& rp, Gone gone) {
    const uint64_t size = in[2], ram_offset = in[6], length = in[7];
    const uint32_t surface = static_cast<uint32_t>(in[4]);
    // Cached alone: this device lays no texture over a surface's pages (rt), and refuses a
    // block that is not.
    if (!surfaces_in_place_ || in[3] != 1 || in[5] == 0 || !surface) return kIOReturnUnsupported;
    if (!ram_base_ || ram_offset < kPage || size == 0 || size > kSurfaceSpan ||
        length == 0 || ram_offset % kPage || length % kPage ||
        ram_offset > ram_size_ || length > ram_size_ - ram_offset)
      return kIOReturnUnsupported;
    const bool with_layout = struct_in_size >= sizeof(RgfxSurfacePagesLayout);
    std::unique_lock<std::mutex> hold(surface_lock_);
    for (;;) {
      auto it = surfaces_.find(surface);
      if (it == surfaces_.end()) break;
      SurfaceBlock& b = it->second;
      if (b.failed_release) return kIOReturnAborted;
      if (b.making || b.releasing || b.syncing) {
        surface_changed_.wait_for(hold, std::chrono::milliseconds(200));
        if (gone()) return kIOReturnAborted;
        continue;
      }
      if (b.ram_offset != ram_offset || b.length != length || b.size != size) return kIOReturnBadArgument;
      if (b.holds[c.id]++ == 0) {
        RgfxBlockGrant share = {};
        share.header.type = RGFX_CMD_BLOCK_SHARE;
        share.context = c.context;
        share.offset = b.offset;
        share.size = b.size;
        post(bytes_of(share));
        store32(region_ + b.offset + kSurfaceClientsAt, static_cast<uint32_t>(b.holds.size()));
      }
      rp.out[0] = b.offset, rp.out[1] = b.size, rp.out[2] = b.serial, rp.out[3] = 0, rp.out[4] = 1;
      rp.map_offset = b.offset;
      rp.map_size = kSurfaceSpan;
      return kIOReturnSuccess;
    }
    uint64_t offset = 0;
    {
      std::lock_guard<std::mutex> blocks(lock_);
      if (!take_block(kSurfaceTaken, kPage, &offset)) return kIOReturnNoResources;
    }
    SurfaceBlock& b = surfaces_[surface];
    b.surface = surface;
    b.offset = offset;
    b.size = size;
    b.serial = ++surface_serials_;
    b.context = c.context;
    b.ram_offset = ram_offset;
    b.length = length;
    // The part the holders map and the hold room zeroed (the header's generation and the hold
    // word with them), then the pages' one run.
    memset(const_cast<uint8_t*>(region_) + offset, 0, kSurfaceTaken);
    store32(region_ + offset + kSurfaceClientsAt, 1);
    publish_generation(b);
    RgfxPageRun run = {kSurfaceRamBase + ram_offset, length};
    memcpy(const_cast<uint8_t*>(region_) + offset + kSurfaceRunsFrom, &run, sizeof run);
    // The pin held across the registration also keeps the shared state
    // page live. Recheck the sticky writer bit under surface_lock_ so a
    // CPU lock between the kernel's snapshot and this call wins.
    const bool try_defer = length <= deferred_budget_ && (in[5] & gpulink::kSurfaceBlockDefer) &&
        surface_seeds(b).untouched() && hsm::surface_pages::hole(ram_fd_, ram_size_, ram_offset, length);
    hold.unlock();
    const auto [r, status, deferred] = hsm::surface_pages::register_block(
        {c.context, offset, kSurfaceTotal, offset + kSurfaceRunsFrom, length},
        with_layout ? struct_in : nullptr, try_defer, [&](std::vector<uint8_t> bytes) {
          std::vector<uint8_t> reply;
          const int32_t result = post(std::move(bytes), RGFX_EVT_COMPLETE, &reply, nullptr, gone);
          return hsm::surface_pages::Result{result, status_of(reply)};
        });
    hold.lock();
    if (r != kIOReturnSuccess || status != RGFX_STATUS_OK) {
      if (r == kIOReturnSuccess) {
        // Refused: the device holds nothing of it, and the process copies the surface.
        if (++surfaces_refused_ <= 8)
          say("surface %u: the device refused its pages (status %u): it is copied", surface, status);
        std::lock_guard<std::mutex> blocks(lock_);
        give_block(offset, kSurfaceTaken);
      }
      // (One not answered may be the device's yet: its block is not given out again.)
      surfaces_.erase(surface);
      surface_changed_.notify_all();
      return r == kIOReturnSuccess ? kIOReturnUnsupported : r;
    }
    b.making = false;
    b.deferred = deferred;
    if (deferred) {
      ++deferred_made_;
      if (!(deferred_made_ & (deferred_made_ - 1)))
        say("surface deferred made=%llu attached=%llu", (unsigned long long)deferred_made_,
            (unsigned long long)deferred_attached_);
    }
    b.holds[c.id] = 1;
    RgfxBlockGrant share = {};
    share.header.type = RGFX_CMD_BLOCK_SHARE;
    share.context = c.context;
    share.offset = offset;
    share.size = size;
    post(bytes_of(share));
    surface_changed_.notify_all();
    rp.out[0] = offset, rp.out[1] = size, rp.out[2] = b.serial, rp.out[3] = 1, rp.out[4] = 1;
    rp.map_offset = offset;
    rp.map_size = kSurfaceSpan;
    VERBOSE("surface %u: block %#llx in place, %llu KiB at %#llx%s", surface, (unsigned long long)offset,
            (unsigned long long)(length >> 10), (unsigned long long)ram_offset, with_layout ? "" : ", no layout");
    return kIOReturnSuccess;
  }

  // The kext's selector 8: the client lets go of one ask of the block at `offset`, or with
  // `all` of every one it has. Its last unshares the block; the block's last releases it, the
  // device writing what its cache holds to the pages before it answers.
  // Call only while syncing or releasing, without either host lock.
  // Once sent, consume completion even if the requesting peer exits.
  // The cache and the remaining clients must agree about the pages.
  int32_t attach_pages(uint32_t context, uint64_t offset, uint64_t length) {
    const hsm::surface_pages::Block block{context, offset, kSurfaceTotal, offset + kSurfaceRunsFrom, length};
    std::vector<uint8_t> reply;
    const int32_t r = post(block.packet(hsm::surface_pages::Mode::Attach), RGFX_EVT_COMPLETE, &reply);
    if (r != kIOReturnSuccess) return r;
    return status_of(reply) == RGFX_STATUS_OK ? kIOReturnSuccess : kIOReturnUnsupported;
  }

  struct SurfaceDrain {
    bool closed;
    unsigned freed = 0, shared = 0, failed = 0;
    uint64_t spans = 0;
  };
  int32_t surface_let_go(Client& c, uint64_t offset, bool all, SurfaceDrain* drain = nullptr) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    auto it = std::find_if(surfaces_.begin(), surfaces_.end(), [&](const auto& e) {
      return e.second.offset == offset && !e.second.making && !e.second.releasing;
    });
    if (it == surfaces_.end()) return kIOReturnBadArgument;
    SurfaceBlock& b = it->second;
    auto mine = b.holds.find(c.id);
    if (mine == b.holds.end()) return kIOReturnBadArgument;
    if (!all && --mine->second > 0) return kIOReturnSuccess;
    b.holds.erase(mine);
    if (!b.holds.empty()) {
      if (drain) ++drain->shared;
      // A successful close already revoked the departing context's
      // shares. Other clients keep their own grants and views.
      if (!drain || !drain->closed) {
        RgfxBlockGrant unshare = {};
        unshare.header.type = RGFX_CMD_BLOCK_UNSHARE;
        unshare.context = c.context;
        unshare.offset = b.offset;
        unshare.size = b.size;
        post(bytes_of(unshare));
      }
      store32(region_ + b.offset + kSurfaceClientsAt, static_cast<uint32_t>(b.holds.size()));
      return kIOReturnSuccess;
    }
    b.releasing = true;
    const uint32_t surface = b.surface;
    // The last holder must not race an in-flight attachment or download.
    surface_changed_.wait(hold, [&] { return !b.syncing; });
    if (hsm::surface_pages::needs_attach(b.deferred, true, b.written, !b.writes.empty())) {
      const uint64_t length = b.length;
      hold.unlock();
      const int32_t result = attach_pages(c.context, offset, length);
      hold.lock();
      if (result != kIOReturnSuccess) {
        // Quarantine exactly as on failed BLOCK_RELEASE. Reusing this
        // span before acknowledgement would expose another surface.
        b.failed_release = true;
        b.releasing = false;
        if (drain) ++drain->failed;
        say("surface deferred attach failed on release result=%d", result);
        surface_changed_.notify_all();
        return result;
      }
      b.deferred = false;
      ++deferred_attached_;
    }
    hold.unlock();
    RgfxBlockRelease release = {};
    release.header.type = RGFX_CMD_BLOCK_RELEASE;
    release.context = c.context;
    release.offset = offset;
    release.size = kSurfaceTotal;
    std::vector<uint8_t> reply;
    // As a block's free: the display lets go of the surface it shows where the release waits.
    bool asked = false;
    const auto release_started = std::chrono::steady_clock::now();
    post(bytes_of(release), RGFX_EVT_COMPLETE, &reply, nullptr, [&] {
      if (!asked) asked = present_none("a surface block's release waits", &release, release_started);
      return false;
    });
    hold.lock();
    if (status_of(reply) == RGFX_STATUS_OK) {
      std::lock_guard<std::mutex> blocks(lock_);
      give_block(offset, kSurfaceTaken);
      if (drain) { ++drain->freed; drain->spans += b.length; }
      surfaces_.erase(surface);
    } else {
      // Keep the entry visible to surface_gone. A failed writeback
      // must never be mistaken for an acknowledged release.
      if (drain) ++drain->failed;
      b.failed_release = true;
      say("surface %u: the release of its block at %#llx was answered %u; it stays held", surface,
          (unsigned long long)offset, status_of(reply));
    }
    surface_changed_.notify_all();
    return kIOReturnSuccess;
  }

  // A client's end: every block it holds, let go.
  void surface_let_go_all(Client& c, SurfaceDrain& drain) {
    for (;;) {
      uint64_t offset = 0;
      bool found = false;
      {
        std::unique_lock<std::mutex> hold(surface_lock_);
        for (auto& [id, b] : surfaces_) {
          if (!b.holds.count(c.id)) continue;
          if (b.making || b.releasing) continue;
          offset = b.offset;
          found = true;
          break;
        }
      }
      if (!found) return;
      // An isolated writeback failure is already quarantined. Continue
      // releasing this context's other holds.
      if (surface_let_go(c, offset, true, &drain) == kIOReturnBadArgument) return;
    }
  }

#if defined(__OHOS__) && !defined(NDEBUG)
  // Called with lock_ held. Observe the first unfinished dependency, never
  // advance the completion ring or infer completion from a consumed submit.
  void note_late_writer(uint32_t surface, const std::vector<std::pair<uint64_t, uint64_t>>& writes) {
    for (const auto& [queue, seq] : writes) {
      for (auto& [id, c] : clients_) {
        for (Queue& q : c->queues) {
          if (q.create.obj_id != queue || q.completed >= seq) continue;
          if (q.watched || late_writers_ >= 16) return;
          q.watched = seq;
          ++late_writers_;
          auto* ring = region_ + q.create.complete_offset;
          say("OHOS panel writer pending surface=%u q=%llu wanted=%llu completed=%llu reply=%llu/%llu seen=%llu",
              surface, (unsigned long long)queue, (unsigned long long)seq, (unsigned long long)q.completed,
              (unsigned long long)load64(ring + kProducer), (unsigned long long)load64(ring + kConsumer),
              (unsigned long long)q.last_producer);
          return;
        }
      }
    }
  }
  unsigned late_writers_ = 0;
#endif

  // A CPU's lock of a surface (IOSurface's lock, as its device cache's control function hears
  // of it): the command buffers that write the surface are waited for, the device's copy is
  // written to the pages where one of them wrote it since, and a lock to write moves the
  // surface's CPU generation, which has the device read the pages again at their next use.
  int32_t surface_lock(int fd, uint32_t surface, bool read_only, bool require_ready) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    for (;;) {
      auto it = surfaces_.find(surface);
      if (it == surfaces_.end()) return kIOReturnSuccess;  // no block: the pages are the surface
      SurfaceBlock& b = it->second;
      if (b.failed_release) return kIOReturnAborted;
      if (!b.making && !b.releasing && !b.syncing) break;  // (one lock at a time makes the pages current)
      surface_changed_.wait_for(hold, std::chrono::milliseconds(200));
      if (peer_gone(fd)) return kIOReturnAborted;
    }
    SurfaceBlock& b = surfaces_[surface];
    ++surface_locks_;
    b.syncing = true;
    // The writes named so far, each until its buffer is complete, retired, or its queue gone.
    const std::vector<std::pair<uint64_t, uint64_t>> writes = b.writes;
    const uint64_t serial = b.serial, offset = b.offset;
    const double lock_started = trace_now_ms();
    const bool written = b.written;
    const bool need_attach = hsm::surface_pages::needs_attach(b.deferred, read_only, written, !writes.empty());
    const auto context = b.context;
    const auto length = b.length;
    b.written = false;
    hold.unlock();
    int32_t result = kIOReturnSuccess;
    if (!writes.empty()) {
      // A native panel which has displayed its first frame can keep that
      // frame during a late readback. Return timeout with the dirty bit and
      // all writer dependencies intact so hostlink can process newer frames.
      int budget_ms = 5000;
#if defined(__OHOS__)
      if (require_ready && read_only && bound_surface && panel_presents &&
          panel_presents->load() && panel_surface->load() == bound_surface && !panel_disabled_.load())
        budget_ms = kPresentDrawnMs;
#endif
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(budget_ms);
      std::unique_lock<std::mutex> queues(lock_);
      while (result == kIOReturnSuccess &&
             std::any_of(writes.begin(), writes.end(), [&](const auto& w) { return still_runs(w.first, w.second); })) {
        if (std::chrono::steady_clock::now() >= deadline) {
#if defined(__OHOS__) && !defined(NDEBUG)
          if (require_ready && read_only) note_late_writer(surface, writes);
#endif
          if (++surface_waits_out_ <= 8)
            say("surface %u: CPU lock %s with a GPU write still pending after %d ms",
                surface, require_ready ? "timed out" : "continued", budget_ms);
          if (require_ready) result = kIOReturnTimeout;
          break;
        }
        changed_.wait_until(queues, std::min(deadline,
            std::chrono::steady_clock::now() + std::chrono::milliseconds(100)));
        if (peer_gone(fd)) result = kIOReturnAborted;
      }
    }
    bool attached = false;
    if (need_attach && result == kIOReturnSuccess) {
      result = peer_gone(fd) ? kIOReturnAborted : attach_pages(context, offset, length);
      attached = result == kIOReturnSuccess;
      if (attached && peer_gone(fd)) result = kIOReturnAborted;
    }
    const double waited = trace_now_ms();
    if (written && result == kIOReturnSuccess) {
      RgfxSurfaceDownload download = {};
      download.header.type = RGFX_CMD_SURFACE_DOWNLOAD;
      download.block_offset = offset;
      std::vector<uint8_t> reply;
      result = post(bytes_of(download), RGFX_EVT_COMPLETE, &reply, nullptr, [&] { return peer_gone(fd); });
      if (result == kIOReturnSuccess && status_of(reply) != RGFX_STATUS_OK) {
        if (++surface_downloads_refused_ <= 8)
          say("surface %u: the device's copy was not written to its pages (status %u)", surface, status_of(reply));
        if (require_ready || attached) result = kIOReturnInternalError;
      }
    }
    const double downloaded = trace_now_ms();
#if defined(__OHOS__)
    if (require_ready && read_only && written && result == kIOReturnSuccess &&
        panel_disabled_.load() && downloaded - waited <= kPresentDrawnMs) {
      panel_recovery_.downloaded(std::chrono::steady_clock::now());
    }
#endif
    hold.lock();
    if (require_ready && read_only) {
      ++read_count_;
      read_wait_ += waited - lock_started;
      read_copy_ += downloaded - waited;
      if (downloaded - read_report_ >= 1000) {
        say("OHOS panel readback %u scans writer %.2f ms download %.2f ms each", read_count_,
            read_wait_ / read_count_, read_copy_ / read_count_);
        read_report_ = downloaded;
        read_count_ = 0;
        read_wait_ = read_copy_ = 0;
      }
    }
    auto it = surfaces_.find(surface);
    if (it != surfaces_.end() && it->second.serial == serial) {  // (not another block of the surface's since)
      SurfaceBlock& now = it->second;
      now.syncing = false;
      if (attached) {
        now.deferred = false;
        ++deferred_attached_;
      }
      if (result == kIOReturnSuccess) {
        if (written) ++surface_downloads_;
        // The writes waited for are done with.
        now.writes.erase(std::remove_if(now.writes.begin(), now.writes.end(),
                                        [&](const auto& w) {
                                          return std::find(writes.begin(), writes.end(), w) != writes.end();
                                        }),
                         now.writes.end());
        if (!read_only) {
          ++now.cpu_gen;
          publish_generation(now);
        }
      } else if (written) {
        now.written = true;
      }
    }
    surface_changed_.notify_all();
    return result;
  }

  // A surface is gone from every process: its memory is given out again once no block names
  // it. kIOReturnTimeout where one still does after a while (a holder that has not ended).
  int32_t surface_gone(int fd, uint32_t surface, bool poll) {
    std::unique_lock<std::mutex> hold(surface_lock_);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
    for (;;) {
      const auto it = surfaces_.find(surface);
      if (it == surfaces_.end()) return kIOReturnSuccess;
      if (it->second.failed_release) return kIOReturnAborted;
      if (poll) return kIOReturnTimeout;
      if (std::chrono::steady_clock::now() >= deadline) return kIOReturnTimeout;
      surface_changed_.wait_for(hold, std::chrono::milliseconds(100));
      if (peer_gone(fd)) return kIOReturnAborted;
    }
  }

  // ---- the display's events -------------------------------------------------------------------

  // The display's context and its listen queue, made at the first event a swap names
  // (display_lock_ held).
  bool display_start() {
    if (display_queue_) return true;
    if (display_failed_) return false;
    display_failed_ = true;
    uint64_t offset = 0;
    uint32_t context;
    {
      std::lock_guard<std::mutex> hold(lock_);
      if (!take_block(kDisplayBlock, kPage, &offset)) {
        say("the display: no room for its queue's rings");
        return false;
      }
      context = next_context_;
      next_context_ = next_context_ + 1 < kContextNumberLimit ? next_context_ + 1 : 1;
    }
    RgfxBlockGrant grant = {};
    grant.header.type = RGFX_CMD_BLOCK_GRANT;
    grant.context = context;
    grant.offset = offset;
    grant.size = kDisplayBlock;
    post(bytes_of(grant));
    RgfxQueueCreate open = {};
    open.header.type = RGFX_CMD_QUEUE_CREATE;
    open.obj_id = (static_cast<uint64_t>(context) << RGFX_CONTEXT_OBJ_ID_SHIFT) | 1;
    open.submit_offset = offset;
    open.complete_offset = offset + kDisplayBlock / 2;
    open.submit_data_size = kDisplayRing;
    open.complete_data_size = kDisplayRing;
    open.vector = RGFX_CONTROL_VECTOR;
    // Its ring is taken from before the device has the queue.
    display_consumed_ = load64(region_ + open.complete_offset + kConsumer);
    store32(region_ + open.complete_offset + kArmed, 1);
    display_complete_.store(open.complete_offset);
    std::vector<uint8_t> reply;
    post(bytes_of(open), RGFX_EVT_COMPLETE, &reply);
    if (status_of(reply) != RGFX_STATUS_OK) {
      say("the display: its queue's create was answered %u", status_of(reply));
      display_complete_.store(0);
      return false;
    }
    std::lock_guard<std::mutex> hold(lock_);
    display_context_ = context;
    display_queue_ = open.obj_id;
    display_failed_ = false;
    say("the display holds context %u", context);
    return true;
  }

  // The display's event of the port `name` names, made at the first ask: 0 where the port
  // names no event.
  uint64_t display_event(uint64_t name) {
    std::lock_guard<std::mutex> display(display_lock_);
    {
      std::lock_guard<std::mutex> hold(lock_);
      auto it = events_.find(name);
      if (it == events_.end() || !it->second.exported) return 0;
      if (it->second.display_obj) return it->second.display_obj;
    }
    if (!display_start()) return 0;
    const uint64_t obj = (static_cast<uint64_t>(display_context_) << RGFX_CONTEXT_OBJ_ID_SHIFT) | ++display_ids_;
    {
      // Known before the device has it, so no value of it comes unknown.
      std::lock_guard<std::mutex> hold(lock_);
      events_[name].display_obj = obj;
    }
    std::vector<uint8_t> reply;
    post(bytes_of(rgfxSharedEventImportMessage(obj, name, display_queue_)), RGFX_EVT_SHARED_EVENT_VALUE,
         &reply);
    RgfxSharedEventValue answer = {};
    if (reply.size() >= sizeof answer) memcpy(&answer, reply.data(), sizeof answer);
    std::lock_guard<std::mutex> hold(lock_);
    EventPort& e = events_[name];
    if (reply.size() < sizeof answer || answer.status != RGFX_STATUS_OK) {
      say("the display: no event of port %llu (status %u)", (unsigned long long)name, answer.status);
      e.display_obj = 0;
      return 0;
    }
    if (e.value < answer.value) e.value = answer.value;
    VERBOSE("the display: event %#llx of port %llu, at %llu", (unsigned long long)obj,
            (unsigned long long)name, (unsigned long long)answer.value);
    return obj;
  }

  int32_t display_wait(int fd, uint64_t name, uint64_t value, uint64_t timeout_ms, uint64_t* now) {
    if (!display_event(name)) return kIOReturnNotReady;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    std::unique_lock<std::mutex> hold(lock_);
    for (;;) {
      auto it = events_.find(name);
      if (it == events_.end()) return kIOReturnAborted;
      *now = it->second.value;
      if (*now >= value) return kIOReturnSuccess;
      if (std::chrono::steady_clock::now() >= deadline) return kIOReturnTimeout;
      changed_.wait_until(hold, std::min(deadline, std::chrono::steady_clock::now() +
                                                       std::chrono::milliseconds(200)));
      if (peer_gone(fd)) return kIOReturnAborted;
    }
  }

  int32_t display_signal(uint64_t name, uint64_t value) {
    const uint64_t obj = display_event(name);
    if (!obj) return kIOReturnNotReady;
    RgfxSharedEventSetValue set = {};
    set.header.type = RGFX_CMD_SHARED_EVENT_SET_VALUE;
    set.obj_id = obj;
    set.value = value;
    post(bytes_of(set));
    std::lock_guard<std::mutex> hold(lock_);
    auto it = events_.find(name);
    if (it != events_.end() && it->second.value < value) it->second.value = value;
    changed_.notify_all();
    return kIOReturnSuccess;
  }

  // A swap's surface to the screen: the device draws its own picture of the IOSurface into
  // the window (the image reader's), whose images go to the app. The device answers once it
  // shows it, which nothing here waits for; a surface it refused (it holds no texture of it:
  // one the CPU drew) is not asked for again until another was shown, and goes the caller's way.
  // Surface 0 is none: the display lets go of the one it showed.
  //
  // `*copied` is 1 where the window's picture of the surface is in one of its images as this
  // returns: the library drew it (its copy on the GPU is queued, ahead of whatever is committed
  // from here on), so the display needs the surface no more. Presents come one at a time (the
  // swaps' thread of the compositor's process), each after the picture of the one before, so an
  // image that comes after this present's post is this present's.
#if defined(__OHOS__)
  bool panel_has_video_ = false;  // protected by present_lock_
  unsigned video_samples_ = 0, video_sparse_ = 0;
#ifndef NDEBUG
  uint32_t video_frames_ = 0;
  double video_ms_ = 0;
#endif
#endif
  int32_t present(uint32_t surface, uint64_t* copied, [[maybe_unused]] uint64_t* panel,
                  [[maybe_unused]] const uint64_t* video) {
    *copied = 0;
#if defined(__OHOS__)
    const bool retain = video && !video[2] && !video[7] && !video[8] && (video[12] & 1);
    if (video && (!ram_base_ || !rvg_ohos_video || (!retain && !mac_video::valid(video, ram_size_))))
      return kIOReturnBadArgument;
    // Startup load can delay several replies in a row. Keep readback
    // active until the release and every old request have been retired.
    // Probe only with a fresh swap on the original native window.
    const bool probing = panel_disabled_.load();
    bool ready = true;
    if (probing) {
      std::lock_guard<std::mutex> hold(present_lock_);
      ready = panel_recovery_.ready(std::chrono::steady_clock::now(), presents_.empty());
      if (!ready && surface && bound_surface && panel_surface->load() == bound_surface &&
          panel_recovery_.probe_after_download(std::chrono::steady_clock::now(), presents_.empty())) {
        ready = true;
        say("OHOS panel probe after download surface=%u", surface);
      }
#ifndef NDEBUG
      if (surface && (++panel_checks_ == 1 || ready || (panel_checks_ & (panel_checks_-1)) == 0))
        say("OHOS panel probe surface=%u checks=%u outstanding=%zu ready=%d",
            surface, panel_checks_, presents_.size(), int(ready));
#endif
    }
    if (!bound_surface || panel_surface->load() != bound_surface || !surface || !ready) {
      if (rvg_ohos_video) rvg_ohos_video(nullptr, mac_video::rgba, nullptr);
      if (!surface || (bound_surface && panel_surface->load() != bound_surface)) present_none(nullptr);
      return kIOReturnUnsupported;
    }
    const auto started = trace_now_ms();
    const auto before = rvg_ohos_presented();
    const auto sample = [] { return rvg_ohos_draw_progress ? rvg_ohos_draw_progress() : 0ull; };
    const auto initial = sample();
    const auto ticket = [] { return rvg_ohos_draw_ticket ? rvg_ohos_draw_ticket() : 0ull; };
    const auto issued = ticket() >> 1;
    const int budget_ms = 160;
    int effective_budget_ms = budget_ms;
    bool answered;
    double posted, serviced;
#ifndef NDEBUG
    static const bool trace_frames = getenv("MINE_PANEL_FRAMES") != nullptr;
    uint64_t frame_seq=0;
    double before_post=0;
    double video_report = 0;
    uint32_t video_count = 0;
#endif
    {
      std::unique_lock hold(present_lock_);
      if (presents_.size() >= 3) return kIOReturnUnsupported;
      // A late response (or a concurrent release) must not acknowledge this frame.
      panel_accepted_ = false;
      // Avoid touching the overlay mutex on ordinary desktop presents.
      if (rvg_ohos_video && (video || panel_has_video_)) {
        panel_has_video_ = video != nullptr;
        const mac_video::Source input{video && !retain ? ram_base_ + video[1] : nullptr, video};
        if (input.pixels) {
          // The metadata has passed valid() and present_lock_ serializes
          // writers. Count uploads, not callbacks or retained images.
          video_sparse_ += mac_video::sparse(input);
          if (++video_samples_ == 120) {
            say("OHOS panel nv12 samples=%u sparse=%u", video_samples_, video_sparse_);
            video_samples_ = 0;
            video_sparse_ = 0;
          }
        }
#ifndef NDEBUG
        const auto video_start = input.pixels ? trace_now_ms() : 0;
#endif
        rvg_ohos_video(video, mac_video::rgba, reinterpret_cast<const uint8_t*>(&input));
#ifndef NDEBUG
        if (input.pixels) {
          video_ms_ += trace_now_ms() - video_start;
          if (++video_frames_ == 1 || (video_frames_ - 1) % 30 == 0) {
            video_count = video_frames_;
            video_report = video_ms_ / (video_count == 1 ? 1 : 30);
            video_ms_ = 0;
          }
        }
#endif
      }
#ifndef NDEBUG
      if (trace_frames) before_post=trace_now_ms();
#endif
      const auto id = panel_sequence_ = post_present(surface);
#ifndef NDEBUG
      frame_seq=id;
#endif
      posted = trace_now_ms();
      const auto waiting = std::chrono::steady_clock::now();
      const auto deadline = waiting + std::chrono::milliseconds(budget_ms);
      const auto complete = [&] { return presents_.find(id) == presents_.end(); };
      bool saw_compile = false;
      if (!panel_done_.wait_until(hold, waiting + std::chrono::milliseconds(40), complete)) {
        saw_compile = rvg_ohos_compiling && rvg_ohos_compiling() > 0;
        // Never hold present_lock_ across a device callback. The service
        // thread must be able to retire this exact ID during the recheck.
        hold.unlock();
        panel_progress(id, true);
        hold.lock();
      }
      answered = panel_done_.wait_until(hold, deadline, complete) &&
                 id == panel_sequence_ && panel_accepted_;
      if (!answered && !complete() && rvg_ohos_compiling && (saw_compile || rvg_ohos_compiling() > 0)) {
        // Device-wide activity is only a hint to wait. A compile may have
        // ended between the progress check and the normal deadline. Only
        // this request's accepted reply and a real swap can avoid readback.
        constexpr int kCompileGraceMs = 450;
        const auto max_deadline = waiting + std::chrono::milliseconds(kCompileGraceMs);
        idroid::mac_gpu::wait_for_compile_reply(
            max_deadline, [] { return std::chrono::steady_clock::now(); },
            [] { return rvg_ohos_compiling() > 0; },
            [&](auto until) { return panel_done_.wait_until(hold, until, complete); });
        answered = complete() && id == panel_sequence_ && panel_accepted_;
        if (answered) {
          effective_budget_ms = kCompileGraceMs;
          say("OHOS panel compile grace surface %u wait %.1f ms", surface, trace_now_ms() - started);
        }
      }
      serviced = answered ? panel_answer_at_ : posted;
      if (!answered && !complete()) {
        hold.unlock();
        panel_progress(id, false);
      }
    }
#ifndef NDEBUG
    if (video_count)
      say("OHOS video upload total %u last %ux%u prepare %.3f ms", video_count,
          (unsigned)video[7], (unsigned)video[8], video_report);
#endif
    // Reims tracks the texture's own writers. Only skip the CPU copy after
    // both a successful present answer and a swapchain image were observed.
    const double ack_ms = trace_now_ms() - started;
    const auto at_reply = sample();
    // A fresh terminal empty draw has no swap to wait for. Keep the
    // normal count check and the same readback and ownership rules.
    const auto result = ticket();
    const bool exhausted = answered && (result & 1) && (result >> 1) > issued;
    // Keep the full control-ring deadline. After a positive reply the
    // draw can use at most the usual display grace (three 60 Hz periods).
    // A missed swap still follows the conservative readback/release path.
    const double remaining = std::min<double>(effective_budget_ms - ack_ms, kPresentDrawnMs);
    const uint32_t grace = answered && !exhausted && remaining > 0 ? static_cast<uint32_t>(remaining) : 0;
    // A final empty draw can also arrive after the reply. The new wait
    // observes it under the same condition variable as a successful swap.
    const uint64_t shown = grace && rvg_ohos_wait_draw && rvg_ohos_draw_ticket
        ? rvg_ohos_wait_draw(before, issued, grace)
        : rvg_ohos_wait_presented(before, grace);
    const double elapsed = trace_now_ms() - started;
#ifndef NDEBUG
    if (trace_frames) {
      const bool valid=answered && shown!=before && bound_surface==panel_surface->load();
      say("OHOS frame host seq=%llu swap=%llu start=%.0f issue=%.0f post=%.0f reply=%.0f resume=%.0f end=%.0f valid=%d",
          (unsigned long long)frame_seq,(unsigned long long)shown,started*1000,
          (before_post-started)*1000,(posted-started)*1000,(serviced-started)*1000,
          ack_ms*1000,elapsed*1000,int(valid));
    }
#endif
    if (!answered || shown == before || bound_surface != panel_surface->load()) {
      say("OHOS panel fallback surface %u ack %d shown %llu wait %.1f ms budget %d ack_time %.2f", surface, answered,
          (unsigned long long)shown, elapsed, effective_budget_ms, ack_ms);
      if (rvg_ohos_draw_progress) {
        const auto last = sample();
        const auto delta = [&](unsigned shift, unsigned mask) {
          return unsigned((last >> shift) - (initial >> shift)) & mask;
        };
        const auto final_draw = ticket();
        const bool late = !exhausted && grace && rvg_ohos_wait_draw && (final_draw & 1)
            && (final_draw >> 1) > issued;
        say("OHOS panel draw shown %llu requests %u draws %u retry %u empty %u phase %u/%u/%u terminal %d sites %u/%u",
            (unsigned long long)shown, delta(0, 65535), delta(16, 65535), delta(32, 255), delta(40, 255),
            unsigned((initial >> 48) & 255), unsigned((at_reply >> 48) & 255), unsigned((last >> 48) & 255),
            exhausted ? 1 : late ? 2 : 0, unsigned(last >> 60), unsigned((last >> 56) & 15));
      }
      if (const unsigned delay = panel_recovery_.missed(std::chrono::steady_clock::now())) {
        say("OHOS panel readback retry_in_ms=%u after surface %u", delay, surface);
#ifndef NDEBUG
        panel_checks_ = 0;
#endif
        panel_disabled_ = true;
        present_none("OHOS display unavailable");
      }
      return kIOReturnUnsupported;
    }
    // Only a completed window draw owns a separate swapchain image.
    // Keep conservative release ordering on the first frame after a timeout.
    if (panel_recovery_.completed()) *copied = 1;
    if (probing) {
      panel_disabled_.store(false);
      say("OHOS panel recovered surface %u swap %llu", surface, (unsigned long long)shown);
    }
    if (panel) {
      // Durations come from one host clock. The counter identifies the observed
      // swapchain progress, not a RenderService fence or a physical scanout.
      auto ns = [](double ms) { return static_cast<uint64_t>(std::max(0., ms) * 1e6); };
      panel[0] = ns(posted - started);
      panel[1] = ns(serviced - posted);
      panel[2] = ns(ack_ms - (serviced - started));
      panel[3] = ns(elapsed - ack_ms);
      panel[4] = shown;
    }
    panel_presents->store(shown);
    ++panel_frames_;
    panel_ms_ += elapsed;
    panel_ack_ms_ += ack_ms;
    panel_post_ms_ += posted - started;
    panel_service_ms_ += serviced - posted;
    panel_max_swap_ms_ = std::max(panel_max_swap_ms_, elapsed - ack_ms);
    panel_over_frame_ += elapsed > 1000.0 / 60.0;
    panel_over_120_ += elapsed > 1000.0 / 120.0;
    if (trace_now_ms() - panel_report_ >= 1000) {
      say("OHOS panel direct %llu presents total %llu wait %.2f ms each ack %.2f swap %.2f ms max_swap %.2f over_frame %u post %.2f service %.2f resume %.2f over_120 %u",
          (unsigned long long)panel_frames_, (unsigned long long)shown, panel_ms_ / panel_frames_,
          panel_ack_ms_ / panel_frames_, (panel_ms_ - panel_ack_ms_) / panel_frames_,
          panel_max_swap_ms_, panel_over_frame_, panel_post_ms_ / panel_frames_,
          panel_service_ms_ / panel_frames_, (panel_ack_ms_ - panel_post_ms_ - panel_service_ms_) / panel_frames_,
          panel_over_120_);
      panel_post_ms_ = panel_service_ms_ = 0;
      panel_max_swap_ms_ = 0;
      panel_over_frame_ = 0;
      panel_over_120_ = 0;
      panel_ack_ms_ = 0;
      panel_report_ = trace_now_ms();
      panel_frames_ = 0;
      panel_ms_ = 0;
    }
    return kIOReturnSuccess;
#else
    if (!display_out_) return kIOReturnUnsupported;
    if (surface == 0 || !display_out_->showing()) {
      present_none(surface == 0 ? nullptr : "the app shows nothing");
      return surface == 0 ? kIOReturnSuccess : kIOReturnUnsupported;
    }
    uint64_t before;
    {
      std::lock_guard<std::mutex> hold(present_lock_);
      if (surface == refused_surface_) return kIOReturnUnsupported;
      before = display_out_->drawn();
      post_present(surface);
      display_out_->note_presented();
    }
    if (display_out_->wait_drawn(before, kPresentDrawnMs)) *copied = 1;
    else if (++presents_not_drawn_ <= 10 || presents_not_drawn_ % 256 == 0)
      say("the display: no picture of surface %u's present after %d ms (%llu so far)", surface, kPresentDrawnMs,
          (unsigned long long)presents_not_drawn_.load());
    return kIOReturnSuccess;
#endif
  }

  // The display shows no surface, where it showed one. `why` for the log, null for none.
  bool present_none(const char* why, const RgfxBlockRelease* release = nullptr,
                    std::chrono::steady_clock::time_point started = {}) {
    std::lock_guard<std::mutex> hold(present_lock_);
    if (!shown_surface_) return false;
#if defined(__OHOS__)
    // The control ring wakes all its waiters on unrelated completions. A
    // release of other storage must not unseat an in-flight IOSurface on
    // each such wake. Keep the original escape on any slow dependency.
    if (release && shown_block_known_) {
      const bool separate = disjoint_blocks(release->offset, release->size, shown_block_, kSurfaceTotal);
      if (separate && std::chrono::steady_clock::now() - started < std::chrono::milliseconds(kPresentDrawnMs)) {
        if (++panel_release_skips_ <= 3 || panel_release_skips_ % 256 == 0)
          say("OHOS panel release unrelated wake %llu", (unsigned long long)panel_release_skips_);
        return false;
      }
      if (++panel_release_clears_ <= 6 || panel_release_clears_ % 128 == 0)
        say("OHOS panel release clear %llu separate %d", (unsigned long long)panel_release_clears_, separate);
    }
#else
    (void)release;
    (void)started;
#endif
    if (why) VERBOSE("the display lets go of surface %u: %s", shown_surface_, why);
    post_present(0);
    return true;
  }

#if defined(__OHOS__)
  // The consumer may have become idle after the original post. Do not
  // enqueue another present, touch the cursors, or synthesize a reply.
  static constexpr bool unobserved_completion(uint64_t producer, uint64_t consumer, uint64_t seen, uint64_t cap) {
    return producer != seen && producer != consumer && producer - consumer <= cap;
  }

  static constexpr unsigned panel_wakes(uint64_t sent, uint64_t read, uint32_t idle,
                                        uint64_t replies, uint64_t consumed, uint64_t cap) {
    const auto pending = [cap](uint64_t producer, uint64_t consumer) {
      return producer != consumer && producer - consumer <= cap;
    };
    return (control_notify(sent, read, idle, cap) ? 1u : 0u) |
           (pending(replies, consumed) ? 2u : 0u);
  }

  void panel_progress(uint64_t id, bool retry, uint32_t op = 0, unsigned misses = 0) {
    const auto submitted = load64(ring0_submit() + kProducer);
    const auto taken = load64(ring0_submit() + kConsumer);
    const auto idle = load32(ring0_submit() + kConsumerIdle);
    const auto answered = load64(ring0_complete() + kProducer);
    const auto consumed = load64(ring0_complete() + kConsumer);
    const auto armed = load32(ring0_complete() + kArmed);
    const auto action = retry ? panel_wakes(submitted, taken, idle, answered, consumed,
                                            RGFX_CONTROL_RING_DATA_SIZE) : 0u;
    if (action & 2u) raise(this, RGFX_CONTROL_VECTOR);
    bool rung = false;
    if (action & 1u) {
      std::unique_lock posting(post_lock_, std::try_to_lock);
      if (posting && load64(ring0_submit() + kConsumer) == taken &&
          control_notify(produced_, taken, load32(ring0_submit() + kConsumerIdle),
                         RGFX_CONTROL_RING_DATA_SIZE)) {
        write_reg(RGFX_REG_DOORBELL, RGFX_CONTROL_RING_ID);
        rung = true;
      }
    }
    if (misses) {
      if (!(misses & (misses - 1)))
        say("OHOS panel control waiting id %llu type %u checks %u submit %llu/%llu idle %u reply %llu/%llu armed %u wake %u bell %d",
            (unsigned long long)id, op, misses, (unsigned long long)submitted, (unsigned long long)taken,
            idle, (unsigned long long)answered, (unsigned long long)consumed, armed, action, rung);
      return;
    }
    if (!retry || action || idle > RGFX_CONSUMER_WALKING || ++panel_slow_ <= 3 || panel_slow_ % 128 == 0)
      say("OHOS panel control id %llu retry %d submit %llu/%llu idle %u reply %llu/%llu armed %u wake %u bell %d",
          (unsigned long long)id, retry, (unsigned long long)submitted, (unsigned long long)taken, idle,
          (unsigned long long)answered, (unsigned long long)consumed, armed, action, rung);
  }

  static constexpr bool disjoint_blocks(uint64_t a, uint64_t na, uint64_t b, uint64_t nb) {
    // Valid device spans, including adjacent blocks. Treat empty or
    // malformed spans conservatively and avoid end-address overflow.
    if (!na || !nb || na - 1 > UINT64_MAX - a || nb - 1 > UINT64_MAX - b) return false;
    return a < b ? b - a >= na : a - b >= nb;
  }
#endif

  uint64_t post_present(uint32_t surface) {  // present_lock_ held
    struct {
      RgfxPresentSurface show;
      RgfxPresentSurfaceGen gen;
    } message = {};
    static_assert(offsetof(decltype(message), gen) == RGFX_PRESENT_SURFACE_GEN_OFFSET, "the generation follows");
    message.show.header.type = RGFX_CMD_PRESENT_SURFACE;
    message.show.iosurface_id = surface;
    message.show.transaction_id = ++present_ids_;
    // A surface in place is shown as of its CPU generation: the device reads its pages first
    // where a CPU wrote them since it last did.
    bool cached = false;
#if defined(__OHOS__)
    shown_block_known_ = false;
#endif
    if (surface) {
      std::lock_guard<std::mutex> hold(surface_lock_);
      auto it = surfaces_.find(surface);
      if (it != surfaces_.end() && !it->second.making && !it->second.releasing) {
        cached = true;
        message.gen.cpu_gen = it->second.cpu_gen;
#if defined(__OHOS__)
        shown_block_ = it->second.offset;
        shown_block_known_ = true;
#endif
      }
    }
    std::vector<uint8_t> bytes(cached ? sizeof message : sizeof message.show);
    memcpy(bytes.data(), &message, bytes.size());
    uint64_t seqno = 0;
    post(std::move(bytes), 0, nullptr, &seqno, [] { return false; }, true);
    presents_[seqno] = surface;
#if defined(__OHOS__) && !defined(NDEBUG)
    if (present_ids_ <= 16 || panel_disabled_.load())
      say("OHOS panel request id=%llu surface=%u outstanding=%zu", (unsigned long long)seqno,
          surface, presents_.size());
#endif
    shown_surface_ = surface;
    return seqno;
  }

  // The control ring's answer `seqno`, where it is a present's (the service thread).
  bool present_answered(uint64_t seqno, const std::vector<uint8_t>& bytes) {
#if defined(__OHOS__)
    const bool candidate = (present_candidates_.load(std::memory_order_acquire) & present_bit(seqno)) != 0;
#ifndef NDEBUG
    // Owned only by the service thread. Count candidates, not successful draws.
    static const bool trace = getenv("MINE_PANEL_FRAMES") != nullptr;
    if (trace) {
      ++control_answers_;
      if (!candidate) ++unrelated_answers_;
      if ((control_answers_ & 1023) == 0)
        say("OHOS control answers=%llu skipped_present_lock=%llu",
            (unsigned long long)control_answers_, (unsigned long long)unrelated_answers_);
    }
#endif
    if (!candidate) return false;
#endif
    const uint32_t status = status_of(bytes);
    std::lock_guard<std::mutex> hold(present_lock_);
    auto it = presents_.find(seqno);
    if (it == presents_.end()) return false;
    if (status == RGFX_STATUS_OK) {
      refused_surface_ = 0;
    } else {
      refused_surface_ = it->second;
      if (++presents_refused_ <= 10 || presents_refused_ % 256 == 0)
        say("the display: the present of surface %u was answered %u (%u so far)", it->second, status,
            presents_refused_);
    }
#if defined(__OHOS__) && !defined(NDEBUG)
    if (present_ids_ <= 16 || panel_disabled_.load())
      say("OHOS panel answer id=%llu surface=%u remaining=%zu status=%u",
          (unsigned long long)seqno, it->second, presents_.size()-1, status);
#endif
    presents_.erase(it);
#if defined(__OHOS__)
    // A different outstanding ID may have the same low six bits.
    uint64_t remaining = 0;
    for (const auto& item : presents_) remaining |= present_bit(item.first);
    present_candidates_.store(remaining, std::memory_order_release);
    if (seqno == panel_sequence_) {
      panel_accepted_ = status == RGFX_STATUS_OK;
      panel_answer_at_ = trace_now_ms();
      panel_done_.notify_one();
    }
#endif
    return true;
  }

  // Whether a LIBRARY_FROM_REGION message is its library's last chunk, the one the device
  // answers.
  static bool last_library_chunk(const uint8_t* message, uint64_t size) {
    RgfxLibraryFromRegion chunk;
    if (size < sizeof chunk) return false;
    memcpy(&chunk, message, sizeof chunk);
    const uint64_t end = chunk.chunk_offset + chunk.byte_length;
    return end < chunk.chunk_offset || end >= chunk.total_length;
  }

  static bool send_packet(int fd, const std::vector<uint8_t>& bytes, int pass_fd) {
    iovec iov = {const_cast<uint8_t*>(bytes.data()), bytes.size()};
    msghdr msg = {};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))] = {};
    if (pass_fd >= 0) {
      msg.msg_control = control;
      msg.msg_controllen = sizeof control;
      cmsghdr* cm = CMSG_FIRSTHDR(&msg);
      cm->cmsg_level = SOL_SOCKET;
      cm->cmsg_type = SCM_RIGHTS;
      cm->cmsg_len = CMSG_LEN(sizeof(int));
      memcpy(CMSG_DATA(cm), &pass_fd, sizeof(int));
    }
    ssize_t n;
    do n = sendmsg(fd, &msg, MSG_NOSIGNAL);
    while (n < 0 && errno == EINTR);
    return n == static_cast<ssize_t>(bytes.size());
  }

  RvgGraphicsDevice* device_ = nullptr;
  volatile uint8_t* region_ = nullptr;
  uint64_t size_ = 0;
  int region_fd_ = -1;
  uint64_t features_ = 0, taken_ = 0;
  uint32_t features_ext_ = 0;

  std::mutex irq_lock_;  // raised_
  std::condition_variable irq_changed_;
  uint64_t raised_ = 0;
  std::thread service_;
  uint64_t consumed_ = 0;  // the control completion ring's count (the service thread's)

  std::mutex post_lock_;  // the control ring's producer side
  uint64_t control_offset_ = RGFX_CONTROL_SUBMIT_OFFSET;
  bool control_guard_changed_ = false;
  bool control_anomaly_ = false;
  uint64_t control_at_ = 0;
  std::mutex trace_lock_;  // --trace: the three below
  std::map<uint64_t, std::pair<uint32_t, uint32_t>> sizes_;           // a texture's width and height
  std::unordered_map<uint64_t, std::string> names_;  // a compute pipeline's function, by its object
  std::unordered_map<uint64_t, uint32_t> formats_;   // a texture's pixel format
  std::unordered_map<uint64_t, char> kinds_;         // how a texture was made (note_texture)
  std::unordered_map<uint64_t, uint64_t> where_;     // a heap's or a buffer's place in the region
  std::unordered_map<std::string, int> shown_;       // how often a kernel's uniforms were printed
  std::map<std::pair<uint64_t, uint64_t>, std::string> posted_text_;  // (queue, seqno): what a buffer holds
  uint64_t trace_base_ns_ = 0;
  // The batched submits this host offers the bundle (--no-batch: none), kRgfxKextFeature bits.
  const uint64_t batch_features_ = g_batch ? kRgfxKextFeatureSubmitBatch | kRgfxKextFeatureQueuePublish : 0;
  uint64_t produced_ = 0;
  uint64_t seqno_ = 0;

  std::mutex lock_;  // all below, and every Client
  std::condition_variable changed_;
  std::map<uint64_t, Waiter> waiters_;
  std::map<uint64_t, std::unique_ptr<Client>> clients_;
  uint64_t client_ids_ = 0;
  RgfxContextSlots slots_ = kRgfxContextSlotsEmpty;
  uint32_t context_units_ = kRgfxContextOldSpanUnits;
  uint32_t next_context_ = 1;
  const void* id_owners_[RGFX_RESOURCE_ID_SMALL_CHUNKS] = {};
  std::map<uint64_t, uint64_t> free_;  // region offset -> bytes, no two adjacent
  std::map<uint64_t, EventPort> events_;  // the shared events' ports, by name
  uint64_t event_names_ = 0;              // the last name given
  uint32_t display_context_ = 0;
  uint64_t display_queue_ = 0;  // its listen queue's id, 0 before the display's start

  std::mutex display_lock_;  // the display's start, its events' making, and a port's end
  bool display_failed_ = false;
  uint64_t display_ids_ = 1;  // the last id given in its context; 1 is its queue
  std::atomic<uint64_t> display_complete_{0};  // its completion ring's offset, 0 for none
  uint64_t display_consumed_ = 0;              // the service thread's count of that ring

  uint8_t* ram_base_ = nullptr;  // same mapping the device uses for the surface pages
  int ram_fd_ = -1;        // the surface RAM's file
  uint32_t surface_row_alignment_ = 0;
  uint64_t ram_size_ = 0;  // its bytes, 0 for none
  bool surfaces_in_place_ = false;
  uint64_t deferred_budget_ = 0;
  uint64_t deferred_made_ = 0, deferred_attached_ = 0; // under surface_lock_
  std::mutex surface_lock_;  // all below; before lock_, and held over no wait for the device
  std::condition_variable surface_changed_;
  std::map<uint32_t, SurfaceBlock> surfaces_;  // by IOSurfaceID
  uint64_t surface_serials_ = 0;
  unsigned read_count_ = 0;
  double read_report_ = 0, read_wait_ = 0, read_copy_ = 0;
  uint64_t surface_locks_ = 0, surface_downloads_ = 0;
  uint32_t surfaces_refused_ = 0, surface_downloads_refused_ = 0, surface_waits_out_ = 0;

  DisplayOut* display_out_ = nullptr;  // --display: where presented surfaces go
  static constexpr int kPresentDrawnMs = 50;  // how long a present waits for its picture
  std::atomic<uint64_t> presents_not_drawn_{0};
  std::mutex present_lock_;  // all below; held over a present's post, and under no other lock
#if defined(__OHOS__)
  // The service thread can rule out unrelated completions without
  // waiting for video preparation. All writers hold present_lock_.
  static constexpr uint64_t present_bit(uint64_t id) { return uint64_t{1} << (id & 63); }
  std::atomic<uint64_t> present_candidates_{0};
#ifndef NDEBUG
  unsigned panel_checks_ = 0;
  uint64_t control_answers_ = 0, unrelated_answers_ = 0;
#endif
  std::condition_variable panel_done_;
  uint64_t shown_block_ = 0, panel_release_skips_ = 0, panel_release_clears_ = 0;
  bool shown_block_known_ = false;
  uint64_t panel_sequence_ = 0, panel_frames_ = 0;
  idroid::mac_gpu::PanelRecovery panel_recovery_;
  unsigned panel_over_frame_ = 0, panel_over_120_ = 0;
  double panel_max_swap_ms_ = 0;
  // The service thread stamps the matching answer under present_lock_.
  double panel_answer_at_ = 0, panel_post_ms_ = 0, panel_service_ms_ = 0;
  std::atomic<bool> panel_disabled_{false};
  unsigned panel_slow_ = 0;
  bool panel_accepted_ = false;
  double panel_report_ = 0, panel_ms_ = 0, panel_ack_ms_ = 0;
#endif
  uint32_t present_ids_ = 0;
  std::map<uint64_t, uint32_t> presents_;  // the presents not yet answered: seqno -> surface
  uint32_t refused_surface_ = 0;
  uint32_t shown_surface_ = 0;  // the last asked for, 0 for none
  uint32_t presents_refused_ = 0;
};

}  // namespace

#if defined(__OHOS__)
static std::atomic<Host*> g_ohos_host{nullptr};

extern "C" __attribute__((visibility("default"))) void idroid_gpu_session_idle() {
  if (Host* host = g_ohos_host.load(std::memory_order_acquire)) {
    host->session_idle();
  }
}

extern "C" __attribute__((visibility("default"))) int idroid_gpu_host_main(
    int argc, char** argv, void (*ready)()) {
#else
int main(int argc, char** argv) {
#endif
  int arg = 1;
  const char* relay = nullptr;
  uint32_t mode_width = 1170, mode_height = 2532;
  uint64_t surface_ram_mib = 1024;
  for (; arg < argc && argv[arg][0] == '-'; arg++) {
    if (!strcmp(argv[arg], "-v")) {
      g_verbose = true;
    } else if (!strcmp(argv[arg], "--display") && arg + 1 < argc) {
      relay = argv[++arg];
    } else if (!strcmp(argv[arg], "--mode") && arg + 1 < argc &&
               sscanf(argv[arg + 1], "%ux%u", &mode_width, &mode_height) == 2) {
      arg++;
    } else if (!strcmp(argv[arg], "--surface-ram") && arg + 1 < argc) {
      surface_ram_mib = strtoull(argv[++arg], nullptr, 0);
    } else if (!strcmp(argv[arg], "--trace")) {
      g_trace = g_verbose = true;
    } else if (!strcmp(argv[arg], "--trace-draws")) {
      g_trace_draws = g_trace = g_verbose = true;
    } else if (!strcmp(argv[arg], "--env") && arg + 1 < argc) {
      // NAME=VALUE, set before the library is loaded: its own switches, for a boot's own run.
      char* pair = strdup(argv[++arg]);
      char* value = strchr(pair, '=');
      if (!value) {
        fprintf(stderr, "gpu-host: --env takes NAME=VALUE\n");
        return 2;
      }
      *value = 0;
      setenv(pair, value + 1, 1);
      free(pair);
    } else if (!strcmp(argv[arg], "--no-batch")) {
      g_batch = false;
    } else {
      break;
    }
  }
  if (argc - arg != 1) {
    fprintf(stderr,
            "usage: gpu-host [-v] [--trace|--trace-draws] [--display RELAY [--mode WxH]] [--surface-ram MiB] [--no-batch] SOCKET\n"
            "  SOCKET           \"@name\" is a socket in the abstract namespace\n"
            "  --surface-ram N  the IOSurfaces' memory, which the GPU uses in place: N MiB (1024; 0: none,\n"
            "                   every surface is copied)\n"
            "  --trace          -v, and a line for each command buffer the GPU completed: when it ran, how\n"
            "                   long, its encoders, each render pass's first colour, load, store and draws\n"
            "  --trace-draws    --trace, and in each render pass the fragment function of every pipeline\n"
            "                   it sets, with the draws made with it, its scissors and its fragment\n"
            "                   textures; every texture with the low bits of its object\n"
            "  --env NAME=VALUE the environment variable, set before the library is loaded\n"
            "  --no-batch       the bundle's creates and destroys one a call, not held and sent together\n"
            "  --display RELAY  the panel's pictures go to the app as the GPU's buffers; RELAY is the\n"
            "                   command that runs the display link's relay as the app's user\n");
    return 2;
  }
  const char* path = argv[arg];
#if !defined(__OHOS__)
  signal(SIGPIPE, SIG_IGN);
#endif
  sockaddr_un addr = {};
  addr.sun_family = AF_UNIX;
  const size_t len = strlen(path);
  if (len == 0 || len >= sizeof addr.sun_path) {
    say("a socket name of %zu bytes", len);
    return 2;
  }
  memcpy(addr.sun_path, path, len);
  socklen_t addr_len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + len);
  if (path[0] == '@')
    addr.sun_path[0] = 0;
  else
    unlink(path);
  int listener = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
  if (listener < 0 || bind(listener, reinterpret_cast<sockaddr*>(&addr), addr_len) != 0 ||
      listen(listener, 64) != 0) {
    say("cannot listen on %s: %s", path, strerror(errno));
    if (listener >= 0) close(listener);
    return 1;
  }
  static Host host;
#if defined(__OHOS__)
  rvg_ohos_set_log([](const uint8_t* message, size_t size) {
    // Dedicated targets only. No driver messages, device IDs or paths.
    const auto text = std::string_view(reinterpret_cast<const char*>(message), size);
    // Events::gpu reduces bounded texture diagnostics to fixed labels before
    // queueing. Do not pass general pipeline or driver logs to the sink.
    const bool texture = size < 512 && (
        text.starts_with("INFO reims_vgpu::pipeline: direct texture remap ") ||
        text.starts_with("INFO reims_vgpu::pipeline: render surface refused (") ||
        text.starts_with("INFO reims_vgpu::pipeline: render pipeline refused (") ||
        text.starts_with("INFO reims_vgpu::pipeline: render command refused ("));
    if (panel_event && (texture || (size < 220 && (text.starts_with("INFO reims_vgpu::pipeline: create graphics=") ||
        text.starts_with("INFO reims_vgpu::pipeline: cache bytes=") ||
        text.starts_with("INFO reims_vgpu::pipeline: cache saved bytes=") ||
        text.starts_with("INFO reims_vgpu::pipeline: large ") ||
        text.starts_with("INFO reims_vgpu::startup: ") ||
        text.starts_with("INFO reims_vgpu_vulkan::rt_swapchain: OHOS swapchain "))))) {
      const std::string line(text);
      panel_event(line.c_str());
    }
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "IHarmony", "%{public}.*s",
                 static_cast<int>(size), reinterpret_cast<const char*>(message));
  });
  if (relay || !host.start(nullptr, surface_ram_mib << 20)) {
    close(listener);
    if (path[0] != '@') unlink(path);
    return 1;
  }
  g_ohos_host.store(&host, std::memory_order_release);
  ready();
#else
  // SIGUSR1 (the rings) and SIGUSR2 (the threads) are taken by one thread that waits for them
  // (blocked in every other, from here).
  sigset_t dump_set;
  sigemptyset(&dump_set);
  sigaddset(&dump_set, SIGUSR1);
  sigaddset(&dump_set, SIGUSR2);
  pthread_sigmask(SIG_BLOCK, &dump_set, nullptr);
  threads::install();
  static DisplayOut display(say);
  if (relay && !display.start(mode_width, mode_height, relay)) relay = nullptr;
  if (!host.start(relay ? &display : nullptr, surface_ram_mib << 20)) return 1;
  std::thread([dump_set] {
    for (int sig;;)
      if (sigwait(&dump_set, &sig) == 0) {
        if (sig == SIGUSR2) threads::dump_all();
        else host.dump();
      }
  }).detach();
#endif
#if defined(__OHOS__)
  // Workers and the Host have session lifetime. A new short-lived
  // surface file connection never inherits a previous client's context.
  static idroid::mac_gpu::Workers workers([](int fd) { host.serve(fd); });
  unsigned failures=0;
#endif
  say("listening on %s", path);
  for (;;) {
    int fd = accept4(listener, nullptr, nullptr, SOCK_CLOEXEC);
    if (fd < 0) {
      if (errno == EINTR) continue;
#if defined(__OHOS__)
      const int error=errno;
      if (error==ECONNABORTED) continue;
      if (error==EMFILE || error==ENFILE || error==ENOMEM || error==ENOBUFS) {
        if (!(failures++ % 64)) say("OHOS GPU accept deferred errno=%d",error);
        usleep(20000);
        continue;
      }
#endif
      say("accept: %s", strerror(errno));
      close(listener);
      if (path[0] != '@') unlink(path);
      return 1;
    }
#if defined(__OHOS__)
    const int rc=workers.submit(fd);
    if (rc) {
      if (!(failures++ % 64)) say("OHOS GPU worker unavailable errno=%d",rc);
      usleep(20000);
    } else failures=0;
#ifndef NDEBUG
    const auto stats=workers.counts();
    if (stats.accepted==1 || !(stats.accepted%128) || (rc && failures==1))
      say("OHOS GPU workers accepted=%u spawned=%u reused=%u failed=%u live=%u peak=%u waiting=%u",
          stats.accepted,stats.spawned,stats.reused,stats.failed,stats.live,stats.peak,stats.waiting);
#endif
#else
    std::thread([fd] { host.serve(fd); }).detach();
#endif
  }
}
