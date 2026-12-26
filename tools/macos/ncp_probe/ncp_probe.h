// SPDX-License-Identifier: GPL-3.0-or-later
// Diagnostic-only include for an isolated SDK 26 build. No guest files are opened.
#pragma once
#include <AbilityKit/native_child_process.h>
#include <hidebug/hidebug.h>
#include <hilog/log.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <thread>
#include <time.h>
#include <unistd.h>

namespace ncp_probe {
constexpr size_t bytes = 64u << 20;
struct Sample {
  int pid, uid, rc, adj;
  long rss, anon, swap, tables, avail, elapsed_us;
  unsigned long long dir, device, rss_limit, as_limit;
  HiDebug_MemoryLimit limits;
};

// Only fixed, non-sensitive counters leave the worker. No paths or file contents.
inline bool read_text(const char* path, char* text, size_t n) {
  int fd = open(path, O_RDONLY | O_CLOEXEC);
  if (fd < 0) return false;
  ssize_t got = read(fd, text, n - 1);
  close(fd);
  if (got <= 0) return false;
  text[got] = 0;
  return true;
}

inline long metric(const char* text, const char* key) {
  auto p = strstr(text, key);
  return p ? strtol(p + strlen(key), nullptr, 10) : -1;
}

inline Sample sample(int rc) {
  Sample s{};
  s.pid = getpid();
  s.uid = getuid();
  s.rc = rc;
  char buf[8192]{};
  read_text("/proc/self/status", buf, sizeof buf);
  s.rss = metric(buf,"VmRSS:");
  s.anon = metric(buf,"RssAnon:");
  s.swap = metric(buf,"VmSwap:");
  s.tables = metric(buf,"VmPTE:");
  s.adj = read_text("/proc/self/oom_score_adj", buf, sizeof buf) ? atoi(buf) : -9999;
  s.avail = read_text("/proc/meminfo", buf, sizeof buf) ? metric(buf,"MemAvailable:") : -1;
  struct stat st{};
  if (!stat("/data/storage/el2/base/files", &st)) {
    s.dir = st.st_ino;
    s.device = st.st_dev;
  }
  struct rlimit lim{};
  if (!getrlimit(RLIMIT_RSS, &lim)) s.rss_limit = lim.rlim_cur;
  if (!getrlimit(RLIMIT_AS, &lim)) s.as_limit = lim.rlim_cur;
  return s;
}

#ifdef MINE_RUNTIME_CHILD
inline long micros() {
  timespec t{};
  clock_gettime(CLOCK_MONOTONIC, &t);
  return t.tv_sec * 1000000L + t.tv_nsec / 1000;
}

inline void* allocate() {
  void* region = mmap(nullptr, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (region != MAP_FAILED) {
    auto* p = static_cast<volatile uint32_t*>(region);
    uint32_t x = 37;
    for (size_t i = 0; i < bytes / sizeof(*p); ++i) {
      x = x * 1664525u + 1013904223u;
      p[i] = x;
    }
  }
  return region;
}

inline bool check(void* region, bool cow) {
  auto* p = static_cast<volatile uint32_t*>(region);
  uint32_t x = 37, diff = 0;
  for (size_t i = 0; i < bytes / sizeof(*p); ++i) {
    x = x * 1664525u + 1013904223u;
    diff |= p[i] ^ ((cow && i < bytes / 4 / sizeof(*p)) ? ~x : x);
  }
  return diff == 0;
}

inline void work(int fd, bool from_fork, void* region = MAP_FAILED) {
  Sample s = sample(0);
  // A post-fork child does not call into the parent's binder runtime.
  if (!from_fork) OH_HiDebug_GetAppMemoryLimit(&s.limits);
  const bool cow = region != MAP_FAILED;
  while (send(fd, &s, sizeof s, MSG_NOSIGNAL) == sizeof s) {
    pollfd event{fd, POLLIN, 0};
    char cmd{};
    if (poll(&event, 1, 45000) <= 0 || recv(fd, &cmd, 1, 0) != 1 || cmd == 'q') break;
    int rc = 0;
    long start = micros();
    if (cmd == 'a' && cow) {
      auto* p = static_cast<volatile uint32_t*>(region);
      for (size_t i = 0; i < bytes / 4 / sizeof(*p); ++i) p[i] = ~p[i];
    } else if (cmd == 'a' && region == MAP_FAILED) {
      region = allocate();
      if (region == MAP_FAILED) rc = errno;
    } else if (cmd == 'v') {
      if (region == MAP_FAILED || !check(region, cow)) rc = EIO;
    } else if (region != MAP_FAILED && (cmd == 'c' || cmd == 'p' || cmd == 'd')) {
      int advice = cmd == 'c' ? MADV_COLD : cmd == 'p' ? MADV_PAGEOUT : MADV_DONTNEED;
      if (madvise(region, bytes, advice) != 0) rc = errno;
    }
    long elapsed = micros() - start;
    s = sample(rc);
    s.elapsed_us = elapsed;
  }
  if (region != MAP_FAILED) munmap(region, bytes);
  close(fd);
}

extern "C" __attribute__((visibility("default"))) void HsmNcpProbe(NativeChildProcess_Args args) {
  auto* f = args.fdList.head;
  if (!f || !f->fdName || strcmp(f->fdName, "lab") || !args.entryParams) return;
  bool cow = !strcmp(args.entryParams,"cow");
  if (cow || !strcmp(args.entryParams,"fork")) {
    void* region = cow ? allocate() : MAP_FAILED;
    if (cow && region == MAP_FAILED) return;
    pid_t child = fork();
    if (!child) { work(f->fd, true, region); _exit(0); }
    close(f->fd);
    if (child > 0) while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {}
    if (cow) {
      OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "HsmNcpLab", "parentIntact=%{public}d", int(check(region, false)));
      munmap(region, bytes);
    }
  } else work(f->fd, false);
}
#else
inline void report(const char* role, const char* phase, const Sample& s, const Sample& main) {
  char line[512];
  snprintf(line, sizeof line,
           "role=%s phase=%s pid=%d uid=%d rc=%d adj=%d rss=%ld anon=%ld swap=%ld pt=%ld avail=%ld "
           "sameDir=%d rlimitRss=%llu rlimitAs=%llu hiRss=%llu hiVss=%llu micros=%ld",
           role, phase, s.pid, s.uid, s.rc, s.adj, s.rss, s.anon, s.swap, s.tables, s.avail,
           !s.dir || !main.dir ? -1 : int(s.dir == main.dir && s.device == main.device),
           s.rss_limit, s.as_limit, (unsigned long long)s.limits.rssLimit,
           (unsigned long long)s.limits.vssLimit, s.elapsed_us);
  OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "HsmNcpLab", "%{public}s", line);
}

