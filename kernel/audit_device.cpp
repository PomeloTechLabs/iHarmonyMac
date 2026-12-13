// SPDX-License-Identifier: GPL-3.0-or-later
#include "audit_device.h"

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>
#include <cerrno>
#include <cstring>

#include "darwin.h"
#include "host_memory.h"
#include "log.h"
#include "shm.h"
#include "signals.h"
#include "vm.h"

namespace idroid::audit_device {
namespace {
namespace d = darwin;
using trap::Sys;

// OpenBSM header32, session arguments, subject32[_ex], return32 and trailer.
// Emit network byte order even on a little-endian host. libbsm reads the
// five-byte prefix separately, so the descriptor must be a byte stream.
struct Record {
  unsigned char bytes[160];
  unsigned len;

  void byte(uint8_t n) { bytes[len++] = n; }
  void word(uint16_t n) { byte(n >> 8); byte(n); }
  void number(uint32_t n) { word(n >> 16); word(n); }
  template<size_t N> void label(const char (&name)[N]) {
    word(N);
    memcpy(bytes + len, name, N);
    len += N;
  }
};

Record encode(Event event, const proc::AuditInfo& a, int32_t pid, const proc::Cred& cr) {
  Record r{};
  timeval now{};
  gettimeofday(&now, nullptr);
  r.byte(0x14); r.number(0); r.byte(11); r.word(event); r.word(0);
  r.number(now.tv_sec); r.number(now.tv_usec / 1000);
  r.byte(0x71); r.byte(1); r.number(a.flags >> 32); r.number(a.flags); r.label("sflags");
  r.byte(0x2d); r.byte(2); r.number(a.masks[0]); r.label("am_success");
  r.byte(0x2d); r.byte(3); r.number(a.masks[1]); r.label("am_failure");
  const bool v6 = a.terminal_address_type == 16;
  r.byte(v6 ? 0x7a : 0x24);
  r.number(a.audit_uid); r.number(cr.euid); r.number(cr.egid);
  r.number(cr.ruid); r.number(cr.rgid); r.number(pid); r.number(a.session);
  r.number(a.terminal_device);
  if (v6) r.number(16);
  const unsigned size = v6 ? 16 : 4;
  memcpy(r.bytes + r.len, a.terminal_address, size);
  r.len += size;
  r.byte(0x27); r.byte(0); r.number(0);
  r.byte(0x13); r.word(0xb105);
  const unsigned length = r.len + 4;
  r.number(length);
  r.bytes[4] = static_cast<unsigned char>(length);  // always < 160
  return r;
}

// Producers run in different native processes. Queue events at source, so a
// later change of subscription can never expose historical events.
constexpr unsigned kDepth = 64;
struct Reader {
  ino_t inode;
  pid_t owner;
  uint32_t session;
  bool all;
  int writer;
  unsigned head, count;
  uint64_t drops;
  std::atomic<uint32_t> ready;
  Record pending[kDepth];
};
struct Table {
  shm::Lock lock;
  Reader readers[16];
};
Table* table;

void* pump(void* arg) {
  auto& s = *static_cast<Reader*>(arg);
  pollfd peer{s.writer, 0, 0};
  for (;;) {
    if (poll(&peer, 1, 0) > 0 && peer.revents) break;
    Record r{};
    uint32_t seq;
    {
      shm::Hold guard(table->lock);
      seq = s.ready.load();
      if (s.count) {
        r = s.pending[s.head++ % kDepth];
        --s.count;
      }
    }
    if (!r.len) {
      shm::wait(&s.ready, seq, 500000000);
      continue;
    }
    ssize_t n;
    do {
      n = send(peer.fd, r.bytes, r.len, MSG_NOSIGNAL | MSG_DONTWAIT);
    } while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EAGAIN) {
      shm::Hold guard(table->lock);
      ++s.drops;
    } else if (n != static_cast<ssize_t>(r.len)) break;
  }
  close(peer.fd);
  shm::Hold guard(table->lock);
  s.owner = 0;
  return nullptr;
}
}  // namespace

void init() { table = shm::make<Table>(); }

void publish(Event type, const proc::AuditInfo& a, int32_t pid, const proc::Cred& cr) {
  if (!table) return;
  const Record record = encode(type, a, pid, cr);
  shm::Hold guard(table->lock);
  for (auto& s : table->readers) {
    if (!s.owner || (!s.all && s.session != a.session)) continue;
    if (s.count == kDepth) { ++s.drops; continue; }
    s.pending[(s.head + s.count++) % kDepth] = record;
    shm::wake_all(&s.ready);
  }
}

int open_device(int flags) {
  if (!table || (flags & O_ACCMODE) != O_RDONLY) { errno = EACCES; return -1; }
  const uint32_t session = proc::audit_info().session;
  int pair[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair)) return -1;
  struct stat st{};
  int error = EMFILE;
  if (fstat(pair[0], &st) ||
      ((flags & O_NONBLOCK) && fcntl(pair[0], F_SETFL, O_NONBLOCK) < 0)) {
    error = errno;
  } else {
    shutdown(pair[0], SHUT_WR);
    shm::Hold guard(table->lock);
    for (auto& s : table->readers) {
      if (s.owner && (kill(s.owner, 0) == 0 || errno != ESRCH)) continue;
      s.owner = getpid();
      s.inode = st.st_ino;
      s.session = session;
      s.all = false;
      s.head = s.count = s.drops = 0;
      s.writer = pair[1];
      pthread_t worker;
      error = create_host_thread(&worker, nullptr, pump, &s);
      if (error) { s.owner = 0; break; }
      pthread_detach(worker);
      ILOG(kLoad, "macOS audit stream open pid %d session %u", proc::self_pid(), session);
      return pair[0];
    }
  }
  close(pair[0]); close(pair[1]);
  errno = error;
  return -1;
}

bool ioctl(int fd, uint32_t command, uint64_t arg, Sys* result) {
  constexpr uint32_t getAll = 0x40045364, setAll = 0x80045365;
  if (!table || (command != getAll && command != setAll)) return false;
  struct stat st{};
  if (fstat(fd, &st) || !S_ISSOCK(st.st_mode)) return false;
  shm::Hold guard(table->lock);
  for (auto& s : table->readers) {
    if (!s.owner || s.inode != st.st_ino) continue;
    if (proc::cred().euid != 0) { *result = Sys::fail(d::EPERM_); return true; }
    uint32_t value = s.all;
    auto* user = reinterpret_cast<void*>(arg);
    if (!vm::range_in_guest(arg, sizeof(value)) ||
        (command == setAll ? copy_local(&value, user, sizeof(value))
                           : copy_local(user, &value, sizeof(value))) != sizeof(value)) {
      *result = Sys::fail(d::EFAULT_);
      return true;
    }
    if (command == setAll) s.all = value != 0;
    ILOG(kLoad, "macOS audit stream pid %d all %d", proc::self_pid(), s.all);
    *result = Sys::ok();
    return true;
  }
  return false;
}
}  // namespace idroid::audit_device
