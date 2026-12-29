// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise real make_shareable and its write-fault retry decision without
// installing a signal handler in the host test runner.
#include <array>
#include <barrier>
#include <cassert>
#include <cstdio>
#include <sys/mman.h>
#include <thread>
#include "vm.h"
#include "memobj.h"

namespace idroid::memobj {
bool prepare_write(uint64_t,uint64_t) { return false; }
}

int main() {
  using namespace idroid::vm;
  constexpr int rw=PROT_READ|PROT_WRITE;
  auto* mem=static_cast<uint8_t*>(mmap(nullptr,kPage*3,rw,MAP_PRIVATE|MAP_ANONYMOUS,-1,0));
  assert(mem!=MAP_FAILED);
  const auto base=round_up(reinterpret_cast<uint64_t>(mem));
  auto* bytes=reinterpret_cast<uint8_t*>(base);
  bytes[0]=42;
  assert(!write_held(base));
  assert(make_shareable(base,kPage,rw) && bytes[0]==42);
  assert(!write_held(base-1) && !write_held(base+kPage));
  assert(write_held(base));
  unsigned extra=0;
  for (unsigned i=0;i<1000;++i) extra+=write_held(base+i);
  printf("extra retries after one release: %u\n",extra);
  fflush(stdout);
  assert(!extra);
  // The first delayed fault is independent on every writer. A new sharing
  // operation must grant each writer one new retry on the same address.
  constexpr unsigned rounds=32;
  std::array<std::thread,8> writers;
  std::barrier phase(writers.size()+1);
  for (auto& writer:writers) writer=std::thread([&] {
    for (unsigned i=0;i<rounds;++i) {
      phase.arrive_and_wait();
      assert(write_held(base+13) && !write_held(base+13) && !write_held(base+kPage-1));
      phase.arrive_and_wait();
    }
  });
  for (unsigned i=0;i<rounds;++i) {
    bytes[13]=i;
    assert(make_shareable(base,kPage,rw) && bytes[13]==i);
    phase.arrive_and_wait();
    assert(write_held(base) && !write_held(base));
    phase.arrive_and_wait();
  }
  for (auto& writer:writers) writer.join();
  reset_protection_lock();
  assert(!write_held(base));
  assert(!munmap(mem,kPage*3));
  puts("PASS shareable VM fault retry, 32 remaps, 8 concurrent writers, repeat faults and reset");
}