struct Worker {
  const char* role;
  bool isolated, own_uid;
  int fd = -1;
  void finish() {
    if (fd < 0) return;
    send(fd, "q", 1, MSG_NOSIGNAL);
    close(fd);
    fd = -1;
  }
  ~Worker() { finish(); }
  void launch() {
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair)) return;
    fd = pair[0];
    char key[] = "lab";
    NativeChildProcess_Fd channel{key, pair[1], nullptr};
    NativeChildProcess_Args args{const_cast<char*>(role), {&channel}};
    int32_t pid = -1;
    const char* entry = "libiharmony_runtime.so:HsmNcpProbe";
    int mode = 0, uid = 0, code = -1;
    if (!isolated) {
      NativeChildProcess_Options options{};
      options.isolationMode = NCP_ISOLATION_MODE_NORMAL;
      code = OH_Ability_StartNativeChildProcess(entry, args, options, &pid);
    } else if (auto* config = OH_Ability_CreateChildProcessConfigs()) {
      mode = OH_Ability_ChildProcessConfigs_SetIsolationMode(config, NCP_ISOLATION_MODE_ISOLATED);
      uid = OH_Ability_ChildProcessConfigs_SetIsolationUid(config, own_uid);
      if (!mode && !uid) code = OH_Ability_StartNativeChildProcessWithConfigs(entry, args, config, &pid);
      OH_Ability_DestroyChildProcessConfigs(config);
    }
    close(pair[1]);
    OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "HsmNcpLab",
                 "launch=%{public}s modeRc=%{public}d uidRc=%{public}d rc=%{public}d pid=%{public}d",
                 role, mode, uid, code, pid);
    if (code || pid <= 0) finish();
  }
  void collect(const char* phase, const Sample& main) {
    if (fd < 0) return;
    pollfd event{fd, POLLIN, 0};
    Sample result{};
    if (poll(&event, 1, 5000) <= 0 || recv(fd, &result, sizeof result, 0) != sizeof result) {
      OH_LOG_Print(LOG_APP, LOG_WARN, 0x1200, "HsmNcpLab", "unavailable=%{public}s", role);
      finish();
    } else report(role, phase, result, main);
  }
};

inline void run() {
  sleep(4);
  Sample host = sample(0);
  if (host.avail < 2048 * 1024) {
    OH_LOG_Print(LOG_APP, LOG_WARN, 0x1200, "HsmNcpLab", "stopped=low_or_unknown_available");
    return;
  }
  OH_HiDebug_GetAppMemoryLimit(&host.limits);
  report("host", "base", host, host);
  Worker workers[] = {{"fork",false,false},{"normal",false,false},{"sandbox",true,false},
                      {"uidA",true,true},{"uidB",true,true},{"cow",false,false}};
  for (auto& w : workers) {
    w.launch();
    w.collect("base", host);
  }
  struct Phase { char cmd; const char* name; unsigned wait; };
  const Phase phases[] = {{'a',"touched",3}, {'v',"warmRead",1}, {'s',"idle",12}, {'c',"cold",0},
                          {'s',"afterCold",6}, {'p',"pageout",0}, {'s',"afterPageout",12},
                          {'v',"readback",1}, {'v',"reread",1},
                          {'d',"discard",0}, {'s',"released",3}};
  for (auto [cmd,name,delay] : phases) {
    sleep(delay);
    auto current = sample(0);
    if (current.avail < 2048 * 1024) {
      OH_LOG_Print(LOG_APP, LOG_WARN, 0x1200, "HsmNcpLab", "stopped=low_or_unknown_available");
      break;
    }
    for (auto& w : workers) if (w.fd >= 0 && send(w.fd,&cmd,1,MSG_NOSIGNAL) != 1) w.finish();
    for (auto& w : workers) w.collect(name, host);
  }
  for (auto& w : workers) w.finish();
  OH_LOG_Print(LOG_APP, LOG_INFO, 0x1200, "HsmNcpLab", "done=1");
}
inline void start_once() {
  static std::once_flag once;
  std::call_once(once, [] { std::thread(run).detach(); });
}
#endif
} // namespace ncp_probe
