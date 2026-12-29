// SPDX-License-Identifier: GPL-3.0-or-later
#include <atomic>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

// Minimal shm::Lock stub for host unit test (avoids linking full shm.cpp).
#include "shm.h"
namespace idroid::shm {
void Lock::lock(const std::atomic<uint32_t>*) {
  uint32_t expected = 0;
  while (!s_.compare_exchange_weak(expected, 1, std::memory_order_acquire)) {
    expected = 0;
    sched_yield();
  }
}
void Lock::unlock() {
  s_.store(0, std::memory_order_release);
}
}  // namespace idroid::shm

#include "mac_lazy_cache.h"

using namespace idroid::lazy_cache;

namespace {

SharedTable* g_table = nullptr;
LocalState g_local{};

void test_sigsegv_handler(int sig, siginfo_t* si, void* ctx) {
  auto* uc = static_cast<ucontext_t*>(ctx);
#if defined(__aarch64__)
  const uint64_t pc = uc->uc_mcontext.pc;
#elif defined(__x86_64__)
  const uint64_t pc = static_cast<uint64_t>(uc->uc_mcontext.gregs[REG_RIP]);
#else
  const uint64_t pc = 0;
#endif
  if (sig == SIGSEGV &&
      (si->si_code == SEGV_ACCERR || si->si_code == SEGV_MAPERR) &&
      handle_fault(g_table, g_local, reinterpret_cast<uint64_t>(si->si_addr), pc)) {
    return;
  }
  _exit(99);
}

long long read_self_pte_kb() {
  FILE* f = fopen("/proc/self/status", "r");
  if (!f) return -1;
  char line[256];
  long long v = -1;
  while (fgets(line, sizeof line, f)) {
    if (!strncmp(line, "VmPTE:", 6)) {
      sscanf(line + 6, "%lld", &v);
      break;
    }
  }
  fclose(f);
  return v;
}

void test_chunk_partition_and_lookup() {
  auto* t = new SharedTable{};
  const int16_t f0 = t->add_file("/tmp/cache.01");
  const int16_t f1 = t->add_file("/tmp/cache.02");
  assert(f0 == 0 && f1 == 1 && t->add_file("/tmp/cache.01") == 0);

  // Add out-of-order spans to verify sort_spans() keeps chunk->span_idx valid.
  // Explicitly pass 2 MiB shift to test head-chunk splitting and multi-MiB layout,
  // plus verify 128 KiB / 256 KiB sub-chunk defaults.
  assert(kCompactChunkShift == 17 && kDefaultChunkShift == 18 && kRoChunkShift == 21);
  assert(t->add_span(0x210000000ull, 6ull << 20, 0, uint16_t(f1), kRoChunkShift));
  assert(t->add_span(0x200000000ull, 4ull << 20, 0x40000, uint16_t(f0), kRoChunkShift));
  assert(t->add_ro_span(0x250000000ull, 4ull << 20, 0x10000, uint16_t(f0), kRoChunkShift));
  t->ro_enabled = 1;
  t->finalize();

  assert(t->lo == 0x200000000ull);
  assert(t->hi == 0x210600000ull);
  assert(t->span_count == 2);
  assert(t->spans[0].addr == 0x200000000ull && t->spans[0].chunk_count == 2);
  assert(t->spans[1].addr == 0x210000000ull && t->spans[1].chunk_count == 4);
  assert(t->chunks[t->spans[1].first_chunk].size == kHeadChunkBytes);
  assert(t->chunks[t->spans[1].first_chunk + 1].addr == 0x210010000ull);
  assert(t->chunks[t->spans[1].first_chunk + 1].size == (2ull << 20) - kHeadChunkBytes);
  assert(t->chunks[t->spans[1].first_chunk + 2].addr == 0x210200000ull);
  assert(t->chunks[t->spans[1].first_chunk + 2].size == (2ull << 20));

  assert(t->find_chunk(0x1ffffffffull) == kNoChunk);
  assert(t->find_chunk(0x205000000ull) == kNoChunk);
  assert(t->find_chunk(0x210600000ull) == kNoChunk);
  const uint32_t c_head = t->find_chunk(0x210000020ull);
  assert(c_head == t->spans[1].first_chunk);
  uint16_t fidx = 99;
  uint64_t foff = 0;
  assert(t->file_location(0x210000020ull, fidx, foff) && fidx == 1 && foff == 0x20);
  assert(t->file_location(0x200200010ull, fidx, foff) && fidx == 0 && foff == 0x240010);

  assert(t->find_ro_chunk(0x250000000ull) == 0);
  assert(t->find_ro_chunk(0x250200000ull) == 1);
  assert(t->find_ro_chunk(0x250400000ull) == kNoChunk);
  delete t;

  // Verify 128 KiB compact chunking and pure-RO classification.
  auto* sub = new SharedTable{};
  const int16_t sf = sub->add_file("/tmp/cache.sub");
  assert(sf == 0);
  assert(sub->add_span(0x300000000ull, 1ull << 20, 0, uint16_t(sf), kCompactChunkShift));
  // 64 KiB head + 64 KiB tail of first 128 KiB + 7 * 128 KiB = 9 chunks.
  assert(sub->spans[0].chunk_count == 9);
  assert(sub->chunks[0].size == kHeadChunkBytes && sub->chunks[1].size == kHeadChunkBytes);
  assert(sub->chunks[2].size == (128u << 10));
  assert(sub->add_code_range(0x300020000ull, 0x300040000ull));  // chunk 2 only
  sub->finalize();
  sub->alias_enabled = 1;
  sub->classify_ro_chunks();
  assert(sub->chunk_ro_only[0].load() == 1 && sub->chunk_ro_only[1].load() == 1);
  assert(sub->chunk_ro_only[2].load() == 0);
  assert(sub->chunk_ro_only[3].load() == 1);
  assert(sub->ro_only_chunks.load() == 8);
  assert(sub->ro_only_bytes.load() == (1ull << 20) - (128u << 10));
  delete sub;
}

void test_tpidrro_patching_only_in_code_ranges() {
  std::vector<uint32_t> buf(4096, 0xD53BD060u | 7u);  // mrs x7, tpidrro_el0
  for (size_t i = 2048; i < 4096; ++i) buf[i] = 0xD53BD060u | 19u;
  const uint64_t base = 0x190000000ull;
  CodeRange ranges[] = {
      {base + 0x100, base + 0x200},
      {base + 0x2000, base + 0x2100},
  };
  const size_t n = patch_tpidrro_in_chunk(reinterpret_cast<uint8_t*>(buf.data()), base,
                                          buf.size() * 4, ranges, 2);
  assert(n == (0x100 / 4) + (0x100 / 4));
  assert(buf[0] == (0xD53BD060u | 7u));
  assert(buf[0x100 / 4 - 1] == (0xD53BD060u | 7u));
  assert(buf[0x100 / 4] == (0xAA1203E0u | 7u));
  assert(buf[0x200 / 4 - 1] == (0xAA1203E0u | 7u));
  assert(buf[0x200 / 4] == (0xD53BD060u | 7u));
  assert(buf[0x2000 / 4] == (0xAA1203E0u | 19u));
  assert(buf[0x2100 / 4] == (0xD53BD060u | 19u));
  assert(patch_tpidrro_in_chunk(reinterpret_cast<uint8_t*>(buf.data()), base,
                                buf.size() * 4, ranges, 2) == 0);
}

struct StressArgs {
  uint64_t rx_base;
  uint64_t ro_base;
  std::atomic<bool>* stop;
};

void* stress_reader_thread(void* arg) {
  auto* a = static_cast<StressArgs*>(arg);
  while (!a->stop->load(std::memory_order_relaxed)) {
    char hdr[9]{};
    memcpy(hdr, reinterpret_cast<const void*>(a->rx_base), 8);
    assert(strcmp(hdr, "DYLDHDR!") == 0);
    uint32_t w = 0;
    memcpy(&w, reinterpret_cast<const void*>(a->rx_base + 0x20000), 4);
    assert(w == (0xAA1203E0u | 5u));
    assert(*reinterpret_cast<const uint8_t*>(a->rx_base + (2u << 20)) == 0x5A);
    assert(*reinterpret_cast<const uint8_t*>(a->ro_base + 17) == 0x3C);
    assert(*reinterpret_cast<const uint8_t*>(a->ro_base + (2u << 20) + 17) == 0x7E);
  }
  return nullptr;
}

void test_multiprocess_lazy_fault_and_alias_reclaim(const char* workdir, bool use_alias) {
  char path[256];
  char ro_path[256];
  snprintf(path, sizeof path, "%s/lazy_cache_test_%d.bin", workdir, int(use_alias));
  snprintf(ro_path, sizeof ro_path, "%s/lazy_ro_test_%d.bin", workdir, int(use_alias));

  constexpr size_t kFileBytes = 6u << 20;
  constexpr size_t kRoBytes = 4u << 20;
  std::vector<uint8_t> image(kFileBytes, 0);
  memcpy(image.data(), "DYLDHDR!", 8);
  const uint32_t mrs_x5 = 0xD53BD060u | 5u;
  memcpy(image.data() + 0x20000, &mrs_x5, 4);
  memcpy(image.data() + 0x30000, &mrs_x5, 4);
  memset(image.data() + (2u << 20), 0x5A, 1u << 20);
  memset(image.data() + (4u << 20), 0xA5, 2u << 20);  // chunk 3: never touched

  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  assert(fd >= 0);
  assert(write(fd, image.data(), image.size()) == static_cast<ssize_t>(image.size()));
  close(fd);

  std::vector<uint8_t> ro_image(kRoBytes, 0);
  memset(ro_image.data(), 0x3C, 2u << 20);
  memset(ro_image.data() + (2u << 20), 0x7E, 2u << 20);
  fd = open(ro_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  assert(fd >= 0);
  assert(write(fd, ro_image.data(), ro_image.size()) == static_cast<ssize_t>(ro_image.size()));
  close(fd);

  g_table = static_cast<SharedTable*>(
      mmap(nullptr, sizeof(SharedTable), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  assert(g_table != MAP_FAILED);
  g_table->page_size = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
  g_table->chunk_shift = kDefaultChunkShift;

  // Reserve 2 MiB-aligned guest text, alias, and ro regions.
  void* raw = mmap(nullptr, kFileBytes + (2u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(raw != MAP_FAILED);
  const uint64_t base = (reinterpret_cast<uintptr_t>(raw) + ((2u << 20) - 1)) & ~((2ull << 20) - 1);
  void* cache = mmap(reinterpret_cast<void*>(base), kFileBytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  assert(cache == reinterpret_cast<void*>(base));

  void* ro_raw = mmap(nullptr, kRoBytes + (2u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(ro_raw != MAP_FAILED);
  const uint64_t ro_base = (reinterpret_cast<uintptr_t>(ro_raw) + ((2u << 20) - 1)) & ~((2ull << 20) - 1);

  void* alias_raw = MAP_FAILED;
  uint64_t alias_base = 0;
  if (use_alias) {
    alias_raw = mmap(nullptr, kFileBytes + (2u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(alias_raw != MAP_FAILED);
    alias_base = (reinterpret_cast<uintptr_t>(alias_raw) + ((2u << 20) - 1)) & ~((2ull << 20) - 1);
  }

  const int16_t fidx = g_table->add_file(path);
  const int16_t ro_fidx = g_table->add_file(ro_path);
  assert(fidx == 0 && ro_fidx == 1);
  assert(g_table->add_span(base, kFileBytes, 0, uint16_t(fidx), kRoChunkShift));
  assert(g_table->add_ro_span(ro_base, kRoBytes, 0, uint16_t(ro_fidx), kRoChunkShift));
  assert(g_table->add_code_range(base + 0x20000, base + 0x20100));
  g_table->finalize();
  g_local.reset();

  const pid_t parent_pid = getpid();
  const pid_t filler = fork();
  assert(filler >= 0);
  if (filler == 0) {
    run_filler_loop(g_table, parent_pid);
  }
  for (int i = 0; i < 50 && g_table->filler_ready.load(std::memory_order_acquire) == 0; ++i) {
    timespec ts{0, 20000000L};
    futex_wait_shared(&g_table->filler_ready, 0, &ts);
  }
  assert(g_table->filler_ready.load(std::memory_order_acquire) == 1);

  if (use_alias) {
    assert(mprotect(cache, kFileBytes, PROT_READ | PROT_EXEC) == 0);
    assert(mremap(cache, kFileBytes, kFileBytes, MREMAP_MAYMOVE | MREMAP_FIXED,
                  reinterpret_cast<void*>(alias_base)) == reinterpret_cast<void*>(alias_base));
    assert(mmap(cache, kFileBytes, PROT_NONE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == cache);
    g_table->spans[0].alias_addr = alias_base;
    g_table->alias_enabled = 1;
  } else {
    assert(mprotect(cache, kFileBytes, PROT_NONE) == 0);
  }
  g_table->ro_enabled = 1;

  struct sigaction sa{};
  sa.sa_sigaction = test_sigsegv_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  assert(sigaction(SIGSEGV, &sa, nullptr) == 0);

  pid_t kids[4]{};
  for (int k = 0; k < 4; ++k) {
    kids[k] = fork();
    assert(kids[k] >= 0);
    if (kids[k] == 0) {
      char hdr[9]{};
      memcpy(hdr, reinterpret_cast<const void*>(base), 8);
      assert(strcmp(hdr, "DYLDHDR!") == 0);

      uint32_t code_w = 0, data_w = 0;
      memcpy(&code_w, reinterpret_cast<const void*>(base + 0x20000), 4);
      memcpy(&data_w, reinterpret_cast<const void*>(base + 0x30000), 4);
      assert(code_w == (0xAA1203E0u | 5u));
      assert(data_w == mrs_x5);

      // Verify prepare_read EFAULT retry on both lazy_rx and file_ro.
      int pfd[2]{};
      assert(pipe(pfd) == 0);
      uint8_t byte = 0;
      ssize_t w = write(pfd[1], reinterpret_cast<const void*>(base + (2u << 20)), 1);
      if (w < 0 && errno == EFAULT && prepare_read(g_table, g_local, base + (2u << 20), 1)) {
        w = write(pfd[1], reinterpret_cast<const void*>(base + (2u << 20)), 1);
      }
      assert(w == 1 && read(pfd[0], &byte, 1) == 1 && byte == 0x5A);

      w = write(pfd[1], reinterpret_cast<const void*>(ro_base + (2u << 20)), 1);
      if (w < 0 && errno == EFAULT && prepare_read(g_table, g_local, ro_base + (2u << 20), 1)) {
        w = write(pfd[1], reinterpret_cast<const void*>(ro_base + (2u << 20)), 1);
      }
      assert(w == 1 && read(pfd[0], &byte, 1) == 1 && byte == 0x7E);
      close(pfd[0]);
      close(pfd[1]);

      // Fault ro chunk 0 via SIGSEGV and verify zero tail in lazy chunk 2.
      assert(*reinterpret_cast<const uint8_t*>(ro_base + 17) == 0x3C);
      assert(*reinterpret_cast<const uint8_t*>(base + (3u << 20) + 123) == 0);

      // Verify handle_fault does NOT loop on illegal writes to already-mapped chunks.
      const uint64_t fake_pc = 0x12345678ull;
      assert(handle_fault(g_table, g_local, base, fake_pc) == true);
      assert(handle_fault(g_table, g_local, base, fake_pc) == false);
      const uint64_t fake_pc2 = 0x12345680ull;
      assert(handle_fault(g_table, g_local, ro_base, fake_pc2) == true);
      assert(handle_fault(g_table, g_local, ro_base, fake_pc2) == false);

      if (use_alias) {
        // Verify trim_idle_ptes reclaims mapped chunks and drops VmPTE, and
        // subsequent accesses transparently re-fault with identical data.
        assert(g_local.mapped_total() == 5);  // 3 rx + 2 ro
        const long long pte_before = read_self_pte_kb();
        const uint32_t reclaimed = trim_idle_ptes(g_table, g_local);
        assert(reclaimed == 5);
        assert(g_local.mapped_total() == 0);
        const long long pte_after = read_self_pte_kb();
        if (pte_before > 0 && pte_after > 0) {
          assert(pte_after < pte_before);
        }
        // Re-fault after trim and verify data integrity.
        assert(*reinterpret_cast<const uint8_t*>(base + (2u << 20)) == 0x5A);
        assert(*reinterpret_cast<const uint8_t*>(ro_base + 17) == 0x3C);

        // Concurrent stress test in child 0: 2 reader threads hammering rx + ro
        // while main thread repeatedly calls trim_idle_ptes().
        if (k == 0) {
          std::atomic<bool> stop{false};
          StressArgs sa_args{base, ro_base, &stop};
          pthread_t t1{}, t2{};
          assert(pthread_create(&t1, nullptr, stress_reader_thread, &sa_args) == 0);
          assert(pthread_create(&t2, nullptr, stress_reader_thread, &sa_args) == 0);
          for (int iter = 0; iter < 25; ++iter) {
            usleep(1000);
            (void)trim_idle_ptes(g_table, g_local);
          }
          stop.store(true, std::memory_order_relaxed);
          pthread_join(t1, nullptr);
          pthread_join(t2, nullptr);
        }
      }

      reset_local_on_exec(g_table, g_local);
      if (use_alias) assert(g_local.mapped_total() == 0);
      _exit(0);
    }
  }
  for (int k = 0; k < 4; ++k) {
    int status = 0;
    assert(waitpid(kids[k], &status, 0) == kids[k]);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
  }

  assert(g_table->chunk_state[0].load() == kReady);
  assert(g_table->chunk_state[1].load() == kReady);
  assert(g_table->chunk_state[2].load() == kReady);
  assert(g_table->chunk_state[3].load() == kEmpty);
  assert(g_table->fill_count.load() == 3);
  assert(g_table->ready_chunks.load() == 3);
  assert(g_table->sparse_bytes.load() >= (1u << 20));
  if (use_alias) {
    assert(g_table->idle_trim_runs.load() >= 4);
    assert(g_table->idle_trimmed_chunks.load() >= 20);
  }

  // Confirm untouched chunk 3 has 0 resident pages via mincore on the shared backing.
  const long pg = sysconf(_SC_PAGESIZE);
  const uint64_t check_addr = use_alias ? (alias_base + (4u << 20)) : (base + (4u << 20));
  std::vector<unsigned char> vec((2u << 20) / static_cast<size_t>(pg), 1);
  assert(mincore(reinterpret_cast<void*>(check_addr), 2u << 20, vec.data()) == 0);
  for (unsigned char b : vec) assert((b & 1) == 0);

  assert(kill(filler, SIGKILL) == 0);
  int fstatus = 0;
  assert(waitpid(filler, &fstatus, 0) == filler);
  unlink(path);
  unlink(ro_path);
  if (alias_raw != MAP_FAILED) munmap(alias_raw, kFileBytes + (2u << 20));
  munmap(ro_raw, kRoBytes + (2u << 20));
  munmap(raw, kFileBytes + (2u << 20));
  munmap(g_table, sizeof(SharedTable));
  g_table = nullptr;
}

void test_snap_ro_pin_and_exec_reset(const char* workdir) {
  char snap_path[256];
  snprintf(snap_path, sizeof snap_path, "%s/lazy_snap_ro_test.bin", workdir);
  constexpr size_t kSnapBytes = 4u << 20;
  std::vector<uint8_t> snap_img(kSnapBytes, 0);
  memset(snap_img.data(), 0x42, 2u << 20);
  memset(snap_img.data() + (2u << 20), 0x84, 2u << 20);
  const int snap_fd = open(snap_path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  assert(snap_fd >= 0);
  assert(write(snap_fd, snap_img.data(), snap_img.size()) == static_cast<ssize_t>(snap_img.size()));

  g_table = static_cast<SharedTable*>(
      mmap(nullptr, sizeof(SharedTable), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  assert(g_table != MAP_FAILED);
  g_table->page_size = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
  g_table->chunk_shift = kDefaultChunkShift;
  g_table->snap_fd = snap_fd;
  g_table->ro_enabled = 1;
  g_table->snap_ro_enabled = 1;

  void* raw = mmap(nullptr, kSnapBytes + (2u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(raw != MAP_FAILED);
  const uint64_t snap_base =
      (reinterpret_cast<uintptr_t>(raw) + ((2u << 20) - 1)) & ~((2ull << 20) - 1);

  assert(g_table->add_ro_span(snap_base, kSnapBytes, 0, kSnapFileIdx, kRoChunkShift));
  g_table->finalize();
  g_local.reset();

  struct sigaction sa{};
  sa.sa_sigaction = test_sigsegv_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  assert(sigaction(SIGSEGV, &sa, nullptr) == 0);

  // Fault chunk 0 via SIGSEGV from snap_fd (kSnapFileIdx).
  assert(*reinterpret_cast<const uint8_t*>(snap_base + 123) == 0x42);
  assert(g_local.mapped_total() == 1);

  // Idle trim reclaims unpinned snap_ro chunk 0.
  assert(trim_idle_ptes(g_table, g_local) == 1);
  assert(g_local.mapped_total() == 0);

  // prepare_ro_protect(..., true) faults chunk 1 before mprotect(RW) and pins it.
  assert(prepare_ro_protect(g_table, g_local, snap_base + (2u << 20) + 4096, 4096, true));
  assert(g_local.mapped_total() == 1);
  assert(mprotect(reinterpret_cast<void*>(snap_base + (2u << 20) + 4096), 4096,
                  PROT_READ | PROT_WRITE) == 0);
  assert(*reinterpret_cast<const uint8_t*>(snap_base + (2u << 20) + 4096) == 0x84);
  *reinterpret_cast<uint8_t*>(snap_base + (2u << 20) + 4096) = 0x99;

  // Also fault chunk 0 (unpinned). Idle trim must reclaim chunk 0 ONLY, preserving
  // pinned dirty chunk 1!
  assert(*reinterpret_cast<const uint8_t*>(snap_base + 123) == 0x42);
  assert(g_local.mapped_total() == 2);
  assert(trim_idle_ptes(g_table, g_local) == 1);
  assert(g_local.mapped_total() == 1);
  assert(*reinterpret_cast<const uint8_t*>(snap_base + (2u << 20) + 4096) == 0x99);

  // Invalid backing fd: prepare_ro_protect must report failure, preserve errno,
  // and roll back newly mapped/pinned chunks without touching already-pinned chunk 1.
  const int dead_fd = dup(snap_fd);
  assert(dead_fd >= 0 && close(dead_fd) == 0);
  g_table->snap_fd = dead_fd;
  errno = 0;
  assert(!prepare_ro_protect(g_table, g_local, snap_base, kSnapBytes, true));
  assert(errno == EBADF);
  assert(!g_local.is_ro(0) && !g_local.is_ro_pinned(0));
  assert(g_local.is_ro(1) && g_local.is_ro_pinned(1));
  assert(*reinterpret_cast<const uint8_t*>(snap_base + (2u << 20) + 4096) == 0x99);
  g_table->snap_fd = snap_fd;

  // Partial multi-chunk rollback: map chunk 0 validly, then fail on missing span 1.
  const uint64_t span1_base = snap_base + kSnapBytes;
  void* span1_raw = mmap(reinterpret_cast<void*>(span1_base), 2u << 20, PROT_NONE,
                         MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (span1_raw == reinterpret_cast<void*>(span1_base)) {
    const int16_t bad_file = g_table->add_file("/nonexistent/lazy_missing_backing.bin");
    assert(bad_file >= 0);
    assert(g_table->add_ro_span(span1_base, 2u << 20, 0, uint16_t(bad_file), kRoChunkShift));
    g_table->finalize();
    reset_local_on_exec(g_table, g_local);
    assert(g_local.mapped_total() == 0);
    errno = 0;
    assert(!prepare_ro_protect(g_table, g_local, snap_base, kSnapBytes + (2u << 20), true));
    assert(errno == ENOENT);
    assert(g_local.mapped_total() == 0);
    assert(!g_local.is_ro(0) && !g_local.is_ro(1) && !g_local.is_ro(2));
    assert(!g_local.is_ro_pinned(0) && !g_local.is_ro_pinned(1) && !g_local.is_ro_pinned(2));
    munmap(span1_raw, 2u << 20);
  }

  // Exec reset unpins and collapses ALL ro chunks (including pinned ones), restoring
  // clean snapshot data on next fault.
  assert(prepare_ro_protect(g_table, g_local, snap_base + (2u << 20) + 4096, 4096, true));
  assert(mprotect(reinterpret_cast<void*>(snap_base + (2u << 20) + 4096), 4096,
                  PROT_READ | PROT_WRITE) == 0);
  *reinterpret_cast<uint8_t*>(snap_base + (2u << 20) + 4096) = 0x77;
  reset_local_on_exec(g_table, g_local);
  assert(g_local.mapped_total() == 0);
  assert(*reinterpret_cast<const uint8_t*>(snap_base + (2u << 20) + 4096) == 0x84);

  close(snap_fd);
  unlink(snap_path);
  munmap(raw, kSnapBytes + (2u << 20));
  munmap(g_table, sizeof(SharedTable));
  g_table = nullptr;
}

void test_ro_only_subchunk_and_self_heal(const char* workdir) {
  char path[256];
  snprintf(path, sizeof path, "%s/lazy_ro_only_test.bin", workdir);
  constexpr size_t kFileBytes = 512u << 10;  // 4 * 128 KiB (head 64K + 64K + 3*128K = 5 chunks)
  std::vector<uint8_t> image(kFileBytes, 0);
  memcpy(image.data(), "SUBHDR!!", 8);
  const uint32_t mrs_x3 = 0xD53BD060u | 3u;
  memcpy(image.data() + (128u << 10), &mrs_x3, 4);      // chunk 2 (code)
  memset(image.data() + (256u << 10), 0xCC, 128u << 10); // chunk 3 (pure RO data)
  memset(image.data() + (384u << 10), 0xDD, 128u << 10); // chunk 4 (pure RO, later exec-upgraded)

  int fd = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
  assert(fd >= 0 && write(fd, image.data(), image.size()) == static_cast<ssize_t>(image.size()));
  close(fd);

  g_table = static_cast<SharedTable*>(
      mmap(nullptr, sizeof(SharedTable), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  assert(g_table != MAP_FAILED);
  g_table->page_size = static_cast<uint32_t>(sysconf(_SC_PAGESIZE));
  g_table->chunk_shift = kCompactChunkShift;

  void* raw = mmap(nullptr, kFileBytes + (2u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(raw != MAP_FAILED);
  const uint64_t base = (reinterpret_cast<uintptr_t>(raw) + ((2u << 20) - 1)) & ~((2ull << 20) - 1);
  void* cache = mmap(reinterpret_cast<void*>(base), kFileBytes, PROT_READ | PROT_WRITE,
                     MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
  assert(cache == reinterpret_cast<void*>(base));
  void* alias_raw = mmap(nullptr, kFileBytes + (2u << 20), PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  assert(alias_raw != MAP_FAILED);
  const uint64_t alias_base = (reinterpret_cast<uintptr_t>(alias_raw) + ((2u << 20) - 1)) & ~((2ull << 20) - 1);

  const int16_t fidx = g_table->add_file(path);
  assert(fidx == 0);
  assert(g_table->add_span(base, kFileBytes, 0, uint16_t(fidx), kCompactChunkShift));
  assert(g_table->add_code_range(base + (128u << 10), base + (128u << 10) + 0x100));
  g_table->finalize();
  g_local.reset();

  const pid_t parent_pid = getpid();
  const pid_t filler = fork();
  assert(filler >= 0);
  if (filler == 0) run_filler_loop(g_table, parent_pid);
  for (int i = 0; i < 50 && g_table->filler_ready.load(std::memory_order_acquire) == 0; ++i) {
    timespec ts{0, 20000000L};
    futex_wait_shared(&g_table->filler_ready, 0, &ts);
  }
  assert(g_table->filler_ready.load(std::memory_order_acquire) == 1);

  assert(mprotect(cache, kFileBytes, PROT_READ | PROT_EXEC) == 0);
  assert(mremap(cache, kFileBytes, kFileBytes, MREMAP_MAYMOVE | MREMAP_FIXED,
                reinterpret_cast<void*>(alias_base)) == reinterpret_cast<void*>(alias_base));
  assert(mmap(cache, kFileBytes, PROT_NONE,
              MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED | MAP_NORESERVE, -1, 0) == cache);
  g_table->spans[0].alias_addr = alias_base;
  g_table->alias_enabled = 1;
  g_table->classify_ro_chunks();
  assert(g_table->ro_only_chunks.load() == 4);

  struct sigaction sa{};
  sa.sa_sigaction = test_sigsegv_handler;
  sa.sa_flags = SA_SIGINFO | SA_NODEFER;
  assert(sigaction(SIGSEGV, &sa, nullptr) == 0);

  // Reading pure-RO head chunk 0 and chunk 3 must NOT invoke hsm-cache-fill!
  char hdr[9]{};
  memcpy(hdr, reinterpret_cast<const void*>(base), 8);
  assert(strcmp(hdr, "SUBHDR!!") == 0);
  assert(*reinterpret_cast<const uint8_t*>(base + (256u << 10) + 7) == 0xCC);
  assert(g_table->fill_count.load() == 0);
  assert(g_table->rx_ro_fault_count.load() == 2);
  assert(g_local.is_rx_file_ro(0) && g_local.is_rx_file_ro(3));

  // Reading code chunk 2 must fill via hsm-cache-fill and patch tpidrro.
  uint32_t w = 0;
  memcpy(&w, reinterpret_cast<const void*>(base + (128u << 10)), 4);
  assert(w == (0xAA1203E0u | 3u));
  assert(g_table->fill_count.load() == 1);
  assert(!g_local.is_rx_file_ro(2));

  // First read chunk 4 as pure-RO (no fill), then simulate an exec fault (pc inside chunk 4)
  // and verify seamless self-healing upgrade to RX shmem!
  assert(*reinterpret_cast<const uint8_t*>(base + (384u << 10) + 4) == 0xDD);
  assert(g_table->fill_count.load() == 1 && g_local.is_rx_file_ro(4));
  assert(handle_fault(g_table, g_local, base + (384u << 10) + 8, base + (384u << 10) + 8));
  assert(g_table->fill_count.load() == 2);
  assert(g_table->rx_ro_upgrade_count.load() == 1);
  assert(g_table->chunk_ro_only[4].load() == 0);
  assert(g_local.is_rx(4) && !g_local.is_rx_file_ro(4));
  assert(*reinterpret_cast<const uint8_t*>(base + (384u << 10) + 4) == 0xDD);

  // Idle trim collapses the span (both file-RO and RX chunks) back to 0.
  assert(trim_idle_ptes(g_table, g_local) == 4);
  assert(g_local.mapped_total() == 0);

  // Verify has_eager spans still reclaim ALL non-eager runs while preserving
  // the permanent eager chunk intact, and reclaimable_total() excludes eager chunks!
  g_table->chunk_eager[2] = 1;
  g_table->spans[0].has_eager = 1;
  g_local.mark_rx_eager(2);
  assert(g_local.reclaimable_total() == 0);
  // Map chunk 2 permanently via mremap from alias.
  const auto& ech = g_table->chunks[2];
  assert(mremap(reinterpret_cast<void*>(alias_base + (ech.addr - base)), 0, ech.size,
                MREMAP_MAYMOVE | MREMAP_FIXED, reinterpret_cast<void*>(ech.addr)) ==
         reinterpret_cast<void*>(ech.addr));
  // Fault non-eager chunks on BOTH sides of eager chunk 2 (chunks 0, 3, 4).
  assert(*reinterpret_cast<const uint8_t*>(base + 0) == 'S');
  assert(*reinterpret_cast<const uint8_t*>(base + (256u << 10) + 7) == 0xCC);
  assert(*reinterpret_cast<const uint8_t*>(base + (384u << 10) + 4) == 0xDD);
  assert(g_local.reclaimable_total() == 3);
  assert(g_local.is_rx_span_dirty(0));
  assert(trim_idle_ptes(g_table, g_local) == 3);
  assert(g_local.reclaimable_total() == 0);
  assert(!g_local.is_rx_span_dirty(0));
  assert(g_local.is_rx(2) && !g_local.is_rx(0) && !g_local.is_rx(3) && !g_local.is_rx(4));
  // Eager chunk 2 remains directly readable without re-faulting.
  uint32_t w_eager = 0;
  memcpy(&w_eager, reinterpret_cast<const void*>(ech.addr), 4);
  assert(w_eager == (0xAA1203E0u | 3u));
  // Re-faulting reclaimed chunk 3 succeeds seamlessly.
  assert(*reinterpret_cast<const uint8_t*>(base + (256u << 10) + 7) == 0xCC);
  assert(g_local.reclaimable_total() == 1);

  assert(kill(filler, SIGKILL) == 0);
  int fstatus = 0;
  assert(waitpid(filler, &fstatus, 0) == filler);
  unlink(path);
  munmap(alias_raw, kFileBytes + (2u << 20));
  munmap(raw, kFileBytes + (2u << 20));
  munmap(g_table, sizeof(SharedTable));
  g_table = nullptr;
}

}  // namespace

int main(int argc, char** argv) {
  const char* workdir = argc > 1 ? argv[1] : "/tmp";
  test_chunk_partition_and_lookup();
  test_tpidrro_patching_only_in_code_ranges();
  test_multiprocess_lazy_fault_and_alias_reclaim(workdir, false);
  test_multiprocess_lazy_fault_and_alias_reclaim(workdir, true);
  test_snap_ro_pin_and_exec_reset(workdir);
  test_ro_only_subchunk_and_self_heal(workdir);
  return 0;
}
