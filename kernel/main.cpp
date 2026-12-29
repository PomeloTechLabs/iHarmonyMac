// SPDX-License-Identifier: GPL-3.0-or-later

// ikernel: runs one iOS program from the firmware root with this process as its kernel.
//
//   ikernel --root DIR [--log trap,missing,load,vm,path] [-e KEY=VALUE]... /guest/path [args...]
#include <cstdint>
#include <dirent.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "gpu.h"
#include "hostlink.h"
#include "commpage.h"
#include "loader.h"
#include "log.h"
#include "path.h"
#include "setup_disk.h"
#include "system_jobs.h"
#include "signals.h"
#include "threads.h"
#include "trap.h"
#include "ipc.h"
#if defined(__OHOS__)
#include "isa_compat.h"
#include <BasicServicesKit/time_service.h>
#include "mig.h"
#endif
#include "shm.h"
#include "proc.h"
#include "iosurface.h"
#include "iokit.h"
#include "memobj.h"
#include "vm.h"

using namespace idroid;

namespace idroid {
char g_exe_path[1024];
#if defined(__OHOS__)
extern "C" {
__attribute__((visibility("hidden"))) bool idroid_keep_host_tls = false;
}
#endif
}

namespace {

void usage() {
  fprintf(stderr,
          "usage: ikernel --root DIR [--log trap,missing,load,vm,path] [-e KEY=VALUE]... "
          "[--panel-port N] [--refresh HZ] [--gpu SOCKET | --gpu-record FILE] [--gpu-not PROGRAM]... "
          "[--scratch DIR] [--macos] "
          "/guest/program [args...]\n");
  exit(2);
}

uint32_t parse_log(const char* s) {
  uint32_t m = 0;
  struct { const char* n; Log l; } kNames[] = {
      {"trap", Log::kTrap}, {"missing", Log::kMissing}, {"load", Log::kLoad},
      {"vm", Log::kVm}, {"path", Log::kPath}, {"enter", Log::kEnter}, {"caller", Log::kCaller},
      {"frames", Log::kFrames}};
  char buf[256];
  snprintf(buf, sizeof buf, "%s", s);
  for (char* tok = strtok(buf, ","); tok; tok = strtok(nullptr, ","))
    for (auto& n : kNames)
      if (strcmp(tok, n.n) == 0) m |= static_cast<uint32_t>(n.l);
  return m;
}

// Until the guest's handlers are in place: a system call the host's own seccomp filter
// rejects (an Android app's processes run under one) would end the process silently.
void host_rejects_syscall(int, siginfo_t* si, void*) {
  char line[96];
  int n = snprintf(line, sizeof line, "ikernel: the host's seccomp filter rejects system call %d\n", si->si_syscall);
  if (write(2, line, static_cast<size_t>(n)) < 0) {}
  _exit(126);
}

}  // namespace

