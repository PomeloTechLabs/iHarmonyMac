// SPDX-License-Identifier: GPL-3.0-or-later

#include "log.h"

#include <sys/stat.h>

#include <cstring>

#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace idroid {

// Silent by default (pass --log missing,trap,... to enable): unbuffered kMissing writes
// otherwise emit hundreds of thousands of lines per boot. Fatal/crash/dump logf() lines
// are unconditional.
uint32_t g_log_mask = 0;
char g_log_only[256];
namespace {
uint32_t g_full = 0;
}
uint32_t g_log_full_mask() { return g_full; }

const char* macos_identity_observer = nullptr;
const char* macos_sample_program = nullptr;
#if defined(__OHOS__) && !defined(NDEBUG)
const char* macos_url_service = nullptr;
const char* macos_settings_io = nullptr;
const char* macos_wait_program = nullptr;
#endif
void log_program(const char* base) {
#if defined(__OHOS__) && !defined(NDEBUG)
  macos_wait_program = !getenv("MINE_TEST_UI_WAITS") ? nullptr :
                       !strcmp(base, "System Settings") ? "Settings" :
                       !strcmp(base, "GeneralSettings") ? "GeneralSettings" :
                       !strcmp(base, "Storage") ? "Storage" :
                       !strcmp(base, "AccessibilitySettingsExtension") ? "Accessibility" :
                       !strcmp(base, "AboutExtension") ? "AboutExtension" :
                       !strcmp(base, "Safari") ? "Safari" :
                       !strcmp(base, "Dock") ? "Dock" :
                       !strcmp(base, "com.apple.WebKit.GPU") ? "WebGPU" :
                       !strcmp(base, "com.apple.WebKit.WebContent") ? "WebContent" : nullptr;
  macos_url_service = !getenv("MINE_TEST_URL_SAMPLE") ? nullptr :
                      !strcmp(base, "nsurlsessiond") ? "nsurlsessiond" :
                      !strcmp(base, "networkserviceproxy") ? "networkserviceproxy" : nullptr;
  macos_settings_io = !getenv("MINE_TEST_SETTINGS_IO") ? nullptr :
                      !strcmp(base, "GeneralSettings") ? "GeneralSettings" :
                      !strcmp(base, "Storage") ? "Storage" :
                      !strcmp(base, "AccessibilitySettingsExtension") ? "Accessibility" :
                      !strcmp(base, "AboutExtension") ? "AboutExtension" :
                      !strcmp(base, "DisplaysExt") ? "DisplaysExt" :
                      !strcmp(base, "secinitd") ? "secinitd" :
                      !strcmp(base, "containermanagerd") ? "containermanagerd" : nullptr;
#endif
  macos_sample_program = !strcmp(base, "GeneralSettings") ? "GeneralSettings" :
                         !strcmp(base, "Storage") ? "Storage" :
                         !strcmp(base, "AccessibilitySettingsExtension") ? "Accessibility" :
                         !strcmp(base, "AboutExtension") ? "AboutExtension" :
                         !strcmp(base, "DisplaysExt") ? "DisplaysExt" :
                         !strcmp(base, "Appearance") ? "Appearance" :
                         !strcmp(base, "MenuBarAgent") ? "MenuBarAgent" :
                         !strcmp(base, "System Settings") ? "System Settings" :
                         !strcmp(base, "iconservicesagent") ? "iconservicesagent" :
                         !strcmp(base, "KernelEventAgent") ? "KernelEventAgent" :
                         !strcmp(base, "lsd") ? "lsd" :
                         !strcmp(base, "launchd") ? "launchd" :
                         !strcmp(base, "rootless-init") ? "rootless-init" :
                         !strcmp(base, "Dock") ? "Dock" :
                         !strcmp(base, "pboard") ? "pboard" :
                         !strcmp(base, "Finder") ? "Finder" :
                         !strcmp(base, "UserAccountUpdater") ? "UserAccountUpdater" :
                         !strcmp(base, "ScreenTimeUAUTool") ? "ScreenTimeUAUTool" :
                         !strcmp(base, "ScreenTimeAgent") ? "ScreenTimeAgent" :
                         !strcmp(base, "UsageTrackingAgent") ? "UsageTrackingAgent" :
                         !strcmp(base, "ScreenTimeSettingsAgent") ? "ScreenTimeSettingsAgent" :
                         !strcmp(base, "dasd") ? "dasd" :
                         !strcmp(base, "WindowManager") ? "WindowManager" :
                         !strcmp(base, "SystemUIServer") ? "SystemUIServer" :
                         !strcmp(base, "WindowServer") ? "WindowServer" :
                         !strcmp(base, "loginwindow") ? "loginwindow" :
                         !strcmp(base, "SetupAssistantSpringboard") ? "SetupAssistantSpringboard" :
                         !strcmp(base, "Setup Assistant") ? "Setup Assistant" :
                         !strcmp(base, "SecurityAgent") ? "SecurityAgent" :
                         !strcmp(base, "authd") ? "authd" : nullptr;
  macos_identity_observer = !strcmp(base, "diskimagescontroller") ? "diskimagescontroller" :
                            !strcmp(base, "diskimagesiod") ? "diskimagesiod" :
                            !strcmp(base, "SecurityAgent") ? "SecurityAgent" :
                            !strcmp(base, "authd") ? "authd" :
                            !strcmp(base, "mine-identity") ? "probe" : nullptr;
  if (!g_log_only[0]) return;
  if (!g_full) g_full = g_log_mask;
  constexpr uint32_t kDetail = static_cast<uint32_t>(Log::kTrap) | static_cast<uint32_t>(Log::kEnter) |
                               static_cast<uint32_t>(Log::kVm) | static_cast<uint32_t>(Log::kPath) |
                               static_cast<uint32_t>(Log::kCaller);
  bool match = false;
  size_t n = strlen(base);
  for (const char* p = g_log_only; *p;) {
    const char* e = strchr(p, ',');
    size_t len = e ? static_cast<size_t>(e - p) : strlen(p);
    if (len == n && strncmp(p, base, n) == 0) match = true;
    p += len + (e ? 1 : 0);
  }
  g_log_mask = match ? g_full : (g_full & ~kDetail);
}

