// SPDX-License-Identifier: GPL-3.0-or-later
// Use the actual MIG parser, reply encoder, memory protections and copying
// routines on Linux. No guest context switch or foreign task is required.
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include "guest_context.h"
#include "mig.cpp"
#include "memobj.cpp"

namespace idroid::ipc {
int current_task() { return 7; }
int32_t pid_of_task(int t) { assert(t == 9); return -1; }
}
namespace idroid::proc {
int32_t host_pid_of(int32_t pid) { assert(pid == -1); return -1; }
int host_pids(int32_t*, int) { std::abort(); }
}

int main() {
  using namespace idroid;
  using namespace idroid::mig;
  constexpr size_t span = 8u << 20, page = 16384;
  constexpr int rw = PROT_READ | PROT_WRITE;
  auto* p = static_cast<uint8_t*>(mmap(nullptr, span*2, rw, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(p != MAP_FAILED);
  const auto lo = vm::g_heap_start = reinterpret_cast<uint64_t>(p);
  const auto end = vm::g_heap_end = lo + 2*span;
  auto* dst = p + span;
  for (size_t i=0; i<span; ++i) p[i] = uint8_t(i * 13 + 1);
  uint32_t wire[1024]{};
  auto* out = reinterpret_cast<uint8_t*>(wire);
  auto call = [&](ReadBuffer& memory, uint32_t id, uint64_t addr, uint64_t len, uint64_t target,
                  int kr=0, Kobj kind=Kobj::kTask, int task=7, int truncate=0) {
    const bool ool = id == 4804;
    uint64_t data[] = {1ull<<32, addr, len, target};
    Request q{19, uint32_t((ool ? 48 : 56)-truncate), 3, 5, 0, id, reinterpret_cast<uint8_t*>(data)};
    q.kobj_data = task;
    assert(parse(q));
    memset(wire, 0x5a, sizeof wire);
    Reply reply(q, out, sizeof wire);
    const auto n = read_memory(kind, q, reply, memory, out, sizeof wire);
    assert(wire[5] == id+100 && wire[1] == n && wire[3] == 5 && wire[n/4+1] == 8);
    if (kr || !ool) {
      assert(n == (kr ? 36u : 44u) && int32_t(wire[8]) == kr);
      if (!kr) assert(wire[9] == len && !wire[10]);
      return static_cast<uint8_t*>(nullptr);
    }
    assert(n == 56 && (wire[0] >> 31) && wire[6] == 1 && wire[10] == len && wire[13] == len);
    uint8_t* bytes;
    memcpy(&bytes, out + 28, sizeof bytes);
    assert(!memcmp(bytes, reinterpret_cast<void*>(addr), len));
    return bytes;
  };
  for (unsigned round=0; round<8; ++round) {
    uint8_t* mapping;
    {
      ReadBuffer memory;
      mapping = call(memory, 4804, lo, span, 0);
      p[0] ^= 1;
      assert(mapping[0] != p[0]);
      p[0] ^= 1;
    }
    unsigned char vec;
    assert(mincore(mapping, 4096, &vec) == -1 && errno == ENOMEM);
    for (auto size : {24, 4032, 4033}) {
      ReadBuffer small;
      auto* at = call(small, 4804, lo, size, 0);
      assert((at == out+64) == (size <= 4032));
    }
  }
  for (uint32_t id : {3809, 4808}) {
    auto run = [&](uint64_t from, uint64_t size, uint64_t to, int kr=0, Kobj kind=Kobj::kTask,
                   int task=7, int truncate=0) {
      ReadBuffer s;
      call(s, id, from, size, to, kr, kind, task, truncate);
    };
    run(0, 0, 0);
    run(lo, span, lo+span);
    assert(!memcmp(dst, p, span));
    run(lo+span, page*2, lo+span+71);
    assert(!memcmp(dst+71, p, page*2));
    run(lo+span+71, page*2, lo+span);
    assert(!memcmp(dst, p, page*2));
    memset(dst, 0xa5, page*2);
    run(lo-1, 8, lo+span, 1);
    run(end-1, 2, lo+span, 1);
    run(lo, 8, UINT64_MAX-3, 1);
    run(lo, (64u<<20)+1, lo+span, 4);
    run(lo, 32, lo+span, 4, Kobj::kTaskStats);
    run(lo, 32, lo+span, 4, Kobj::kTask, 9);
    run(lo, 32, lo+span, -304, Kobj::kTask, 7, 4);
    assert(!mprotect(p+page, page, PROT_NONE));
    run(lo, 2*page, lo+span, 1);
    assert(!mprotect(p+page, page, rw));
    assert(!mprotect(dst+page, page, PROT_READ));
    run(lo, 2*page, lo+span, 2);
    run(lo, 1, lo+span+page, 2);
    assert(!mprotect(dst+page, page, rw));
    for (unsigned i=0; i<page*2; ++i) assert(dst[i] == 0xa5);
  }
  assert(!memobj::vm_copy(lo+11, page+3, lo+span+5));
  assert(!memcmp(dst+5, p+11, page+3));
  assert(!munmap(p, 2*span));
  puts("PASS VM transfers 4804, 3809 and 4808, 8 released 8 MiB replies, inline boundary, overlap, short source and protected destination");
}
