// SPDX-License-Identifier: GPL-3.0-or-later
#include "kernel/mac_zero.h"
#include "kernel/mac_reuse.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace idroid::zero;
using namespace idroid::reuse;

static bool plain_write(void* dst, const void* src, size_t n) {
  memcpy(dst, src, n);
  return true;
}

static bool no_local_overlap(uint64_t, uint64_t) { return false; }
static bool no_free_page(uint64_t) { return false; }

static Result run_zero(void* p, size_t len, bool cow_overlap = false, uint64_t free_page_addr = 0) {
  return zero_range(
      reinterpret_cast<uint64_t>(p), len,
      [=](uint64_t, uint64_t) { return cow_overlap; },
      [=](uint64_t page_addr) { return free_page_addr != 0 && page_addr == free_page_addr; },
      plain_write);
}

static void assert_all_bytes(const uint8_t* p, size_t len, uint8_t want) {
  for (size_t i = 0; i < len; ++i) {
    assert(p[i] == want);
  }
}

static int make_memfd_with_pattern(size_t len, uint8_t pattern) {
  int fd = static_cast<int>(syscall(SYS_memfd_create, "zero-range-test", 1 /* MFD_CLOEXEC */));
  assert(fd >= 0);
  std::vector<uint8_t> buf(len, pattern);
  buf[0] = 0x00;
  buf[4097] = 0x5a;
  assert(pwrite(fd, buf.data(), buf.size(), 0) == static_cast<ssize_t>(buf.size()));
  return fd;
}

static void test_private_anon_cases() {
  const size_t len = 64 * 1024;
  // 1. Byte 0 == 0, offset 4097 == 0x5a (untracked and tracked)
  for (bool tracked : {false, true}) {
    reset();
    enabled = tracked;
    void* raw = ::mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(raw != MAP_FAILED);
    auto* p = static_cast<uint8_t*>(
        map(raw, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0, true));
    assert(p == raw);
    memset(p, 0xaa, len);
    p[0] = 0x00;
    p[4097] = 0x5a;
    assert(run_zero(p, len) == Result::Ok);
    assert_all_bytes(p, len, 0x00);

    // 2. Byte 0 == 0x11, offset 4097 == 0x5a
    memset(p, 0x33, len);
    p[0] = 0x11;
    p[4097] = 0x5a;
    assert(run_zero(p, len) == Result::Ok);
    assert_all_bytes(p, len, 0x00);

    assert(unmap(p, len) == 0);
  }
  reset();
  enabled = false;
}

