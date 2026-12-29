// SPDX-License-Identifier: GPL-3.0-or-later
// Real IOSurface methods, traps, files, shared allocator, fork and client exit.
// Stand-ins for the ARM64 VM, task identity and GPU owner only.
#include <cassert>
#include <barrier>
#include <chrono>
#include <filesystem>
#include <thread>
#include <sys/wait.h>
#include "guest_context.h"
#include "iosurface.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
namespace ipc {
int task = 1;
int current_task() { return task; }
uint32_t kobject_port(mig::Kobj, uint64_t) { return 77; }
mig::Kobj kobject_of(uint32_t, uint64_t*, bool) { std::abort(); }
}
namespace vm {
uint64_t g_heap_start, g_heap_end;
uint64_t allocate(uint64_t len, uint64_t, uint64_t) {
  void* p = mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(p != MAP_FAILED);
  return reinterpret_cast<uint64_t>(p);
}
void release(uint64_t start, uint64_t len) { assert(!munmap(reinterpret_cast<void*>(start), len)); }
}
namespace gpu {
int ram = -1;
bool busy = false;
bool surface_ram(int* fd, uint64_t* bytes) {
  if (ram < 0) return false;
  *bytes = 1u << 20;
  *fd = dup(ram);
  return *fd >= 0;
}
std::barrier<>* gpu_wait;
bool gpu_ready = true;
bool surface_lock(uint32_t, bool reading, bool ready) {
  if (gpu_wait) {
    assert(reading && ready);
    gpu_wait->arrive_and_wait();
    gpu_wait->arrive_and_wait();
  }
  return gpu_ready;
}
bool surface_refill() { return true; }
uint32_t surface_alignment() { return 64; }
bool surface_gone(uint32_t, bool, bool* wait) { *wait = busy; return !busy; }
}
}

