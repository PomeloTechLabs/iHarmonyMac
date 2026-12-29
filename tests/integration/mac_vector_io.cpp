// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_file_fixture.h"

using namespace idroid;
using namespace idroid::gen;
using namespace idroid::trap;

namespace idroid::memobj {
// The first access actually faults. Change the caller's list during
// recovery to prove that the second host call uses the original snapshot.
uintptr_t cow;
iovec* list;
unsigned prepared;
bool prepare_write(uint64_t address, uint64_t length) {
  assert(length);
  if (!cow || address != cow) return false;
  assert(!mprotect(reinterpret_cast<void*>(cow), 4096, PROT_READ | PROT_WRITE));
  *list = {nullptr, 1};
  ++prepared;
  cow = 0;
  return true;
}
}

int main() {
  static_assert(B_preadv == 540 && B_pwritev == 541 && B_preadv_nocancel == 542 && B_pwritev_nocancel == 543);
  constexpr size_t size = 7 * 4096;
  char* block = static_cast<char*>(mmap(nullptr, size, PROT_READ | PROT_WRITE,
                                        MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(block != MAP_FAILED);
  vm::g_heap_start = uintptr_t(block);
  vm::g_heap_end = uintptr_t(block + size);
  auto* v = reinterpret_cast<iovec*>(block);
  char* src = block + 4 * 4096;
  char* dst = src + 4096;
  char* bad = dst + 4096;
  assert(!mprotect(bad, 4096, PROT_NONE));
  char name[] = "/tmp/ihmac-vector-XXXXXX";
  int fd = mkstemp(name);
  assert(fd >= 0 && !unlink(name));
  auto call = [&](int op, int count, uint64_t offset = 0, void* vectors = nullptr) {
    const uintptr_t p = uintptr_t(vectors ? vectors : v);
    uint64_t a[]{uint64_t(fd), p, uint64_t(count), offset};
    if (op == B_guarded_writev_np) { a[1] = 0; a[2] = p; a[3] = uint64_t(count); }
    return vector_io(op, a);
  };
  auto expect = [](Sys r, uint64_t n) { assert(!r.err && r.v0 == n); };
  for (int op : {B_readv, B_writev, B_readv_nocancel, B_writev_nocancel, B_guarded_writev_np,
                 B_preadv, B_pwritev, B_preadv_nocancel, B_pwritev_nocancel}) {
    for (int count : {-1, 0, 1025}) assert(call(op, count).err == darwin::EINVAL_);
    for (void* p : {static_cast<void*>(bad - 8), static_cast<void*>(bad), static_cast<void*>(&fd)})
      assert(call(op, 1, 0, p).err == darwin::EFAULT_);
    v[0] = {&fd, 4};
    assert(call(op, 1).err == darwin::EFAULT_);
    v[0] = {src, 1};
    v[1] = {src, INT64_MAX};
    assert(call(op, 2).err == darwin::EINVAL_);
    v[0] = {nullptr, 0};
    expect(call(op, 1), 0);
  }
  constexpr off_t off = (off_t(5) << 30) + 31;
  memcpy(src, "abcdef", 6);
  assert(lseek(fd, 17, SEEK_SET) == 17);
  for (int op : {B_pwritev, B_pwritev_nocancel}) {
    v[0] = {src, 2}; v[1] = {nullptr, 0}; v[2] = {src + 2, 4};
    expect(call(op, 3, off), 6);
    assert(call(op, 3, UINT64_MAX).err == darwin::EINVAL_);
    assert(lseek(fd, 0, SEEK_CUR) == 17);
  }
  for (int op : {B_preadv, B_preadv_nocancel}) {
    memset(dst, '!', 8);
    v[0] = {dst, 2}; v[1] = {dst + 3, 5};
    expect(call(op, 2, off), 6);
    assert(!memcmp(dst, "ab!cdef!", 8));
    expect(call(op, 2, off + 6), 0);
    assert(lseek(fd, 0, SEEK_CUR) == 17);
    v[0] = {bad, 1};
    assert(call(op, 1, off).err == darwin::EFAULT_);
    v[0] = {dst, 6};
    memobj::list = v;
    memobj::cow = uintptr_t(dst);
    assert(!mprotect(dst, 4096, PROT_READ));
    expect(call(op, 1, off), 6);
    assert(!v[0].iov_base && !memcmp(dst, src, 6));
  }
  assert(memobj::prepared == 2);
  for (int n : {1, 8, 9, 1024}) {
    for (int i = 0; i < n; ++i) v[i] = {src + i % 6, 1};
    expect(call(B_pwritev, n, 0), n);
    for (int i = 0; i < n; ++i) v[i] = {dst + i, 1};
    expect(call(B_preadv, n, 0), n);
    for (int i = 0; i < n; ++i) assert(dst[i] == src[i % 6]);
  }
  // Use a real short write caused by an inaccessible second page. The
  // already written prefix must not be replayed.
  v[0] = {src, 3}; v[1] = {bad, 2};
  expect(call(B_pwritev, 2, 0), 3);
  assert(lseek(fd, 0, SEEK_CUR) == 17);
  struct stat st{};
  assert(!fstat(fd, &st) && st.st_size == off + 6);
  assert(!ftruncate(fd, 0));
  setup_disk::image_inode = st.st_ino;
  const off_t cap = setup_disk::capacity;
  v[0] = {src, 3}; v[1] = {src + 3, 3};
  assert(call(B_pwritev, 2, cap - 5).err == darwin::ENOSPC_);
  expect(call(B_pwritev_nocancel, 2, cap - 6), 6);
  assert(lseek(fd, cap - 1, SEEK_SET) == cap - 1);
  for (int op : {B_writev, B_guarded_writev_np, B_writev_nocancel})
    assert(call(op, 2).err == darwin::ENOSPC_);
  assert(!fcntl(fd, F_SETFL, O_APPEND) && call(B_pwritev, 2, 0).err == darwin::ENOSPC_);
  assert(!fstat(fd, &st) && st.st_size == cap && !close(fd));
  setup_disk::image_inode = 0;
  // A canonical terminal EOF must be consumed separately from the next line.
  int pair[2];
  assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
  fd = pair[1];
  assert(!fstat(fd, &st));
  macpty::Settings settings{};
  macpty::slots[0].state = &settings;
  macpty::slots[0].slave = st.st_ino;
  macpty::controlling = 0;
  settings.count = 1;
  settings.eof[0] = 2;
  assert(write(pair[0], "hi!ok", 5) == 5);
  v[0] = {dst, 1}; v[1] = {dst + 1, 4};
  assert(call(B_preadv, 2).err == darwin::ESPIPE_);
  expect(call(B_readv, 2), 2);
  assert(!memcmp(dst, "hi", 2));
  expect(call(B_readv_nocancel, 2), 0);
  expect(call(B_readv, 2), 2);
  assert(!memcmp(dst, "ok", 2) && !settings.count && settings.consumed == 5);
  macpty::controlling = -1;
  macpty::slots[0] = {};
  assert(!close(fd) && !close(pair[0]));
  const auto route=mac_route::create(SOCK_RAW);
  assert(!route.err);
  fd=int(route.v0);
  memset(src,0,92);
  src[0]=92; src[2]=5; src[20]=19;
  v[0]={src,1}; v[1]={src+1,91};
  expect(call(B_writev,2),92);
  assert(recv(fd,dst,92,MSG_DONTWAIT)==92 && dst[8]==64 && dst[20]==19 && !src[8]);
  v[1]={bad,91};
  assert(call(B_writev_nocancel,2).err==darwin::EFAULT_);
  const auto id=mac_route::identity(fd);
  assert(id && !close(fd));
  int reuse=open("/dev/null",O_WRONLY);
  assert(reuse==fd && !mac_route::identity(fd));
  assert(mac_route::acknowledge(fd,id,uintptr_t(src),92).err==darwin::EBADF_);
  assert(!close(fd));
  puts("PASS PF_ROUTE writev, inaccessible second segment and stale identity");
  assert(!munmap(block, size));
  vm::g_heap_start = vm::g_heap_end = 0;
  puts("PASS positioned vectors 540-543, 5 GiB, partial I/O, 1024 vectors, snapshot CoW, setup image and PTY EOF");
}
