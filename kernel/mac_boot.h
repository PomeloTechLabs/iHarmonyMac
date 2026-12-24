// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <string_view>
#include <sys/socket.h>

namespace idroid::boot {
// The renderer is process-wide. A guest retry must use the exact display
// chosen by the host, even when next-boot preferences have changed.
struct Display {
  bool compatibility = false, small = false, readback = false;
  static constexpr Display select(bool compatible, bool small, bool readback) {
    return {compatible, compatible || small, compatible || readback};
  }
  constexpr bool operator==(const Display&) const = default;

  // Preserve the 0/1 warmup policy on the worker channel. The higher bit
  // carries the negotiated framebuffer size, not a second config lookup.
  constexpr char worker_profile(bool legacy) const {
    return char('0' + (small ? 2 : 0) + (legacy || compatibility ? 1 : 0));
  }
  static constexpr bool worker_small(std::string_view profile) {
    return profile == "2" || profile == "3";
  }
  static constexpr bool defer_web(std::string_view profile) {
    return profile == "1" || profile == "3";
  }
};

// The read-only job preflight logs com.apple.WindowServer.plist before
// launchd has forked even once. It must not disable early recovery.
inline bool display_started(std::string_view line) {
  return line.find("framebuffer first scanout: swap ") != std::string_view::npos ||
         (line.find("exec /System/Library/") != std::string_view::npos &&
          line.find("/WindowServer: dyld ") != std::string_view::npos);
}

// Native child to host only. The reverse direction carries memory pressure.
// Recovery must never depend on matching a guest log line.
inline constexpr uint8_t first_fork_failed = 0x51;
struct LoginNotice {
  uint64_t kind = 0x52;
  int64_t ms = 0;
};
inline int64_t steady_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}
inline bool notify_login_stall(int fd,bool window=false) {
  LoginNotice note{window ? 0x53u : 0x52u,steady_ms()};
  return fd >= 0 && send(fd,&note,sizeof note,MSG_NOSIGNAL | MSG_DONTWAIT) == sizeof note;
}
inline bool exhausted(int error, int pid, unsigned forks, int status, std::string_view image) {
  return error == EAGAIN && pid == 1 && forks == 0 && status == 5 && image == "/sbin/launchd";
}
inline bool report(int fd) {
  return fd >= 0 && send(fd, &first_fork_failed, 1, MSG_NOSIGNAL | MSG_DONTWAIT) == 1;
}
inline bool confirmed(int fd) {
  uint8_t note[2]{};
  return fd >= 0 && recv(fd, note, sizeof note, MSG_DONTWAIT) == 1 && note[0] == first_fork_failed;
}

// Serialized by the host session mutex. One reservation covers GPU startup,
// native child creation and the optional retry interval.
struct Session {
  bool running = false;
  int32_t pid = -1;
  bool stopping = false, retried = false;
  bool fresh_login = false, login_restart = false, window_restart = false;
  int32_t early_pid = -1, early_status = 0;
  int64_t absent_since_ms = -1;

  bool reserve() {
    if (running) return false;
    *this = {};
    running = true;
    return true;
  }
  int32_t stop() {
    if (!running) return -1;
    stopping = true;
    return pid;
  }
  // The native child exit callback can be lost on an explicit stop.
  // A slow child, an inaccessible PID and a pending launch remain reserved.
  // Called with the session mutex held, using the monotonic clock.
  bool stopped_without_callback(int64_t now, int probe_error) {
    if (!running || !stopping || pid<=0 || probe_error!=ESRCH) {
      absent_since_ms=-1;
      return false;
    }
    if (absent_since_ms<0 || now<absent_since_ms) absent_since_ms=now;
    if (now-absent_since_ms<2000) return false;
    running=false;
    return true;
  }
  bool accept_exit(int32_t child, int32_t status) {
    if (!running || child <= 0) return false;
    if (pid < 0) {
      // A short task may finish before the start API returns.
      early_pid = child;
      early_status = status;
      return false;
    }
    return child == pid;
  }
  // Only the native supervisor can send this notice. A log message, a slow
  // pipeline or a blank display alone must never terminate a session.
  bool needs_login_restart(int fd, std::string_view mode, int stage, bool window=false) const {
    if (!running || pid <= 0 || stopping || retried || login_restart || window_restart ||
        (window ? stage!=4 : (!fresh_login || stage!=3)) ||
        mode != "macos-native-full-desktop" || fd < 0) return false;
    LoginNotice note;
    if (recv(fd,&note,sizeof note,MSG_DONTWAIT | MSG_PEEK) != sizeof note ||
        note.kind != (window ? 0x53u : 0x52u))
      return false;
    const auto now = steady_ms();
    return note.ms > 0 && note.ms <= now && now - note.ms < 3000;
  }
  bool finish(int32_t status, bool reason, std::string_view mode, int stage) {
    const bool fork_failure = status == 5 && reason && stage < 3 &&
        (mode == "macos-native-ui-test" || mode == "macos-native-full-desktop");
    const bool login = ((fresh_login && login_restart) || (window_restart && stage==4)) && status == SIGTERM &&
        mode == "macos-native-full-desktop";
    const bool retry = running && pid > 0 && !stopping && !retried && (fork_failure || login);
    running = retry;
    if (retry) {
      retried = true;
      pid = early_pid = -1;
    }
    return retry;
  }
};
} // namespace idroid::boot