namespace idroid::iosurface {
using Bytes = std::vector<uint8_t>;
template<class T> static T get(const void* p, size_t off) {
  T x;
  memcpy(&x, static_cast<const uint8_t*>(p) + off, sizeof x);
  return x;
}
static std::string args(uint32_t id, const std::string& key = "") {
  std::string s(12, 0);
  memcpy(s.data(), &id, 4);
  return s + key + '\0';
}
static std::string wire(uint32_t id, std::initializer_list<uint32_t> body) {
  std::string s = args(id).substr(0, 12);
  s.append(reinterpret_cast<const char*>(body.begin()), body.size() * 4);
  return s;
}
static std::string pair(uint32_t id, char key, uint32_t value) {
  return wire(id, {0xd3, 0x82000002, 0x04000020, value, 0, 0x88000002, uint32_t(key)});
}
static int32_t values(uint32_t op, const std::string& in, Bytes& out) {
  std::vector<uint64_t> scalar;
  return method(op, {}, in, nullptr, scalar, out);
}
static uint64_t call(uint32_t op, uint32_t id, uint64_t opt = 0, uint64_t seed = 0) {
  uint64_t p[] = {id, opt, seed};
  return trap(op, p);
}
static int32_t bulk(uint32_t id, uint64_t mask, uint64_t bytes = 132) {
  std::string b(160, 0);
  for (int i = 0; i < 132; ++i) b[i] = static_cast<char>(i + 1);
  memcpy(b.data() + 0x88, &bytes, 8);
  memcpy(b.data() + 0x90, &mask, 8);
  memcpy(b.data() + 0x98, &id, 4);
  Bytes out;
  return values(27, b, out);
}
static uint32_t create(uint8_t*& state) {
  Props p{.width = 32, .height = 16};
  std::vector<uint64_t> scalar;
  Bytes out;
  assert(!method(0, {}, "", &p, scalar, out));
  state = reinterpret_cast<uint8_t*>(get<uint64_t>(out.data(), 8));
  return get<uint32_t>(out.data(), 0x18);
}
static void uses() {
  uint8_t* state;
  const auto id = create(state);
  auto& all = *reinterpret_cast<std::atomic<uint64_t>*>(state+kStUseCount);
  constexpr uint64_t high = 1ull << 32;
  assert(!all && !call(0,id,1) && all==high);
  assert(!call(1,id,0) && !call(0,id,2) && all==high);
  assert(!call(1,id,1) && !all);
  all = UINT32_MAX;
  assert(!call(0,id,0) && all==UINT32_MAX);
  assert(!call(1,id,0) && all==UINT32_MAX);
  all = 0;
  assert(!call(0,id,0) && !call(0,id,1) && all==high+1);

  auto child = [&](bool release) {
    const pid_t pid = fork_clients(2, [] { return fork(); });
    assert(pid >= 0);
    if (!pid) {
      shm::reset_after_fork();
      ipc::task=2;
      reset_after_fork();
      assert(!call(1,id,1) && !call(1,id,0)); // cannot consume the parent's counts
      assert(!call(0,id,0) && !call(0,id,1) && !call(0,id,1));
      if (release) assert(!call(5,id));
      _exit(0);
    }
    int status;
    assert(waitpid(pid,&status,0)==pid && !status);
    ClientExit dead;
    dead.take(2,true);
  };
  child(true);
  assert(all==high+1);
  child(false);
  assert(all==high+1);
  // Reuse task 2 before the session poll drains its prior row.
  ClientExit::collect(true);
  child(false);
  assert(all==3*high+2);
  child(false);
  assert(all==5*high+3 && g->queued==2);
  ClientExit::collect(false);
  assert(all==high+1 && !g->queued && find(id)->refs==1);
  std::thread writers[4];
  for (unsigned i=0; i<4; ++i) writers[i]=std::thread([&,i] {
    for (int j=0; j<128; ++j) {
      assert(!call(0,id,i%2));
      assert(!call(1,id,i%2));
    }
  });
  for (auto& w:writers) w.join();
  assert(all==high+1);
  Bytes reply;
  assert(!lookup(id,reply));
  assert(!call(5,id) && all==high+1);
  {
    StatePin pin(id);
    assert(!pin.error && !call(5,id));
    assert(!all && call(0,id,0)==uint32_t(kIOReturnNotFound));
    assert(find(id)->refs==1);
  }
  assert(!find(id) && g_local.empty());
  puts("PASS IOSurface category counters, 4 fork exits, deferred slot reuse, saturation, 512 concurrent pairs and pinned last release");
}

static void exercise(bool ram) {
  uint8_t* st;
  const uint32_t id = create(st);
  auto* b = st + 0x34;
  auto seed = [&] { return get<uint32_t>(st, 0x20); };
  auto size = [&] { return get<uint32_t>(st, 0x28); };
  Bytes out(32, 0xff);
  assert(!seed() && !size() && !g->value_bytes);
  assert(!values(10, args(id, "missing"), out) && out.empty());
  assert(values(27, std::string(159, 0), out) == kIOReturnBadArgument);
  assert(bulk(id, ~0ull, 133) == kIOReturnBadArgument);
  assert(!bulk(id, 1ull << 11, 87) && !b[64] && !size());
  assert(!bulk(id, ~0ull) && size() == 8 && seed() == 3);
  assert(!values(10, args(id), out) && out.size() == 20 && get<uint32_t>(out.data(), 16) == 0x81000000);
  assert(!g->value_bytes && b[131] == 132 && !b[103]);
  assert(!values(9, pair(id, 'a', 42), out) && out.size() == 4 && seed() == 5);
  assert(!call(8, id));
  for (int i = 0; i < 132; ++i) assert(b[i] == ((i >= 58 && i <= 60) || i == 103 ? 0 : i + 1));
  assert(!call(9, id, (1ull << 14) | (1ull << 21)) && !b[100] && !b[130] && !b[131] && b[101] == 102);
  assert(seed() == 5 && !values(10, args(id, "a"), out) && get<uint64_t>(out.data(), 20) == 42);
  // SetValues dictionary references the string that was serialized for the previous key.
  assert(!values(9, wire(id, {0xd3, 0x81000002, 0x08000002, 'b', 0x09000002, 'Z',
                               0x08000002, 'c', 0x8c000002}), out));
  assert(!values(10, args(id, "c"), out) && out.size() == 24 && out[20] == 'Z');
  assert(!values(10, args(id), out) && out.size() == 12 + size() && seed() == 7);
  assert(values(9, wire(id, {0xd3, 0x82000002, 0x0c000000, 0x88000002, 'a'}), out) == kIOReturnBadArgument);
  assert(values(9, wire(id, {0xd3, 0x82000002, 0x0affffff}), out) == kIOReturnBadArgument && seed() == 7);
  std::vector<uint64_t> query(3, 42);
  assert(!method(58, {id, 1, 2, 3, 4}, "", nullptr, query, out) && query == std::vector<uint64_t>(3));
  assert(method(58, {id}, "", nullptr, query, out) == kIOReturnBadArgument);
  assert(!call(0, id) && !call(1, id) && !call(1, id) && !get<uint64_t>(st, 0x18));
  assert(!call(2, id) && !call(3, id));
  uint64_t begin, end;
  assert(write_seeds(id, &begin, &end) && begin && begin == end);
  assert(call(2, id, 1, 1) == uint32_t(kIOReturnBadArgument));
  assert(!values(11, args(id, "b"), out) && !values(10, args(id, "b"), out) && out.empty());
  // A failed commit cannot destroy the last successfully published dictionary.
  const auto total = g->value_bytes;
  g->value_bytes = kSessionValues;
  assert(values(9, pair(id, 'd', 9), out) == kIOReturnNoMemory && seed() == 9);
  g->value_bytes = total;
  assert(!values(10, args(id, "d"), out) && out.empty());
  // Exercise independent writers and a real fork. Only live client refs transfer.
  {
    StatePin pin(id);
    assert(!pin.error);
    const pid_t child = fork_clients(2, [] { return fork(); });
    assert(child >= 0);
    if (!child) {
      shm::reset_after_fork();
      ipc::task = 2;
      reset_after_fork();
      assert(!g_local[0].pins && g_local[0].refs == 1);
      for (int i = 0; i < 80; ++i) assert(!values(9, pair(id, 'x', i), out));
      assert(!call(5, id));
      assert(call(8, id) == uint32_t(kIOReturnNotFound));
      assert(!values(9, pair(id, 'y', 91), out)); // state-page fallback
      StatePin abandoned(id);
      assert(!abandoned.error);
      _exit(0);  // task exits with an operation in flight
    }
    for (int i = 0; i < 80; ++i) assert(!values(9, pair(id, 'z', i), out));
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    { ClientExit dead; dead.take(2, true); }
    assert(find(id)->refs == 2 && seed() == 9 + 2 * 161);
    for (auto key : {"x", "y", "z"}) {
      assert(!values(10, args(id, key), out));
      assert(get<uint64_t>(out.data(), 20) == (key[0] == 'y' ? 91 : 79));
    }
  }
  assert(!values(11, args(id), out) && !size() && !g->value_bytes);
  assert(!values(9, pair(id, 'm', 113), out));
  if (ram) {
    GpuPages pages(id, reinterpret_cast<uint64_t>(st) + kStatePage, 16);
    assert(pages && pages.length >= 16);
    gpu::busy = true;
  }
  {
    StatePin pin(id);
    std::thread release([&] { assert(!call(5, id)); });
    release.join();
    assert(call(5, id) == uint32_t(kIOReturnNotFound));
    assert(pin.view.addr == reinterpret_cast<uint64_t>(st) && seed() && find(id)->refs == 1);
  }
  assert(!g->value_bytes && !find(id) && g_local.empty());
  assert(values(10, args(id), out) == kIOReturnNotFound);
  if (ram) {
    assert(g->pending == 1 && g->occupied == 1);
    gpu::busy = false;
    retry_pixels();
    assert(!g->pending && !g->occupied);
    const auto fresh = create(st);
    assert(!seed() && !size() && !st[kStBulk] && !call(5, fresh));
  }
}

static void blocked_bulk() {
  uint8_t* st;
  const auto id = create(st);
  auto& lock = value_lock(id);
  lock.lock();
  std::thread writer([&] { assert(!bulk(id, ~0ull)); });
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  for (;;) {
    {
      std::lock_guard<std::mutex> held(g_local_lock);
      if (g_local.at(0).pins) break;
    }
    assert(std::chrono::steady_clock::now() < deadline);
    std::this_thread::yield();
  }
  assert(!call(5, id));
  assert(find(id) && find(id)->refs == 1 && !st[kStBulk]);
  assert(call(0, id) == uint32_t(kIOReturnNotFound));
  lock.unlock();
  writer.join();
  assert(!find(id) && g_local.empty() && !g->occupied && !g->pending);
}

static void registration() {
  uint8_t* st;
  const auto id = create(st);
  const auto base = uintptr_t(st) + kStatePage;
  assert(!GpuPages(id, base + 1, 16) && !GpuPages(id, base, UINT64_MAX));
  assert(find(id)->refs == 1 && !g_local.at(0).pins && !find(id)->on_gpu);
  {
    GpuPages pages(id, base, 16);
    assert(pages && pages.offset == find(id)->ram_at + kStatePage && pages.may_defer);
    std::thread drop([&] { assert(!call(5, id)); });
    drop.join();
    assert(find(id)->refs == 1 && g_local.at(0).pins == 1 && !g_local.at(0).refs);
    assert(!GpuPages(id, base, 16) && !cpu_reads(id));
    // The host has not answered. Even a new allocation cannot reuse the pages.
    uint8_t* other;
    const auto next = create(other);
    assert(find(next)->ram_at != find(id)->ram_at && !call(5, next));
    assert(get<uint32_t>(st, kStOnGpu) == 1);
    gpu::busy = true;
  }
  assert(!find(id) && g_local.empty() && g->pending == 1 && g->occupied == 1);
  gpu::busy = false;
  retry_pixels();
  assert(!g->occupied && !g->pending);
}

static void write_registration() {
  static_assert(gpulink::surface_cache_flags(0,true)==0);
  static_assert(gpulink::surface_cache_flags(~0ull,false)==1);
  static_assert(gpulink::surface_cache_flags(1,true)==3);
  for (int before : {0,1}) {
    uint8_t* st;
    const auto id=create(st);
    const auto base=uintptr_t(st)+kStatePage;
    const gpulink::SurfaceSeeds state{st};
    assert(state.untouched());
    assert(!call(2,id,1) && !call(3,id,1) && state.untouched());
    if (before) assert(!call(2,id) && !call(3,id));
    {
      GpuPages pages(id,base,16);
      assert(pages && pages.may_defer==!before);
      if (!before) {
        // Even an unfinished registration has published kStOnGpu.
        // A failed attachment cannot grant a write lock or bump seeds.
        gpu::gpu_ready=false;
        const auto started=state.started();
        assert(call(2,id)==uint32_t(kIOReturnNotReady));
        assert(state.started()==started && !state.untouched());
        gpu::gpu_ready=true;
        assert(!call(2,id) && !call(3,id));
      }
      GpuPages again(id,base,16);
      assert(again && !again.may_defer && !state.untouched());
    }
    assert(!call(5,id) && !find(id) && !g->occupied && !g->pending);
  }
  puts("PASS IOSurface CPU writes before and during GPU registration, failed attach and recycled pages");
}

static void reading(bool success) {
  uint8_t* st;
  const auto id = create(st);
  assert(GpuPages(id, uintptr_t(st) + kStatePage, 16));
  std::barrier wait(2);
  gpu::gpu_ready = success;
  gpu::gpu_wait = &wait;
  std::thread reader([&] { assert(cpu_reads(id, true) == success); });
  wait.arrive_and_wait();
  assert(!call(5, id));
  assert(find(id) && find(id)->refs == 1 && g_local.at(0).pins == 1);
  assert(call(5, id) == uint32_t(kIOReturnNotFound));
  wait.arrive_and_wait();
  reader.join();
  gpu::gpu_wait = nullptr;
  gpu::gpu_ready = true;
  assert(!find(id) && g_local.empty() && !g->occupied && !g->pending);
}
}  // namespace idroid::iosurface

int main() {
  using namespace idroid;
  char root[] = "/tmp/hsm-surface-XXXXXX";
  assert(mkdtemp(root));
  path::set_shm_parent(root);
  shm::init();
  iosurface::init();
  iosurface::uses();
  iosurface::exercise(false);
  iosurface::blocked_bulk();
  gpu::ram = memfd_create("test-surface", MFD_CLOEXEC);
  assert(gpu::ram >= 0 && !ftruncate(gpu::ram, 1 << 20));
  iosurface::uses();
  iosurface::exercise(true);
  iosurface::write_registration();
  for (int i=0; i<32; ++i) {
    iosurface::blocked_bulk();
    iosurface::registration();
    iosurface::reading(true);
    iosurface::reading(false);
  }
  puts("PASS IOSurface 129 final releases, bulk wait, GPU registration, busy retry, CPU read success and failure");
  close(gpu::ram);
  assert(std::filesystem::is_empty(path::shm_dir()));
  assert(!rmdir(path::shm_dir()) && !rmdir(root));
}
