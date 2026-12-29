// SPDX-License-Identifier: GPL-3.0-or-later
// Darwin terminal endpoints for guests running without host devpts. Included by bsd.cpp.
#pragma once
#include <poll.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include "host_memory.h"
#include "shm.h"

namespace idroid::macpty {
struct Attr {
  uint64_t input, output, control, local;
  unsigned char cc[20];
  uint64_t ispeed, ospeed;
};
static_assert(sizeof(Attr) == 72);
struct Settings {
  shm::Lock lock;
  Attr attr;
  uint16_t size[4];
  int group, session;
  unsigned flush, output_flush;
  // Absolute positions on the slave input stream. An empty canonical EOF
  // needs to wake poll/read once, without closing the terminal or using a
  // reserved input byte. All values are protected by lock.
  uint64_t sent, consumed;
  static constexpr size_t max_eof = 256;
  uint64_t eof[max_eof];
  unsigned head, count;
  void drop_unsent() {
    while (count && eof[(head + count - 1) % max_eof] >= sent) --count;
  }
  void request_flush(int directions) {
    // Darwin TIOCFLUSH uses FREAD/FWRITE. Zero means both directions.
    if (!directions || (directions & 1)) ++flush;
    if (!directions || (directions & 2)) ++output_flush;
  }
};
struct Endpoint {
  Settings* state;
  ino_t master, slave;
  int broker[2], pending;
  pid_t owner;
  char name[32];
};
static Endpoint slots[16];
static shm::Lock table;
static std::atomic<bool> enabled;
static std::atomic<int> controlling{-1};

static trap::Sys create_session() {
  // TIOCSCTTY takes the PTY table before the process lock too. Keep
  // open endpoints usable while detaching only this process's /dev/tty.
  shm::Hold hold(table);
  auto result = proc::set_group(0, 0, true);
  if (!result.err) controlling = -1;
  return result;
}

static bool matches(const Endpoint& e, const struct stat& st) {
  return e.state && S_ISSOCK(st.st_mode) && (st.st_ino == e.slave || st.st_ino == e.master);
}
static Endpoint* lookup(int fd, bool* master) { // table held
  struct stat st;
  if (fstat(fd, &st) < 0 || !S_ISSOCK(st.st_mode)) return nullptr;
  for (auto& e : slots) if (matches(e, st)) {
    *master = st.st_ino == e.master;
    return &e;
  }
  return nullptr;
}
static bool reserved(int fd) {
  if (!enabled || fd < 0) return false;
  shm::Hold hold(table);
  for (auto& e : slots)
    if (e.state && (fd == e.pending || fd == e.broker[0] || fd == e.broker[1])) return true;
  return false;
}

// Use the original socket for readiness. Never sleep with the shared lock
// held, even when two children are blocked on the same controlling terminal.
static ssize_t read_input(Settings& s, int fd, const iovec* vectors, int count) {
  iovec local[16];
  int first, chunk;
  do {
    chunk = count > 16 ? 16 : count;
    const size_t bytes = size_t(chunk) * sizeof(iovec);
    if (copy_local(local, vectors, bytes) != ssize_t(bytes)) { errno = EFAULT; return -1; }
    first = 0;
    while (first < chunk && !local[first].iov_len) ++first;
    vectors += chunk;
    count -= chunk;
  } while (first == chunk && count);
  if (first == chunk) return 0;
#if defined(__OHOS__) && defined(MINE_TECH_PREVIEW)
  // Interactive shells can wait here without ever subscribing to kqueue.
  // Start the existing task watcher before blocking, outside the PTY lock.
  ipc::watch_service_sleep();
#endif
  for (;;) {
    char token;
    ssize_t ready = recv(fd, &token, 1, MSG_PEEK);
    if (ready <= 0) return ready;
    shm::Hold guard(s.lock);
    uint64_t limit = s.count ? s.eof[s.head] - s.consumed : UINT64_MAX;
    if (!limit) {
      ssize_t n = recv(fd, &token, 1, MSG_DONTWAIT);
      if (n != 1) return n;
      ++s.consumed;
      s.head = (s.head + 1) % Settings::max_eof;
      --s.count;
      return 0;
    }
    msghdr msg{};
    msg.msg_iov = local + first;
    for (int i = first; i < chunk && limit; ++i) {
      if (local[i].iov_len > limit) local[i].iov_len = limit;
      limit -= local[i].iov_len;
      ++msg.msg_iovlen;
    }
    ssize_t n = recvmsg(fd, &msg, MSG_DONTWAIT);
    if (n < 0 && errno == EAGAIN) continue;
    if (n > 0) s.consumed += n;
    return n;
  }
}
static Settings* input_for(int fd) {
  const int index = controlling.load();
  if (index < 0) return nullptr;
  auto& e = slots[index];
  struct stat st;
  return e.state && !fstat(fd, &st) && S_ISSOCK(st.st_mode) && st.st_ino == e.slave
      ? e.state : nullptr;
}
static ssize_t read_bytes(int fd, void* buffer, size_t size) {
  if (size) if (auto* s = input_for(fd)) {
    iovec v{buffer, size};
    return read_input(*s, fd, &v, 1);
  }
  return read(fd, buffer, size);
}
static ssize_t read_vectors(int fd, const iovec* v, int count) {
  if (count > 0 && count <= 1024) if (auto* s = input_for(fd))
    return read_input(*s, fd, v, count);
  return readv(fd, v, count);
}
static void close_private(Endpoint& e) {
  for (int& fd : e.broker) { if (fd >= 0) close(fd); fd = -1; }
  if (e.pending >= 0) close(e.pending);
  e.pending = -1;
}
static void after_fork() {
  // A sibling can be in setsid even before the first terminal opens.
  table.s_ = 0;
  if (!enabled) return;
  for (auto& e : slots) if (e.state && e.owner != getpid()) close_private(e);
}
static void release(Endpoint& e) { // caller holds table
  close_private(e);
  munmap(e.state, sizeof(Settings));
  e.state = nullptr;
}
// Each direction has its own bounded queue. Never block in send while the
// opposite direction might need to drain. An idle terminal sleeps in poll.
struct Queue {
  char data[32768];
  size_t n = 0;
  void put(char c) { data[n++] = c; }
  void output(char c, const Attr& a) {
    if (c == '\n' && (a.output & 3) == 3) put('\r');
    put(c);
  }
  bool send_to(int fd) {
    ssize_t w = send(fd, data, n, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (w <= 0) return w < 0 && (errno == EINTR || errno == EAGAIN);
    n -= w;
    if (n) memmove(data, data + w, n);
    return true;
  }
};

static void* pump(void* ctx) {
  auto& e = *static_cast<Endpoint*>(ctx);
  auto& s = *e.state;
  Queue out, in;
  char line[4096], bytes[2048];
  size_t used = 0;
  unsigned flush = 0, output_flush = 0;
  bool ended = false;
  while (!ended || out.n) {
    bool accept = !ended && out.n <= 16384 && in.n <= 16384;
    pollfd p[2] = {
      {e.broker[0], short((accept ? POLLIN : 0) | (out.n ? POLLOUT : 0)), 0},
      {ended ? -1 : e.broker[1], short((out.n <= 16384 ? POLLIN : 0) | (in.n ? POLLOUT : 0)), 0}
    };
    // A child changing termios shares Settings but owns neither broker fd.
    // Recheck only while a canonical prefix is waiting for a delimiter.
    // With no partial line an idle terminal still sleeps indefinitely.
    if (poll(p, 2, used && !ended ? 25 : -1) < 0) { if (errno == EINTR) continue; break; }
    if (p[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
    Attr a;
    int group, session;
    {
      shm::Hold h(s.lock);
      a = s.attr;
      group = s.group;
      session = s.session;
      if (s.output_flush != output_flush) {
        out.n = 0;
        output_flush = s.output_flush;
      }
      if (s.flush != flush) {
        used = in.n = 0;
        s.drop_unsent();
        flush = s.flush;
      } else if (used && !(a.local & 256)) {
        // A shell entering character mode must receive previously echoed
        // typeahead first, without echoing the prefix a second time.
        memcpy(in.data + in.n, line, used);
        in.n += used;
        used = 0;
      }
      if ((p[1].revents & POLLOUT) && in.n) {
        size_t before = in.n;
        if (!in.send_to(p[1].fd)) ended = true;
        s.sent += before - in.n;
      }
    }
    if ((p[0].revents & POLLOUT) && out.n && !out.send_to(p[0].fd)) break;
    if (p[1].revents & (POLLIN | POLLHUP | POLLERR | POLLNVAL)) {
      if (out.n > 16384) continue;
      ssize_t n = recv(p[1].fd, bytes, sizeof bytes, MSG_DONTWAIT);
      if (!n || (n < 0 && errno != EINTR && errno != EAGAIN)) ended = true;
      for (ssize_t i = 0; i < n; i++) out.output(bytes[i], a);
    }
    if (!(p[0].revents & POLLIN) || ended) continue;
    ssize_t n = recv(p[0].fd, bytes, sizeof bytes, MSG_DONTWAIT);
    if (n <= 0) { if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue; break; }
    const bool echo = a.local & 8, canonical = a.local & 256;
    for (ssize_t i = 0; i < n; ++i) {
      unsigned char c = bytes[i];
      if (c == '\r') {
        if (a.input & 128) continue;
        if (a.input & 256) c = '\n';
      } else if (c == '\n' && (a.input & 64)) c = '\r';
      auto control = [&](int k) { return c != 255 && c == a.cc[k]; };
      if ((a.local & 128) && (control(8) || control(9) || control(10))) {
        used = 0;
        if (control(8) || control(10)) {
          int sig = control(8) ? SIGINT : SIGTSTP;
          int delivered = proc::signal_terminal_job(session, group, e.slave, sig);
          ILOG(kLoad, "macOS PTY signal %d session %d foreground %d delivered %d",
               sig, session, group, delivered);
        }
        if (echo) { out.put('^'); out.put(c ^ 64); out.output('\n', a); }
        continue;
      }
      if (!canonical) {
        in.put(c);
        if (echo) out.output(c, a);
        continue;
      }
      if (control(3) || control(5) || control(4)) {
        if (used) {
          if (control(5)) used = 0;
          else {
            do { --used; } while (used && (line[used] & 0xc0) == 0x80);
            if (control(4)) while (used && line[used - 1] != ' ') --used;
          }
          if (echo) { out.put('\b'); out.put(' '); out.put('\b'); }
        }
        continue;
      }
      bool eof = control(0), done = eof || c == '\n' || control(1) || control(2);
      if (!eof && (done || used < sizeof(line) - 1)) {
        line[used++] = c;
        if (echo || (c == '\n' && (a.local & 16))) out.output(c, a);
      }
      if (done) {
        if (eof && !used) {
          shm::Hold h(s.lock);
          if (s.count < Settings::max_eof) {
            s.eof[(s.head + s.count) % Settings::max_eof] = s.sent + in.n;
            ++s.count;
            in.put(0);
          }
        }
        for (size_t j = 0; j < used; ++j) in.put(line[j]);
        used = 0;
      }
    }
  }
  shm::Hold hold(table);
  release(e);
  return nullptr;
}

static int open_master(int flags) {
  shm::Hold hold(table);
  for (auto& e : slots) if (!e.state) {
    int m[2], s[2];
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, m)) return -1;
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, s)) {
      int saved = errno;
      close(m[0]); close(m[1]); errno = saved;
      return -1;
    }
    struct stat a{}, b{};
    void* mem = mmap(nullptr, sizeof(Settings), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (mem == MAP_FAILED || fstat(m[0], &a) || fstat(s[0], &b)) {
      int saved = errno;
      if (mem != MAP_FAILED) munmap(mem, sizeof(Settings));
      close(m[0]); close(m[1]); close(s[0]); close(s[1]); errno = saved;
      return -1;
    }
    e = {new(mem) Settings{}, a.st_ino, b.st_ino, {m[1], s[1]}, s[0], getpid(), {}};
    snprintf(e.name, sizeof e.name, "/dev/ttys%03d", int(&e - slots));
    e.state->attr = {0x6b02, 3, 0x4b00, 0x5cf,
      {4,255,255,127,23,21,18,255,3,28,26,25,17,19,22,15,1,0,20,255}, 9600, 9600};
    e.state->size[0] = 24; e.state->size[1] = 80;
    if (!(flags & O_CLOEXEC)) fcntl(m[0], F_SETFD, 0);
    if (flags & O_NONBLOCK) fcntl(m[0], F_SETFL, O_NONBLOCK);
    enabled = true;
    pthread_t th;
    int error = create_host_thread(&th, nullptr, pump, &e);
    if (error) { release(e); close(m[0]); errno = error; return -1; }
    pthread_detach(th);
    ILOG(kLoad, "macOS PTY master pid %d fd %d %s", proc::self_pid(), m[0], e.name);
    return m[0];
  }
  errno = ENOSPC;
  return -1;
}

static int open_slave(const char* path, int flags) {
  shm::Hold hold(table);
  for (auto& e : slots) if (e.state && (!strcmp(path, e.name) ||
      (controlling == &e - slots && !strcmp(path, "/dev/tty")))) {
    int fd = e.pending;
    const bool first = fd >= 0;
    if (fd >= 0) e.pending = -1;
    else {
      for (int i = 0; i < 1024; ++i) {
        struct stat st;
        if (!fstat(i, &st) && matches(e, st) && st.st_ino == e.slave) { fd = dup(i); break; }
      }
    }
    if (fd < 0) break;
    fcntl(fd, F_SETFD, flags & O_CLOEXEC ? FD_CLOEXEC : 0);
    // dup() shares the open file description, so reopening /dev/tty must
    // not switch the shell's inherited stdin to non-blocking mode.
    if (first && (flags & O_NONBLOCK)) fcntl(fd, F_SETFL, O_NONBLOCK);
    ILOG(kLoad, "macOS PTY slave pid %d fd %d %s", proc::self_pid(), fd, path);
    return fd;
  }
  errno = ENXIO;
  return -1;
}
static bool device(const char* path, struct stat& st) {
  if (!enabled || (path ? strncmp(path, "/dev/tty", 8) != 0 : !S_ISSOCK(st.st_mode))) return false;
  shm::Hold hold(table);
  for (auto& e : slots) if (e.state && (path ?
      (!strcmp(path, e.name) || (!strcmp(path, "/dev/tty") && controlling == &e - slots)) : matches(e, st))) {
    if (path) { st = {}; st.st_ino = e.slave; st.st_nlink = 1; }
    st.st_mode = S_IFCHR | 0620;
    st.st_rdev = (16 << 24) | int(&e - slots);
    st.st_uid = proc::cred().euid;
    st.st_gid = 4;
    return true;
  }
  return false;
}
static bool get_path(int fd, char* result) {
  if (!enabled) return false;
  shm::Hold hold(table);
  bool master;
  auto* e = lookup(fd, &master);
  if (e) strcpy(result, master ? "/dev/ptmx" : e->name);
  return e != nullptr;
}

static bool control(int fd, uint32_t cmd, uint64_t addr, trap::Sys* result) {
  if (!enabled || ((cmd >> 8) & 255) != 't') return false;
  shm::Hold hold(table);
  bool master;
  auto* e = lookup(fd, &master);
  if (!e) return false;
  auto& s = *e->state;
  shm::Hold guard(s.lock);
  void* p = reinterpret_cast<void*>(addr);
  size_t length = (cmd >> 16) & 0x1fff;
  if (length && !vm::range_in_guest(addr, length)) {
    *result = trap::Sys::fail(darwin::EFAULT_); return true;
  }
  *result = trap::Sys::ok();
  switch (cmd) {
    case 0x20007454: case 0x20007452:
      if (!master) *result = trap::Sys::fail(darwin::ENOTTY_);
      break;
    case 0x40807453: strcpy(static_cast<char*>(p), e->name); break;
    case 0x40487413: memcpy(p, &s.attr, 72); break;
    case 0x80487414: case 0x80487415: case 0x80487416:
      memcpy(&s.attr, p, 72);
      if (cmd == 0x80487416) ++s.flush;
      break;
    case 0x40087468: memcpy(p, s.size, 8); break;
    case 0x80087467: memcpy(s.size, p, 8); break;
    case 0x20007461:
      if (master) { *result = trap::Sys::fail(darwin::ENOTTY_); break; }
      controlling = int(e - slots);
      s.group = s.session = proc::self_pid();
      proc::set_controlling_tty(e->slave, (16 << 24) | controlling);
      ILOG(kLoad, "macOS PTY controlling pid %d %s", s.group, e->name);
      break;
    case 0x40047477: memcpy(p, &s.group, 4); break;
    case 0x80047476: {
      int group;
      if (copy_local(&group, p, sizeof group) != sizeof group)
        *result = trap::Sys::fail(darwin::EFAULT_);
      else {
        s.group = group;
        proc::set_tty_foreground(s.session, e->slave, s.group);
      }
      break;
    }
    case 0x4004741a: memset(p, 0, 4); break;
    case 0x8004741b:
      if (*static_cast<int*>(p) != 0) *result = trap::Sys::fail(darwin::EINVAL_);
      break;
    case 0x80047410: {
      int directions;
      if (copy_local(&directions, p, sizeof directions) != sizeof directions)
        *result = trap::Sys::fail(darwin::EFAULT_);
      else
        s.request_flush(directions);
      break;
    }
    case 0x2000745e: break; // TIOCDRAIN
    default:
      ILOG(kLoad, "macOS PTY unsupported ioctl %#x pid %d", cmd, proc::self_pid());
      *result = trap::Sys::fail(darwin::ENOTTY_);
  }
  return true;
}
} // namespace idroid::macpty
