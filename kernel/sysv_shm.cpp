// SPDX-License-Identifier: GPL-3.0-or-later
// Adapted from tiann/iDroid 4f4802b1 kernel/sysv_shm.cpp for HSM's
// VM reservations, descriptor isolation and process lifecycle.
// System V shared memory segments live in the guest arena and boot shm dir; never use the host IPC namespace.
// ABI numbers and wire layouts: Darwin bsd/sys/{ipc,shm,errno}.h (64-bit UNIX03).
#include "sysv_shm.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <new>

#include "darwin.h"
#include "lock.h"
#include "host_memory.h"
#include "mac_reuse.h"
#include "signals.h"
#include "path.h"
#include "proc.h"
#include "shm.h"
#include "vm.h"

namespace idroid::sysv_shm {
namespace {
namespace d = darwin;
using trap::Sys;

constexpr int kSegs = 128;
constexpr int kAttaches = 2048;
constexpr uint64_t kMaxSize = 256ull << 20;
constexpr int kCreate = 01000;
constexpr int kExclusive = 02000;
constexpr int kShmRdonly = 010000;
constexpr int kShmRnd = 020000;
constexpr uint16_t kMaxNattch = 0xffffu;
enum Command { Remove = 0, Set = 1, Stat = 2 };

#pragma pack(push, 4)
struct Info {
  uint32_t uid, gid, creator, group;
  uint16_t mode, seq;
  int32_t key;
  uint64_t segsz;
  int32_t lpid, cpid;
  uint16_t nattch, pad;
  int64_t atime, dtime, ctime;
  uint64_t internal;
};
#pragma pack(pop)
static_assert(sizeof(Info) == 76 &&
              offsetof(Info, segsz) == 24 &&
              offsetof(Info, lpid) == 32 &&
              offsetof(Info, cpid) == 36 &&
              offsetof(Info, nattch) == 40 &&
              offsetof(Info, atime) == 44 &&
              offsetof(Info, dtime) == 52 &&
              offsetof(Info, ctime) == 60 &&
              offsetof(Info, internal) == 68);

struct Seg {
  Info info;
  uint64_t map_len;
  dev_t device;
  ino_t inode;
  bool active;
  bool removed;
};

struct Attachment {
  int32_t pid;
  int32_t id;
  uint64_t addr;
  uint64_t map_len;
};

struct Table {
  shm::Lock lock;
  unsigned used;
  Seg segs[kSegs];
  Attachment attaches[kAttaches];
};
Table* table;
// Serialize temporary file descriptions and local mapping changes with
// host fork. Never hold the shared table lock while entering guest VM.
Lock g_local_lock;
std::atomic<int32_t> local_pid;
// Writers hold table->lock. Conservative bounds avoid a shared futex
// on unrelated VM traffic and are reset with the last local mapping.
std::atomic<uint64_t> local_lo{UINT64_MAX}, local_hi{0};
unsigned local_count;

void clear_local() {
  vm::sysv_change.store(nullptr,std::memory_order_release);
  local_pid.store(0);
  local_count=0;
  local_lo.store(UINT64_MAX);
  local_hi.store(0);
}

void trim_locked() {
  while (table->used && !table->attaches[table->used-1].pid) --table->used;
}

void forget_locked(const Attachment& a) {
  if (a.addr && a.pid==local_pid.load() && !--local_count) clear_local();
}

bool ending() {
  const auto* th=current_thread();
  return proc::ending() || (th && __atomic_load_n(&th->exec_retired,__ATOMIC_SEQ_CST));
}

struct Backing {
  int fd=-1;
  void acquire(int value) {
    fd=value;
    if (fd>=0) temporary_fd.store(fd,std::memory_order_release);
  }
  ~Backing() {
    if (fd<0) return;
    close(fd);
    temporary_fd.store(-1,std::memory_order_release);
  }
  Backing()=default;
  Backing(const Backing&)=delete;
};

int slot_of(const Seg& s) {
  return static_cast<int>(&s - table->segs);
}

int identifier(const Seg& s) {
  return (static_cast<int>(s.info.seq) << 16) | slot_of(s);
}

Seg* lookup_slot(int id) {
  int slot = id & 0xffff;
  if (id < 0 || slot >= kSegs) return nullptr;
  Seg& s = table->segs[slot];
  return s.active && id == identifier(s) ? &s : nullptr;
}

Seg* lookup_active(int id) {
  Seg* s = lookup_slot(id);
  return s && !s->removed ? s : nullptr;
}

bool permitted(const Info& i, const proc::Cred& c, int mask) {
  if (!c.euid) return true;
  const bool is_owner = c.euid == i.uid || c.euid == i.creator;
  const bool is_group = !is_owner && (c.egid == i.gid || c.egid == i.group);
  int shift = is_owner ? 6 : is_group ? 3 : 0;
  return ((i.mode >> shift) & mask) == mask;
}

bool backing_path(int slot, uint16_t seq, char* out, size_t cap) {
  int n = snprintf(out, cap, "%s/sysv-shm-%d-%u", path::shm_dir(), slot, static_cast<unsigned>(seq));
  return n > 0 && static_cast<size_t>(n) < cap;
}

void clear_seg(Seg& s) {
  uint16_t seq = s.info.seq;
  s = {};
  s.info.seq = seq;
}

void release_locked(int32_t pid,uint64_t addr=0,uint64_t len=0,bool rollback=false) {
  if (!table->used) return;
  int64_t now = 0;
  for (unsigned k=0;k<table->used;++k) {
    auto& att=table->attaches[k];
    if (att.pid != pid) continue;
    if (len && (!att.addr || addr>=att.addr+att.map_len || att.addr>=addr+len)) continue;
    if (auto* s = lookup_slot(att.id)) {
      if (s->info.nattch) --s->info.nattch;
      if (att.addr && !rollback) {
        if (!now) now = time(nullptr);
        s->info.lpid = pid;
        s->info.dtime = now;
      }
      if (s->removed && s->info.nattch == 0) clear_seg(*s);
    }
    forget_locked(att);
    att = {};
  }
  trim_locked();
}

// vm::mark announces successful replacement and unmap. A later shmdt
// must never release the new pages at a recycled address. For a partial
// replacement drop the old attachment and leave remaining pages mapped.
void changed(uint64_t addr,uint64_t len) {
  const auto pid=local_pid.load(std::memory_order_acquire);
  if (!pid || !len || addr+len<addr || addr+len<=local_lo.load() || addr>=local_hi.load()) return;
  shm::Hold h(table->lock);
  release_locked(pid,addr,len);
}

}  // namespace

void init() { table = shm::make<Table>(); }

static bool inherit_locked(int32_t parent_pid, int32_t child_pid) {
  if (!table || parent_pid <= 0 || child_pid <= 0) return true;
  shm::Hold h(table->lock);
  if (!table->used) return true;
  const unsigned end=table->used;
  for (unsigned i = 0; i < end; ++i) {
    const Attachment att = table->attaches[i];
    if (att.pid != parent_pid || !att.addr) continue;
    Seg* s = lookup_slot(att.id);
    if (!s || s->info.nattch == kMaxNattch) {
      release_locked(child_pid,0,0,true);
      return false;
    }
    int free_idx = -1;
    for (int j = 0; j < kAttaches; ++j) {
      if (!table->attaches[j].pid) {
        free_idx = j;
        break;
      }
    }
    if (free_idx < 0) {
      release_locked(child_pid,0,0,true);
      return false;
    }
    table->attaches[free_idx] = {child_pid, att.id, att.addr, att.map_len};
    table->used=std::max(table->used,unsigned(free_idx+1));
    ++s->info.nattch;
  }
  return true;
}

bool before_fork(int32_t child) {
  if (!table) return true;
  g_local_lock.lock();
  if (child>0 && !inherit_locked(proc::self_pid(),child)) {
    g_local_lock.unlock();
    errno=EAGAIN;
    return false;
  }
  return true;
}

void after_fork(int32_t child,pid_t host) {
  if (!table) return;
  const int saved=errno;
  if (host==0) {
    new (&g_local_lock) Lock();
    if (child>0 && local_pid.load()) local_pid.store(child);
    else clear_local();
  } else {
    if (host<0 && child>0) {
      shm::Hold h(table->lock);
      release_locked(child,0,0,true);
    }
    g_local_lock.unlock();
  }
  errno=saved;
}

void exec() {
  if (!table) return;
  Hold local(g_local_lock);
  if (const auto pid=local_pid.load()) release(pid);
}

void release(int32_t pid) {
  if (!table || pid <= 0) return;
  shm::Hold h(table->lock);
  release_locked(pid);
}

Sys get(int32_t key, uint64_t size, int flags) {
  const proc::Cred cred = proc::cred();
  const int32_t pid = proc::self_pid();
  Hold local(g_local_lock);
  shm::Hold h(table->lock);
  if (ending()) return Sys::fail(d::EINTR_);
  Seg* empty = nullptr;
  for (auto& s : table->segs) {
    if (!s.active) {
      if (!empty) empty = &s;
      continue;
    }
    if (s.removed || !key || s.info.key != key) continue;
    if (!permitted(s.info, cred, (flags >> 6) & 6)) return Sys::fail(d::EACCES_);
    if (size > s.info.segsz) return Sys::fail(d::EINVAL_);
    if ((flags & kCreate) && (flags & kExclusive)) return Sys::fail(d::EEXIST_);
    return Sys::ok(identifier(s));
  }
  if (key && !(flags & kCreate)) return Sys::fail(d::ENOENT_);
  if (size == 0 || size > kMaxSize) return Sys::fail(d::EINVAL_);
  uint64_t map_len = vm::round_up(size);
  if (map_len < size) return Sys::fail(d::EINVAL_);
  if (!empty) return Sys::fail(d::ENOSPC_);

  uint16_t seq = static_cast<uint16_t>((empty->info.seq + 1) & 0x7fffu);
  if (!seq) seq = 1;
  char hp[path::kMax+96];
  if (!backing_path(slot_of(*empty), seq, hp, sizeof hp)) return Sys::fail(d::ENAMETOOLONG_);
  if (mkdir(path::shm_dir(),0700)==0) {
    if (chmod(path::shm_dir(),0700)) return Sys::fail(d::err(errno));
  } else if (errno!=EEXIST) return Sys::fail(d::err(errno));
  Backing file;
  file.acquire(open(hp,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600));
  if (file.fd<0) return Sys::fail(d::err(errno));
  struct stat st{};
  if (fchmod(file.fd,0600) || ftruncate(file.fd,off_t(map_len)) || fstat(file.fd,&st)) {
    const int e=errno;
    unlink(hp);
    return Sys::fail(d::err(e));
  }
  empty->device=st.st_dev;
  empty->inode=st.st_ino;
  empty->active = true;
  empty->removed = false;
  empty->map_len = map_len;
  auto& i = empty->info;
  i = {};
  i.seq = seq;
  i.uid = i.creator = cred.euid;
  i.gid = i.group = cred.egid;
  i.key = key;
  i.mode = static_cast<uint16_t>(flags & 0777);
  i.segsz = size;
  i.cpid = pid;
  i.ctime = time(nullptr);
  return Sys::ok(identifier(*empty));
}

Sys attach(int id, uint64_t shmaddr, int flags) {
  const proc::Cred cred = proc::cred();
  const int32_t pid = proc::self_pid();
  const bool rdonly = (flags & kShmRdonly) != 0;
  const bool rnd = (flags & kShmRnd) != 0;
  const int prot = rdonly ? PROT_READ : (PROT_READ | PROT_WRITE);

  Hold local(g_local_lock);
  if (flags & ~(kShmRdonly|kShmRnd)) return Sys::fail(d::EINVAL_);
  Backing file;
  uint64_t map_len = 0;
  Attachment* att = nullptr;
  Seg* seg = nullptr;
  {
    shm::Hold h(table->lock);
    if (ending()) return Sys::fail(d::EINTR_);
    seg = lookup_active(id);
    if (!seg) return Sys::fail(d::EINVAL_);
    if (!permitted(seg->info, cred, rdonly ? 4 : 6)) return Sys::fail(d::EACCES_);
    if (seg->info.nattch == kMaxNattch) return Sys::fail(d::EMFILE_);
    for (auto& slot : table->attaches) {
      if (!slot.pid) {
        att = &slot;
        break;
      }
    }
    if (!att) return Sys::fail(d::EMFILE_);
    char hp[path::kMax+96];
    if (!backing_path(slot_of(*seg), seg->info.seq, hp, sizeof hp)) return Sys::fail(d::ENAMETOOLONG_);
    file.acquire(open(hp,(rdonly ? O_RDONLY : O_RDWR)|O_CLOEXEC|O_NOFOLLOW));
    if (file.fd<0) return Sys::fail(d::err(errno));
    struct stat st{};
    if (fstat(file.fd,&st) || !S_ISREG(st.st_mode) || st.st_dev!=seg->device ||
        st.st_ino!=seg->inode || uint64_t(st.st_size)!=seg->map_len) return Sys::fail(d::EIO_);
    table->used=std::max(table->used,unsigned(att-table->attaches+1));
    map_len = seg->map_len;
    // Pin the segment while table->lock is released for vm/mmap calls.
    ++seg->info.nattch;
    *att = {pid, id, 0, map_len};
  }

  uint64_t addr = 0;
  int fail_err = 0;
  if (shmaddr == 0) {
    addr = vm::allocate(map_len);
    if (!addr) fail_err = d::ENOMEM_;
  } else {
    addr = rnd ? vm::round_down(shmaddr) : shmaddr;
    if ((addr & (vm::kPage - 1)) || !vm::range_in_guest(addr, map_len) ||
        !vm::claim_if_free(addr, map_len)) {
      addr = 0;
      fail_err = d::EINVAL_;
    }
  }
  if (!fail_err) {
    void* mapped = reuse::map(reinterpret_cast<void*>(addr),map_len,prot,MAP_SHARED|MAP_FIXED,file.fd,0);
    if (mapped == MAP_FAILED) {
      fail_err = d::err(errno);
      vm::release(addr, map_len);
      addr = 0;
    } else {
      vm::mark(addr,map_len,true,prot);
      vm::entry_maximum(addr,map_len,prot);
    }
  }
  shm::Hold h(table->lock);
  if (att->pid!=pid || att->id!=id) return Sys::fail(d::EINTR_);
  if (fail_err) {
    *att = {};
    trim_locked();
    if (seg->info.nattch) --seg->info.nattch;
    if (seg->removed && seg->info.nattch == 0) clear_seg(*seg);
    return Sys::fail(fail_err);
  }
  att->addr = addr;
  ++local_count;
  local_lo.store(std::min(local_lo.load(),addr));
  local_hi.store(std::max(local_hi.load(),addr+map_len));
  local_pid.store(pid,std::memory_order_release);
  vm::sysv_change.store(changed,std::memory_order_release);
  seg->info.lpid = pid;
  seg->info.atime = time(nullptr);
  return Sys::ok(addr);
}

Sys detach(uint64_t addr) {
  if (!addr) return Sys::fail(d::EINVAL_);
  const int32_t pid = proc::self_pid();
  Hold local(g_local_lock);
  uint64_t map_len = 0;
  {
    shm::Hold h(table->lock);
    if (ending()) return Sys::fail(d::EINTR_);
    Attachment* found = nullptr;
    for (auto& att : table->attaches) {
      if (att.pid == pid && att.addr == addr) {
        found = &att;
        break;
      }
    }
    if (!found) return Sys::fail(d::EINVAL_);
    int id = found->id;
    map_len = found->map_len;
    forget_locked(*found);
    *found = {};
    trim_locked();
    if (Seg* s = lookup_slot(id)) {
      if (s->info.nattch) --s->info.nattch;
      s->info.lpid = pid;
      s->info.dtime = time(nullptr);
      if (s->removed && s->info.nattch == 0) clear_seg(*s);
    }
  }
  vm::release(addr, map_len);
  return Sys::ok();
}

Sys control(int id, int command, uint64_t arg) {
  const proc::Cred cred = proc::cred();
  Hold local(g_local_lock);
  shm::Hold h(table->lock);
  if (ending()) return Sys::fail(d::EINTR_);
  Seg* s = lookup_active(id);
  if (!s) return Sys::fail(d::EINVAL_);
  auto& i = s->info;
  switch (command) {
    case Remove: {
      if (cred.euid && cred.euid != i.uid && cred.euid != i.creator) return Sys::fail(d::EPERM_);
      char hp[path::kMax+96];
      if (!backing_path(slot_of(*s),i.seq,hp,sizeof hp)) return Sys::fail(d::ENAMETOOLONG_);
      if (unlink(hp) && errno!=ENOENT) return Sys::fail(d::err(errno));
      s->removed = true;
      i.key = 0;
      i.ctime = time(nullptr);
      if (i.nattch == 0) clear_seg(*s);
      return Sys::ok();
    }
    case Set: {
      if (cred.euid && cred.euid != i.uid && cred.euid != i.creator) return Sys::fail(d::EPERM_);
      Info next{};
      if (!vm::range_in_guest(arg,sizeof next) ||
          copy_local(&next,reinterpret_cast<void*>(arg),sizeof next)!=sizeof next) return Sys::fail(d::EFAULT_);
      if (cred.euid && (next.uid!=i.uid || next.gid!=i.gid)) return Sys::fail(d::EPERM_);
      i.uid = next.uid;
      i.gid = next.gid;
      i.mode = static_cast<uint16_t>(next.mode & 0777);
      i.ctime = time(nullptr);
      return Sys::ok();
    }
    case Stat:
      if (!permitted(i, cred, 4)) return Sys::fail(d::EACCES_);
      return vm::range_in_guest(arg,sizeof i) &&
             copy_local(reinterpret_cast<void*>(arg),&i,sizeof i)==sizeof i ? Sys::ok() : Sys::fail(d::EFAULT_);
    default:
      return Sys::fail(d::EINVAL_);
  }
}

}  // namespace idroid::sysv_shm