void log_init() {
  // Its own open file description in append mode when stderr is a file: guests share
  // stdout/stderr's offset and may seek it (or write over the kernel's lines).
  char link[64], path[512];
  snprintf(link, sizeof link, "/proc/self/fd/2");
  ssize_t n = readlink(link, path, sizeof path - 1);
  struct stat st;
  if (n > 0 && fstat(2, &st) == 0 && S_ISREG(st.st_mode)) {
    path[n] = 0;
    int fd = open(path, O_WRONLY | O_APPEND | O_CLOEXEC);
    if (fd >= 0) {
      dup3(fd, kLogFd, O_CLOEXEC);
      close(fd);
      return;
    }
  }
  dup3(2, kLogFd, O_CLOEXEC);
}

bool is_log_file(int fd, const char* path) {
  struct stat a, b;
  if (fstat(kLogFd, &a) != 0 || !S_ISREG(a.st_mode)) return false;
  int r = path ? stat(path, &b) : fstat(fd, &b);
  return r == 0 && a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

void vlogf(const char* fmt, va_list ap) {
  char buf[4608];
  int n = vsnprintf(buf, sizeof buf - 1, fmt, ap);
  if (n < 0) return;
  if (n > static_cast<int>(sizeof buf) - 2) n = sizeof buf - 2;
  if (n == 0 || buf[n - 1] != '\n') buf[n++] = '\n';
  ssize_t ignored = write(kLogFd, buf, n);
  (void)ignored;
}

void logf(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vlogf(fmt, ap);
  va_end(ap);
}

void fatal(const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  logf("ikernel: fatal:");
  vlogf(fmt, ap);
  va_end(ap);
  _exit(134);
}

}  // namespace idroid