#if defined(__OHOS__)
int ikernel_main(int argc, char** argv) {
#else
int main(int argc, char** argv) {
#endif
  {
    struct sigaction sa{};
    sa.sa_sigaction = host_rejects_syscall;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSYS, &sa, nullptr);
  }
  const char* root = nullptr;
  const char* gpu_record = nullptr;
  const char* gpu_host = nullptr;
  const char* scratch = nullptr;
#if defined(__OHOS__)
  bool bare_probe = false;
#endif
  bool macos = false;
  const char* macos_resources = nullptr;
  const char* native_cache = nullptr;
  bool native_images = false;
  int first_pid = -1;
  bool pathname_sockets = false, stream_sockets = false;
  const char* envs[64];
  int nenv = 0;
  envs[nenv++] = "PATH=/usr/bin:/bin:/usr/sbin:/sbin";
  envs[nenv++] = "HOME=/var/root";
  envs[nenv++] = "TMPDIR=/tmp/";
  int i = 1;
  for (; i < argc && argv[i][0] == '-'; ++i) {
    if (!strcmp(argv[i], "--root") && i + 1 < argc) root = argv[++i];
    else if (!strcmp(argv[i], "--log") && i + 1 < argc) g_log_mask |= parse_log(argv[++i]);
    else if (!strcmp(argv[i], "-e") && i + 1 < argc && nenv < 62) envs[nenv++] = argv[++i];
    else if (!strcmp(argv[i], "--guest-env") && i + 1 < argc && proc::g_nguest_env < 16)
      proc::g_guest_env[proc::g_nguest_env++] = argv[++i];
    else if (!strcmp(argv[i], "--probe-after") && i + 1 < argc) g_probe_after = static_cast<uint32_t>(atoi(argv[++i]));
    else if (!strcmp(argv[i], "--poke") && i + 1 < argc) {
      char* end;
      uint64_t addr = strtoull(argv[++i], &end, 16);
      if (*end == '=') poke_add(addr, static_cast<uint32_t>(strtoul(end + 1, nullptr, 16)));
    }
    else if (!strcmp(argv[i], "--probe") && i + 1 < argc) {
      char* end;
      uint64_t addr = strtoull(argv[++i], &end, 16);
      int hits = 1, reg = -1;
      long long off = 0, off2 = INT64_MIN;
      if (*end == ':') hits = static_cast<int>(strtol(end + 1, &end, 10));
      if (*end == ':') reg = static_cast<int>(strtol(end + 1, &end, 10));
      if (*end == ':') off = strtoll(end + 1, &end, 16);
      if (*end == ':') off2 = strtoll(end + 1, &end, 16);
      probe_add(addr, hits, reg, off, off2);
    }
    else if (!strcmp(argv[i], "--pid") && i + 1 < argc) first_pid = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--panel-port") && i + 1 < argc) hostlink::g_port = atoi(argv[++i]);
    else if (!strcmp(argv[i], "--refresh") && i + 1 < argc) {
      // The panel's refresh rate. The framebuffer here reports no timing, so Core Animation
      // takes its display's beat from its default (60 a second) or from this variable of its
      // render server's environment; its clients learn the rate from the server.
      const int hz = atoi(argv[++i]);
      static char beat[40];
      if (hz >= 10 && hz <= 240) {
        hostlink::g_refresh_hz = hz;
        snprintf(beat, sizeof beat, "CA_HEARTBEAT_RATE=%d", hz);
        proc::g_panel_env = beat;
      }
    }
    else if (!strcmp(argv[i], "--gpu-record") && i + 1 < argc) gpu_record = argv[++i];
    else if (!strcmp(argv[i], "--gpu") && i + 1 < argc) gpu_host = argv[++i];
    else if (!strcmp(argv[i], "--gpu-not") && i + 1 < argc) gpu::keep_from(argv[++i]);
    else if (!strcmp(argv[i], "--scratch") && i + 1 < argc) scratch = argv[++i];
    else if (!strcmp(argv[i], "--macos")) macos = true;
    else if (!strcmp(argv[i], "--macos-path-sockets")) pathname_sockets = true;
    else if (!strcmp(argv[i], "--macos-stream-sockets")) stream_sockets = true;
    else if (!strcmp(argv[i], "--macos-resources") && i + 1 < argc) macos_resources = argv[++i];
#if defined(__OHOS__)
    else if (!strcmp(argv[i], "--bare-probe")) bare_probe = true;
    else if (!strcmp(argv[i], "--share-cache-text")) loader::g_share_cache_text = true;
    else if (!strcmp(argv[i], "--rewritten-pauth")) isa_compat::use_rewritten_pauth();
    else if (!strcmp(argv[i], "--native-pauth")) isa_compat::use_native_pauth();
    else if (!strcmp(argv[i], "--macos-native-cache") && i + 1 < argc)
      loader::set_native_cache(native_cache = argv[++i]);
    else if (!strcmp(argv[i], "--macos-native-images")) native_images = true;
    else if (!strcmp(argv[i], "--no-fast-svc")) loader::g_fast_svc = false;
    else if (!strcmp(argv[i], "--breakpoint-svc")) loader::g_breakpoint_svc = true;
    else if (!strcmp(argv[i], "--host-tls")) {
      idroid_keep_host_tls = true;
    }
#endif
    else if (!strcmp(argv[i], "--only") && i + 1 < argc) snprintf(g_log_only, sizeof g_log_only, "%s", argv[++i]);
    else usage();
  }
#if defined(__OHOS__)
  if (idroid_keep_host_tls) {
    loader::g_fast_svc = loader::g_fast_svc && macos && loader::g_breakpoint_svc;
    loader::g_tls_svc = loader::g_fast_svc;
  }
#endif
  if (!root || i >= argc) usage();
  envs[nenv] = nullptr;
  const char* program = argv[i];
#if defined(__OHOS__)
  if (bare_probe && strcmp(program, "/bare-arm64") != 0) usage();
#endif
  snprintf(g_exe_path, sizeof g_exe_path, "%s", program);

  log_init();
  // Keep host service initialization from mapping inside the Darwin address range.
  vm::reserve_all();
  if (scratch) path::set_shm_parent(scratch);
  path::set_root(root);
  // Persist aks.key beside the guest rootfs on live macOS launchd boots so
  // session cleanup in --scratch never discards the Keychain master key.
  iokit::init_aks(root, (macos && !strcmp(program, "/sbin/launchd")) ? nullptr : scratch);
  if (macos) {
    loader::configure_macos_cache();
    vm::enable_macos_heap();
    path::configure_macos_firmlinks();
    const bool check_files = !strcmp(program, "/Library/MineTLV/pathlookup");
#if defined(__OHOS__)
    if (getenv("MINE_TEST_VIRTUAL_DISPLAY") || check_files) {
      char zone[128] = {};
      if (OH_TimeService_GetTimeZone(zone, sizeof zone) == TIMESERVICE_ERR_OK &&
          path::configure_preview_timezone(zone))
        ILOG(kLoad, "macOS preview time zone %s", zone);
    }
#endif
    path::configure_macos_resources(macos_resources, native_cache && (gpu_host || check_files));
    if (check_files && !path::has_tlv_runtime()) fatal("missing file check resources");
    if (native_images) path::configure_macos_images(native_cache);
    system_jobs::initialize(scratch);
    trap::initialize_macos_boot_identity();
    trap::configure_macos_volumes();
    trap::configure_macos_audit();
  }
  {
    // A boot starts with no POSIX shared memory objects.
    const char* cmd = path::shm_dir();
    if (DIR* d = opendir(cmd)) {
      while (dirent* e = readdir(d)) {
        if (e->d_name[0] == '.') continue;
        char f[path::kMax + 300];
        snprintf(f, sizeof f, "%s/%s", cmd, e->d_name);
        unlink(f);
      }
      closedir(d);
    }
  }
  if (macos) path::init_console();
  shm::init();
  if (macos) setup_disk::init();
  if (macos && (pathname_sockets || stream_sockets)) trap::init_local_sockets(pathname_sockets);
  // launchd is pid 1; other first programs (tests) get an ordinary pid, since pid 1
  // makes dyld point stdin/stdout/stderr at /dev/null.
  if (first_pid < 0) first_pid = strcmp(program, "/sbin/launchd") == 0 ? 1 : 100;
  ipc::init(first_pid);
  proc::init_first(first_pid);
  memobj::init();
  iosurface::init();
  iokit::init();
  // A GPU device recorded on a host: the accelerator Metal finds answers for it.
  if (gpu_host ? !gpu::use_host(gpu_host) : gpu_record && !gpu::use_record(gpu_record)) exit(2);
  install_signal_handlers();
  install_seccomp();
  char* gargv[64];
  int gargc = 0;
  for (int k = i; k < argc && gargc < 63; ++k) gargv[gargc++] = argv[k];
  gargv[gargc] = nullptr;
#if defined(__OHOS__)
  if (bare_probe) {
    // The fixture has no imported libraries or PAC instructions.
    commpage::install();
    loader::Image image;
    const int error = loader::map_executable(program, &image);
    if (error || !image.entry) fatal("cannot map bare Mach-O: errno %d, entry %#llx", error,
                                    static_cast<unsigned long long>(image.entry));
    ThreadHost* thread = thread_prepare(false);
    thread->thread_port = ipc::thread_port_create(thread->thread_key);
    uint64_t lo, hi;
    threads::GuestRegs regs{};
    regs.sp = loader::build_stack(image, program, gargc, gargv, envs, &lo, &hi, thread->thread_port);
    regs.pc = image.entry;
    ILOG(kLoad, "bare Mach-O entry %#llx", static_cast<unsigned long long>(regs.pc));
    idroid_enter_guest_regs(&regs.x[0]);
  }
#endif
  proc::exec_image(program, gargv, envs);
}