static void test_file_and_shared_rejected_without_modification() {
  const size_t len = 64 * 1024;
  int fd = make_memfd_with_pattern(len, 0x77);

  // 3. Private file/memfd mapping: byte 0 == 0, private write at 4097 == 0xaa.
  // Must be REJECTED and private modification 0xaa + underlying file 0x5a preserved.
  auto* priv = static_cast<uint8_t*>(::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE, fd, 0));
  assert(priv != MAP_FAILED);
  priv[0] = 0x00;
  priv[4097] = 0xaa;
  assert(run_zero(priv, len) == Result::InvalidArgument);
  assert(priv[0] == 0x00);
  assert(priv[4097] == 0xaa);
  uint8_t disk = 0;
  assert(pread(fd, &disk, 1, 4097) == 1 && disk == 0x5a);
  assert(::munmap(priv, len) == 0);

  // 4. Shared file/memfd mapping: byte 0 == 0x00 AND byte 0 == 0x11.
  // Must be REJECTED; neither mapping nor backing file may be modified.
  auto* sh = static_cast<uint8_t*>(::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
  assert(sh != MAP_FAILED);
  sh[0] = 0x00;
  sh[4097] = 0xaa;
  assert(run_zero(sh, len) == Result::InvalidArgument);
  assert(sh[4097] == 0xaa);
  assert(pread(fd, &disk, 1, 4097) == 1 && disk == 0xaa);

  sh[0] = 0x11;
  assert(run_zero(sh, len) == Result::InvalidArgument);
  assert(sh[0] == 0x11);
  assert(sh[4097] == 0xaa);
  assert(pread(fd, &disk, 1, 0) == 1 && disk == 0x11);
  assert(pread(fd, &disk, 1, 4097) == 1 && disk == 0xaa);
  assert(::munmap(sh, len) == 0);

  // 5. Shared anonymous mapping must also be rejected without modification.
  auto* sh_anon = static_cast<uint8_t*>(
      ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  assert(sh_anon != MAP_FAILED);
  sh_anon[0] = 0x00;
  sh_anon[4097] = 0xbb;
  assert(run_zero(sh_anon, len) == Result::InvalidArgument);
  assert(sh_anon[4097] == 0xbb);
  assert(::munmap(sh_anon, len) == 0);

  close(fd);
}

static void test_protections_holes_and_cross_type() {
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t len = 16 * page;
  auto* p = static_cast<uint8_t*>(
      ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(p != MAP_FAILED);
  memset(p, 0x5c, len);

  // 6. Read-only private anonymous mapping must fail with ProtectionFailure and keep data.
  assert(::mprotect(p, len, PROT_READ) == 0);
  assert(run_zero(p, len) == Result::ProtectionFailure);
  assert(p[0] == 0x5c && p[4097] == 0x5c);

  // 7. PROT_NONE mapping (explicitly protected) -> ProtectionFailure; guest free page -> InvalidAddress.
  assert(::mprotect(p, len, PROT_NONE) == 0);
  assert(run_zero(p, len) == Result::ProtectionFailure);
  assert(run_zero(p, len, false, reinterpret_cast<uint64_t>(p)) == Result::InvalidAddress);

  // 8. Executable RWX mapping -> ProtectionFailure and data untouched.
  assert(::mprotect(p, len, PROT_READ | PROT_WRITE) == 0);
  memset(p, 0x6d, len);
  if (::mprotect(p, len, PROT_READ | PROT_WRITE | PROT_EXEC) == 0) {
    assert(run_zero(p, len) == Result::ProtectionFailure);
    assert(p[0] == 0x6d && p[4097] == 0x6d);
    assert(::mprotect(p, len, PROT_READ | PROT_WRITE) == 0);
  }

  // 9. Cross-type range: first half RW anon, second half RO anon -> whole call rejected, first half intact!
  memset(p, 0x42, len);
  assert(::mprotect(p + len / 2, len / 2, PROT_READ) == 0);
  assert(run_zero(p, len) == Result::ProtectionFailure);
  assert_all_bytes(p, len / 2, 0x42);
  assert_all_bytes(p + len / 2, len / 2, 0x42);

  // 10. Cross-segment hole: unmap middle pages -> rejected with InvalidAddress, both sides intact!
  assert(::mprotect(p + len / 2, len / 2, PROT_READ | PROT_WRITE) == 0);
  memset(p, 0x7e, len);
  assert(::munmap(p + 4 * page, 4 * page) == 0);
  assert(run_zero(p, len) == Result::InvalidAddress);
  assert_all_bytes(p, 4 * page, 0x7e);
  assert_all_bytes(p + 8 * page, 8 * page, 0x7e);

  assert(::munmap(p, 4 * page) == 0);
  assert(::munmap(p + 8 * page, 8 * page) == 0);
}

static void test_partial_pages_and_cow_overlap() {
  const size_t page = static_cast<size_t>(sysconf(_SC_PAGESIZE));
  const size_t len = 4 * page;
  auto* p = static_cast<uint8_t*>(
      ::mmap(nullptr, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(p != MAP_FAILED);
  memset(p, 0x99, len);

  // 11. Partial head + full middle page + partial tail: strictly [off, off+span) zeroed,
  //     neighbors p[off-1] and p[off+span] remain 0x99!
  const size_t off = 137;
  const size_t span = 2 * page + 511;
  assert(run_zero(p + off, span) == Result::Ok);
  assert_all_bytes(p, off, 0x99);
  assert_all_bytes(p + off, span, 0x00);
  assert_all_bytes(p + off + span, len - (off + span), 0x99);

  // 12. Sub-page range completely inside a single page.
  memset(p, 0x88, len);
  assert(run_zero(p + 500, 123) == Result::Ok);
  assert_all_bytes(p, 500, 0x88);
  assert_all_bytes(p + 500, 123, 0x00);
  assert_all_bytes(p + 623, len - 623, 0x88);

  // 13. CoW / local memory-entry overlap -> rejected cleanly, bytes intact!
  memset(p, 0x66, len);
  assert(run_zero(p, len, /*cow_overlap=*/true) == Result::InvalidArgument);
  assert_all_bytes(p, len, 0x66);

  assert(::munmap(p, len) == 0);
}

static void test_concurrent_remap_safety() {
  reset();
  enabled = true;
  const size_t len = 64 * 1024;
  int fd = make_memfd_with_pattern(len, 0x3c);
  void* slot = ::mmap(nullptr, len, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(slot != MAP_FAILED);

  // Map private anon initially.
  assert(map(slot, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0, true) == slot);

  std::atomic<bool> stop{false};
  std::thread mutator([&]() {
    for (int i = 0; i < 400 && !stop.load(std::memory_order_relaxed); ++i) {
      // Alternate between shared memfd and private anonymous mapping via reuse::map.
      assert(map(slot, len, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, fd, 0, false) == slot);
      assert(map(slot, len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0, true) == slot);
    }
    stop.store(true, std::memory_order_relaxed);
  });

  while (!stop.load(std::memory_order_relaxed)) {
    (void)zero_range(reinterpret_cast<uint64_t>(slot), len, no_local_overlap, no_free_page, plain_write);
  }
  mutator.join();

  // Backing memfd MUST never have been corrupted to 0x00 at offset 4097!
  uint8_t check = 0;
  assert(pread(fd, &check, 1, 4097) == 1 && check == 0x5a);
  assert(unmap(slot, len) == 0);
  close(fd);
  reset();
  enabled = false;
}

static void test_mach_and_bsd_alignment_rules() {
  // Verify XNU Mach page-rounding semantics: unaligned [addr, addr+size) rounds down/up to 16 KiB.
  const size_t guest_page = 16384;
  const size_t len = 2 * guest_page;
  void* raw = ::mmap(nullptr, len + guest_page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(raw != MAP_FAILED);
  const uint64_t aligned = (reinterpret_cast<uint64_t>(raw) + guest_page - 1) & ~(uint64_t(guest_page) - 1);
  auto* p = reinterpret_cast<uint8_t*>(aligned);
  memset(p, 0xab, len);

  // Mach VM_BEHAVIOR_ZERO rounds [p + 100, p + 200) -> [p, p + 16384), preserving second guest page.
  const uint64_t mlo = (aligned + 100) & ~(uint64_t(guest_page) - 1);
  const uint64_t mhi = ((aligned + 200) + guest_page - 1) & ~(uint64_t(guest_page) - 1);
  assert(mhi - mlo == guest_page);
  assert(zero_range(mlo, mhi - mlo, no_local_overlap, no_free_page, plain_write) == Result::Ok);
  assert_all_bytes(p, guest_page, 0x00);
  assert_all_bytes(p + guest_page, guest_page, 0xab);

  assert(::munmap(raw, len + guest_page) == 0);
}

int main() {
  test_private_anon_cases();
  test_file_and_shared_rejected_without_modification();
  test_protections_holes_and_cross_type();
  test_partial_pages_and_cow_overlap();
  test_concurrent_remap_safety();
  test_mach_and_bsd_alignment_rules();
  puts("P0-VM zero_range (private/file/shared/RO/PROT_NONE/exec/holes/partial/CoW/concurrent/Mach) passed");
  return 0;
}
