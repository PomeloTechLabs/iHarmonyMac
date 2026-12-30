// SPDX-License-Identifier: GPL-3.0-or-later
#include <AbilityKit/native_child_process.h>
#include <hilog/log.h>
#include <deviceinfo.h>
#include "mac_hardware.h"
#include "mac_icon_index.h"
#include "mac_diagnostics.h"
#include "mac_vulkan_check.h"
#include "mac_audio.h"
#include "mac_audio_install.h"
#include "mac_boot.h"
#include "mac_arch.h"
#include "preview_login.h"
#include "mac_pressure.h"
#include "mac_host_memory.h"
#include "system_jobs.h"
#include "ipc.h"
#include <napi/native_api.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
#include <malloc.h>
#include <signal.h>
#include <string>
#include <string_view>
#include <mutex>
#include <filesystem>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/xattr.h>
#include <thread>
#include <unistd.h>
#include <vector>

#include "host_memory.h"
#include "log.h"
#include "path.h"
#include "signals.h"

extern int ikernel_main(int argc, char** argv);
extern "C" int idroid_host_probe();
#ifdef IHARMONY_VULKAN_SMOKE
extern "C" int iharmony_vulkan_smoke();
#endif

namespace {
constexpr unsigned kDomain = 0x1200;
constexpr char kTag[] = "IHarmony";
constexpr char kLogFd[] = "idroid_log";
constexpr char kPressureFd[] = "mine_pressure";
constexpr char kSpeakerFd[] = "mine_pcm";
constexpr char kDevicesFd[] = "mine_devices";
constexpr char kIdlePageoutFlag[] = "/macos-idle-pageout";

#ifndef MINE_RUNTIME_CHILD

mine::diagnostics::Events diagnostics;
enum class GpuState { Idle, Starting, Ready, Failed };
std::mutex gpu_mutex;
std::condition_variable gpu_changed;
GpuState gpu_state = GpuState::Idle;
idroid::boot::Display gpu_display;  // guarded by gpu_mutex
std::string gpu_name;  // guarded by gpu_mutex, published with Ready
using DeviceName = const char* (*)();
DeviceName read_device_name;
using GpuCompiling = uint32_t (*)();
std::atomic<GpuCompiling> read_gpu_compiling{nullptr};
using SessionIdle = void (*)();
std::atomic<SessionIdle> notify_gpu_idle{nullptr};
void update_gpu_state(GpuState);
void gpu_ready() {
  if (read_device_name) {
    std::lock_guard lock(gpu_mutex);
    gpu_name = mine::hardware::label(read_device_name());
  }
  update_gpu_state(GpuState::Ready);
}

const char* gpu_state_name(GpuState state) {
  switch (state) {
    case GpuState::Idle: return "idle";
    case GpuState::Starting: return "starting";
    case GpuState::Ready: return "ready";
    case GpuState::Failed: return "failed";
  }
  return "idle";
}

struct SessionTracker : idroid::boot::Session {
  std::string directory, resources, chip;
  void failed(int error) {
    running = false;
    last_exit = error;
    stage_detail = stopping ? "已取消启动" : "启动失败（状态 " + std::to_string(error) + "）";
  }
  idroid::mac_hardware::Publisher devices;  // guarded by the session mutex
  int pressure_fd = -1;
  uint8_t last_pressure = idroid::pressure::normal;
  void set_pressure_fd(int fd) {
    if (pressure_fd >= 0) close(pressure_fd);
    pressure_fd = fd;
    last_pressure = idroid::pressure::normal;
  }
  std::mutex mutex;
  int32_t last_exit = 0;
  std::string mode;
  std::string boot_uuid;
  int stage_index = 0;
  idroid::preview_login::Splash splash;
  std::string stage_detail = "等待启动";
  int64_t started_ms = 0;
  std::deque<std::string> recent_logs;
};

SessionTracker g_session;
int run_reserved_child(bool recovery);

struct ImportTracker {
  std::mutex mutex;
  bool active = false;
  bool done = false;
  bool failed = false;
  std::atomic<bool> cancel_requested{false};
  std::string file_name;
  std::string detected_kind;
  std::string stage = "空闲";
  std::string saved_path;
  std::string error;
  uint64_t bytes_copied = 0;
  uint64_t bytes_total = 0;
};

ImportTracker g_import;

int64_t now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
}

std::string json_escape(std::string_view input) {
  std::string out;
  out.reserve(input.size() + 8);
  for (unsigned char c : input) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          snprintf(buf, sizeof buf, "\\u%04x", static_cast<unsigned>(c));
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  return out;
}

std::atomic<uint64_t> panel_presents{0};
std::atomic<uint64_t> panel_failed_at{0};
void note_log_line(int pid, std::string_view line) {
  std::lock_guard lock(g_session.mutex);
  if (!g_session.running || g_session.pid != pid || g_session.stopping) return;
  if (g_session.mode == "macos-native-full-desktop" && g_session.stage_index <= 4) {
    auto& splash = g_session.splash;
    splash.observe_server(line);
    if (splash.pending() && !splash.server_down) {
      splash.observe(line, now_ms());
      if (splash.finder_ms && g_session.fresh_login) {
        g_session.fresh_login = false;
        if (!unlink((g_session.directory + "/.first-desktop-login").c_str()))
          diagnostics.record("%s","first login finder");
      }
      if (!splash.pending()) splash.initial_swap = panel_presents.load();
    }
  }
  constexpr size_t kMaxLogs = 96;
  if (g_session.recent_logs.size() >= kMaxLogs) g_session.recent_logs.pop_front();
  g_session.recent_logs.emplace_back("[" + std::to_string(pid) + "] " + std::string(line));

  if (const auto pos = line.find("macOS boot session "); pos != std::string_view::npos) {
    g_session.boot_uuid = std::string(line.substr(pos + 19));
    if (g_session.stage_index < 1) {
      g_session.stage_index = 1;
      g_session.stage_detail = "正在校验镜像与 Native PAC 映射…";
    }
  } else if (line.find("macOS Data selected:") != std::string_view::npos) {
    if (g_session.stage_index < 1) {
      g_session.stage_detail = "已切换并挂载 macOS 数据卷";
    }
  } else if (line.find("native PAC images:") != std::string_view::npos ||
             line.find("shared-cache") != std::string_view::npos) {
    if (g_session.stage_index < 1) {
      g_session.stage_index = 1;
      g_session.stage_detail = "已加载 Native PAC 映像与共享缓存";
    }
  } else if (line.find("rootless-init") != std::string_view::npos ||
             line.find("macOS audit stream") != std::string_view::npos ||
             line.find("macOS exec domain") != std::string_view::npos) {
    if (g_session.stage_index < 2) {
      g_session.stage_index = 2;
      g_session.stage_detail = "正在启动 launchd、CoreTypes 与系统核心服务…";
    }
  } else if (idroid::boot::display_started(line)) {
    if (g_session.stage_index < 3) {
      g_session.stage_index = 3;
      g_session.stage_detail = "正在初始化 Metal → Vulkan 与 WindowServer…";
    }
  } else if (g_session.mode == "macos-native-full-desktop" &&
             g_session.splash.finder_ms && g_session.stage_index < 4) {
    g_session.stage_index = 4;
    g_session.stage_detail = "正在打开访达…";
  } else if (g_session.mode == "macos-native-full-desktop" && g_session.stage_index < 4 &&
             (line.find("/loginwindow: dyld ") != std::string_view::npos ||
              line.find("panel first frame") != std::string_view::npos)) {
    g_session.stage_detail = "正在登录并准备桌面…";
  } else if (g_session.mode != "macos-native-full-desktop" &&
             line.find("panel first frame") != std::string_view::npos) {
    g_session.stage_index = 4;
    g_session.stage_detail = "桌面首帧已就绪（Finder / Dock 运行中）";
  } else if (line.find("macOS Finder fault pid ") == 0) {
    g_session.stage_detail = "已捕获 Finder 诊断快照（finder-fault.log）";
  }
}

uint64_t read_self_rss_kib() {
  std::ifstream statm("/proc/self/statm");
  uint64_t size_pages = 0, resident_pages = 0;
  if (!(statm >> size_pages >> resident_pages)) return 0;
  const long page_size = sysconf(_SC_PAGESIZE);
  if (page_size <= 0) return 0;
  return resident_pages * static_cast<uint64_t>(page_size) / 1024ULL;
}

void update_gpu_state(GpuState state) {
  {
    std::lock_guard lock(gpu_mutex);
    gpu_state = state;
  }
  gpu_changed.notify_all();
}

// Never marshal a 64-bit surface ID as an ArkTS number.
std::atomic<uint64_t> panel_surface{0};

napi_value set_panel_surface(napi_env env, napi_callback_info info) {
  size_t argc = 1, len = 0;
  napi_value arg, result;
  char text[24] = {};
  bool ok = napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr) == napi_ok && argc == 1 &&
            napi_get_value_string_utf8(env, arg, text, sizeof text, &len) == napi_ok &&
            len && len <= 20 && strspn(text, "0123456789") == len;
  errno = 0;
  uint64_t id = ok ? strtoull(text, nullptr, 10) : 0;
  ok = ok && errno == 0;
  if (ok) {
    std::lock_guard lock(gpu_mutex);
    panel_surface.store(id);
    gpu_changed.notify_all();
  }
  napi_get_boolean(env, ok, &result);
  return result;
}

void run_gpu_host(const std::string& dir, bool trace, bool panel, idroid::boot::Display display) {
  // Keep the renderer's pipeline cache independent of the normal desktop.
  // Do not erase an existing cache or change the selected Vulkan API.
  const auto cache = display.compatibility ? dir + "/macos-compat-gpu" : dir;
  if (setenv("XDG_CACHE_HOME", cache.c_str(), 1) != 0) {
    diagnostics.record("gpu cache environment errno=%d", errno);
    update_gpu_state(GpuState::Failed);
    return;
  }
  const bool direct_requested = panel && !display.readback;
  diagnostics.record("gpu display requested=%s", direct_requested ? "direct" : panel ? "readback" : "offscreen");
  // A direct macOS panel can answer the exact frame at a successful swap.
  // Keep periodic-only delivery for readback and explicit comparisons.
  if (direct_requested &&
      access((dir + "/macos-panel-periodic-ack").c_str(), F_OK) != 0 &&
      setenv("MINE_PANEL_SWAP_ACK", "1", 0) != 0)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request panel swap acknowledgement");
  if (panel && access((dir + "/macos-panel-qos").c_str(), F_OK) == 0 &&
      setenv("MINE_PANEL_QUEUE_QOS", "1", 0) != 0)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request panel queue QoS");
  if (panel && access((dir + "/macos-panel-split-medium").c_str(), F_OK) == 0 &&
      setenv("MINE_PANEL_SPLIT_MEDIUM", "1", 0) != 0)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request medium batch split");
  if (panel && access((dir + "/macos-panel-small-batch").c_str(), F_OK) == 0 &&
      setenv("MINE_PANEL_SMALL_BATCH", "1", 0) != 0)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request panel batch size");
  if (panel && access((dir + "/macos-panel-snapshot-all").c_str(), F_OK) == 0 &&
      setenv("MINE_PANEL_SNAPSHOT_ALL", "1", 0) != 0)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request full page snapshots");
#ifndef NDEBUG
  if (panel && access((dir + "/macos-panel-frames").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_FRAMES", "1", 1);
  else
    unsetenv("MINE_PANEL_FRAMES");
  // Both comparison modes report the same allocator gauges. Set once,
  // before loading the GPU runtime or starting its worker threads.
  if (panel && access((dir + "/macos-panel-compact").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_POOL", "compact", 1);
  else if (panel && access((dir + "/macos-panel-pool").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_POOL", "observe", 1);
  else
    unsetenv("MINE_PANEL_POOL");
  if (panel && access((dir + "/macos-panel-refill").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_REFILL", "1", 1);
  else
    unsetenv("MINE_PANEL_REFILL");
  if (panel && access((dir + "/macos-panel-short-whole").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_SHORT_WHOLE", "1", 1);
  else
    unsetenv("MINE_PANEL_SHORT_WHOLE");
#endif
  // Reims reads this once. Per-present detail is opt-in for panel tests.
#ifndef NDEBUG
  // Keep the command-buffer stage counters independent of per-frame
  // logging. Per-frame output can itself disturb queue scheduling.
  if (panel && access((dir + "/macos-panel-duration").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_DURATION","queue",1);
  else if (panel && access((dir + "/macos-panel-observe").c_str(), F_OK) == 0)
    setenv("MINE_PANEL_DURATION","observe",1);
  else
    unsetenv("MINE_PANEL_DURATION");
  if (panel && access((dir + "/macos-panel-trip").c_str(), F_OK) == 0) {
    const bool detail = access((dir + "/macos-panel-timing").c_str(), F_OK) == 0;
    const char* filter = detail
        ? "info,reims_vgpu::trip=debug,reims_vgpu::summary=debug,reims_vgpu::graphics::present_timing=debug"
        : "info,reims_vgpu::trip=debug";
    if (setenv("REIMS_VGPU_LOG", filter, 0))
      OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request Reims command-buffer timings");
  } else
#endif
  if (panel && access((dir + "/macos-panel-timing").c_str(), F_OK) == 0) {
    if (setenv("REIMS_VGPU_LOG", "info,reims_vgpu::summary=debug,reims_vgpu::graphics::present_timing=debug", 0))
      OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request Reims present timings");
  } else if (panel && access((dir + "/macos-panel-summary").c_str(), F_OK) == 0 &&
      setenv("REIMS_VGPU_LOG", "info,reims_vgpu::summary=debug", 0) != 0)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "Could not request Reims panel summary");
  void* host = dlopen("libiharmony_gpu.so", RTLD_NOW | RTLD_LOCAL);
  using RunHost = int (*)(int, char**, void (*)());
  auto run = host ? reinterpret_cast<RunHost>(dlsym(host, "idroid_gpu_host_main")) : nullptr;
  if (run) {
    using SetSink = void (*)(void (*)(const char*));
    if (auto sink = reinterpret_cast<SetSink>(dlsym(host, "idroid_panel_event")))
      sink([](const char* line) {
        if (std::string_view(line).starts_with("OHOS panel fallback surface "))
          panel_failed_at.store(panel_presents.load());
        diagnostics.gpu(line);
      });
    if (direct_requested) {
      using Configure = void (*)(const std::atomic<uint64_t>*, uint32_t, uint32_t, std::atomic<uint64_t>*);
      auto configure = reinterpret_cast<Configure>(dlsym(host, "idroid_ohos_panel"));
      std::unique_lock lock(gpu_mutex);
      gpu_changed.wait_for(lock, std::chrono::seconds(3), [] { return panel_surface.load() != 0; });
      const bool small = display.small;
      if (configure && panel_surface.load()) configure(&panel_surface, small ? 1536 : 1920, small ? 1024 : 1280, &panel_presents);
      else OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "OHOS panel unavailable, using readback");
    }
    const auto socket_path = dir + "/idroid-gpu.sock";
    const bool verbose = !trace && access((dir + "/macos-gpu-verbose").c_str(), F_OK) == 0;
    const char* argv[6] = {};
    int argc = 0;
    argv[argc++] = "gpu-host";
    if (trace) argv[argc++] = "--trace-draws";
    else if (verbose) argv[argc++] = "-v";
    struct sysinfo si{};
    const uint64_t host_ram = !sysinfo(&si) ? uint64_t(si.totalram) * si.mem_unit : 0;
    const bool compact_surface = host_ram >= (10ull << 30) && host_ram < (20ull << 30);
    argv[argc++] = "--surface-ram";
    argv[argc++] = compact_surface ? "256" : "512";
    argv[argc++] = socket_path.c_str();
    argv[argc] = nullptr;
    read_device_name = reinterpret_cast<DeviceName>(dlsym(host, "idroid_gpu_name"));
    read_gpu_compiling.store(reinterpret_cast<GpuCompiling>(dlsym(host, "idroid_gpu_compiling")),
                             std::memory_order_release);
    notify_gpu_idle.store(reinterpret_cast<SessionIdle>(dlsym(host, "idroid_gpu_session_idle")),
                          std::memory_order_release);
    const int status = run(argc, const_cast<char**>(argv), gpu_ready);
    diagnostics.record("gpu host stopped status=%d", status);
    OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "GPU host stopped with status %{public}d", status);
  } else {
    diagnostics.record("gpu host load failed library=%d", int(host != nullptr));
    OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "GPU host load failed: %{public}s", dlerror());
  }
  update_gpu_state(GpuState::Failed);
}

GpuState ensure_gpu_host(const std::string& dir, bool trace, bool panel) {
  std::unique_lock lock(gpu_mutex);
  // The hardware Vulkan driver is visible to the UI application process. One GPU
  // host lives there for the lifetime of the process and serves its guest NCPs.
  if (gpu_state == GpuState::Idle) {
    gpu_state = GpuState::Starting;
    try {
      std::thread(run_gpu_host, dir, trace, panel, gpu_display).detach();
    } catch (...) {
      gpu_state = GpuState::Failed;
      gpu_changed.notify_all();
    }
  }
  gpu_changed.wait_for(lock, std::chrono::seconds(15),
                       [] { return gpu_state != GpuState::Starting; });
  return gpu_state;
}

bool hardware_mode(std::string_view mode) {
  return mode == "macos-metal" || mode == "macos-native-metal" ||
         mode == "macos-desktop" || mode == "macos-desktop-trace" || mode == "macos-display-probe" ||
         mode == "macos-full-desktop" || mode == "macos-native-full-desktop" ||
         mode == "macos-full-desktop-trace" || mode == "macos-test-desktop" ||
         mode == "macos-native-test-desktop" || mode == "macos-native-ui-test";
}

#endif
bool relative_name(std::string_view name) {
  if (name.empty() || name.size() >= idroid::path::kMax || name.find('\0') != name.npos) return false;
  while (true) {
    const size_t slash = name.find('/');
    const auto component = name.substr(0, slash);
    if (component.empty() || component == "." || component == "..") return false;
    if (slash == name.npos) return true;
    name.remove_prefix(slash + 1);
  }
}

#include "restore_cache.h"

bool restore_firmware_metadata(const std::string& root, const std::string* macos_scratch = nullptr) {
  const auto index = root + "/.hsl-links";
  if (access(index.c_str(), F_OK) != 0) return errno == ENOENT;
  std::ifstream links(index, std::ios::binary);
  char magic[9];
  if (!links.read(magic, sizeof magic) || memcmp(magic, "HSLLINK1\n", sizeof magic) != 0)
    return false;
  size_t count = 0;
  while (links.peek() != EOF) {
    // HSLLINK1 stores a kind byte followed by two little-endian lengths.
    uint32_t lengths[2];
    if (links.get() != 3 || !links.read(reinterpret_cast<char*>(lengths), sizeof lengths) ||
        lengths[0] == 0 || lengths[0] >= idroid::path::kMax ||
        lengths[1] == 0 || lengths[1] >= idroid::path::kMax)
      return false;
    std::string name(lengths[0], '\0'), target(lengths[1], '\0');
    if (!links.read(name.data(), name.size()) || !links.read(target.data(), target.size()) ||
        !relative_name(name) || target.find('\0') != target.npos)
      return false;
    const auto path = root + "/" + name;
    struct stat info;
    if (macos_scratch && name == "var" && target == "private/var" &&
        lstat(path.c_str(), &info) == 0 && S_ISDIR(info.st_mode)) {
      namespace fs = std::filesystem;
      std::error_code error;
      const auto backup = *macos_scratch + "/var-before-layout";
      if (fs::exists(backup, error) || error) {
        printf("macOS var migration backup already exists\n");
        return false;
      }
      fs::copy(path, root + "/" + target, fs::copy_options::recursive |
               fs::copy_options::skip_existing | fs::copy_options::copy_symlinks, error);
      if (!error) fs::rename(path, backup, error);
      if (error) {
        printf("macOS var migration: %s\n", error.message().c_str());
        return false;
      }
      const int marker = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (marker < 0) {
        fs::rename(backup, path, error);
        return false;
      }
      close(marker);
    }
    if (lstat(path.c_str(), &info) != 0) {
      if (errno == ENOENT) continue;
      printf("read link marker %s: %s\n", name.c_str(), strerror(errno));
      return false;
    }
    if (!S_ISREG(info.st_mode) || info.st_size != 0) continue;
    if (idroid::path::virtual_link(path.c_str())) continue;
    if (
        lsetxattr(path.c_str(), idroid::path::kLinkAttribute, target.data(), target.size(), 0) != 0) {
      printf("restore link metadata %s: %s\n", name.c_str(), strerror(errno));
      return false;
    }
    ++count;
  }
  if (links.bad()) return false;
  std::ifstream executables(root + "/.iharmony-executables");
  if (!executables) return false;
  size_t modes = 0;
  std::string name;
  while (std::getline(executables, name)) {
    if (!relative_name(name)) return false;
    const auto path = root + "/" + name;
    struct stat info;
    if (lstat(path.c_str(), &info) != 0 || !S_ISREG(info.st_mode) ||
        chmod(path.c_str(), (info.st_mode & 0777) | S_IXUSR) != 0) {
      printf("restore executable metadata %s: %s\n", name.c_str(), strerror(errno));
      return false;
    }
    ++modes;
  }
  printf("firmware metadata: %zu links, %zu executable files\n", count, modes);
  return executables.eof() && !executables.bad();
}

bool attach_macos_private(const std::string& root) {
  // The restore manifest maps /private onto the writable Data volume.
  // Move the existing guest state as a directory so SQLite's files and
  // their sidecars move together, including on an upgrade of a staged root.
  const auto data = root + idroid::path::kMacDataMount + "/private";
  struct stat info{};
  if (lstat(data.c_str(), &info) == 0) return S_ISDIR(info.st_mode);
  if (errno != ENOENT || rename((root + "/private").c_str(), data.c_str()) != 0) {
    printf("macOS Data /private: %s\n", strerror(errno));
    return false;
  }
  puts("macOS Data /private attached");
  return true;
}

bool restore_macos_modes(const std::string& root) {
  const auto index = root + "/.macos-modes";
  if (access(index.c_str(), F_OK) != 0) return errno == ENOENT;
  std::ifstream modes(index);
  std::string line;
  while (std::getline(modes, line)) {
    if (line.size() < 6 || line[4] != '\t' || line.find_first_not_of("01234567") != 4)
      return false;
    const std::string name = line.substr(5);
    if (!relative_name(name)) return false;
    const auto path = root + "/" + name;
    struct stat info;
    if (lstat(path.c_str(), &info) != 0 ||
        (!S_ISREG(info.st_mode) && !S_ISDIR(info.st_mode)) ||
        chmod(path.c_str(), strtoul(line.c_str(), nullptr, 8) & 0777) != 0) {
      printf("restore macOS mode %s: %s\n", name.c_str(), strerror(errno));
      return false;
    }
  }
  return modes.eof() && !modes.bad();
}

// The host owns association. The guest can query the station via airportd,
// independently of the unavailable Bluetooth audio controller.
// The boot lock serializes this with Data selection. Never replace a file.
bool select_radio_profile(const std::string& root, const std::string& scratch, bool no_wifi, bool no_bt) {
  int saved = open(scratch.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (saved < 0) return false;
  auto select = [&](const char* folder, const char* name, bool directory, bool absent) {
    int fd = open(root.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    for (const auto& part : std::filesystem::path(folder)) {
      if (fd < 0) return false;
      int next = openat(fd, part.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
      close(fd);
      fd = next;
    }
    if (fd < 0) return false;
    int from = absent ? fd : saved, to = absent ? saved : fd;
    struct stat st{};
    bool ok;
    if (fstatat(from, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
      ok = errno == ENOENT;  // already selected or omitted at import
    } else {
      ok = (directory ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
           syscall(SYS_renameat2, from, name, to, name, 1 /* RENAME_NOREPLACE */) == 0;
      if (ok) printf("macOS radio profile %s %s\n", name, absent ? "parked" : "restored");
    }
    close(fd);
    return ok;
  };
  bool ok = select("System/Library/LaunchDaemons", "com.apple.airportd.plist", false, no_wifi) &&
            select("System/Library/Audio/Plug-Ins/HAL", "BTAudioHALPlugin.driver", true, no_bt);
  close(saved);
  return ok;
}

// An independently provisioned QA volume can be selected while the setup
// volume is active. Each pair still goes through select_full_data's inode
// checks and atomic exchange. No marker means the existing profile is used.
std::string finder_profile_dir(const std::string& dir) {
  // The clean app test profile can be staged alongside a populated preview.
  // Switch markers only with setup active. select_full_data still validates
  // the active and inactive directory inodes before any exchange.
  for (const char* name : {"/macos-qa-profile", "/macos-lab-profile", "/macos-preview-profile"}) {
    const auto profile = dir + name;
    struct stat selected{};
    if (!lstat((profile + "/.selected").c_str(), &selected) && S_ISREG(selected.st_mode))
      return profile;
  }
  return dir + "/macos-test-profile";
}

// Both sessions see the Darwin Data path. Its inactive partner is outside the
// guest root. The boot lock covers selection and remains held by the session.
bool select_full_data(const std::string& root, const std::string& profile, bool want_test) {
  const auto record = profile + "/volume-inodes";
  if (access(record.c_str(), F_OK) != 0) return !want_test && errno == ENOENT;
  unsigned long long original = 0, test = 0;
  std::ifstream ids(record);
  if (!(ids >> original >> test) || !original || !test || original == test) return false;
  const std::string active = root + idroid::path::kMacDataMount;
  const std::string inactive = profile + idroid::path::kMacDataMount;
  struct stat a{}, b{};
  if (lstat(active.c_str(), &a) || lstat(inactive.c_str(), &b) ||
      !S_ISDIR(a.st_mode) || !S_ISDIR(b.st_mode) || a.st_dev != b.st_dev) return false;
  const bool test_active = a.st_ino == test && b.st_ino == original;
  if (!test_active && (a.st_ino != original || b.st_ino != test)) return false;
  if (want_test == test_active) return true;
  const std::string ready = profile + "/.metadata-restored";
  if (want_test && access(ready.c_str(), F_OK) != 0) {
    if (errno != ENOENT || !restore_firmware_metadata(profile) || !restore_macos_modes(profile)) return false;
    const auto home = inactive + "/Users/mine-test";
    const uint32_t owner[2] = {501, 20};
    if (lsetxattr(home.c_str(), "user.idroid.owner", owner, sizeof owner, 0) != 0) return false;
    std::error_code err;
    std::filesystem::recursive_directory_iterator it(home, err), end;
    while (!err && it != end) {
      if (lsetxattr(it->path().c_str(), "user.idroid.owner", owner, sizeof owner, 0) != 0) return false;
      it.increment(err);
    }
    if (err) return false;
    int fd = open(ready.c_str(), O_WRONLY | O_CLOEXEC | O_CREAT | O_EXCL, 0600);
    if (fd < 0) return false;
    close(fd);
  }
  if (syscall(SYS_renameat2, AT_FDCWD, active.c_str(), AT_FDCWD, inactive.c_str(), 2 /* RENAME_EXCHANGE */)) return false;
  printf("macOS Data selected: %s\n", want_test ? "Finder test" : "first setup");
  return true;
}

// Called before launching the guest. Leave local edits and unknown files
// intact and retain the old executable if writing the update fails.
bool upgrade_backdrop(int dir, const char* name, const struct stat& original,
                      const std::vector<char>& bytes, mode_t mode) {
  constexpr char temp[] = ".mine-desktop-backdrop.next";
  const int out = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (out < 0) return false;
  struct stat staged{}, current{};
  bool ok = !fstat(out, &staged) &&
      idroid::system_jobs::write_all(out, bytes.data(), bytes.size(), write) &&
      !fchmod(out, mode) && !fsync(out);
  if (close(out)) ok = false;
  auto unchanged = [&](const char* path, const struct stat& before) {
    return !fstatat(dir, path, &current, AT_SYMLINK_NOFOLLOW) && S_ISREG(current.st_mode) &&
        current.st_nlink == 1 && current.st_dev == before.st_dev && current.st_ino == before.st_ino;
  };
  if (!unchanged(temp, staged)) return false;
  if (ok && unchanged(name, original) && current.st_size == original.st_size &&
      current.st_ctim.tv_sec == original.st_ctim.tv_sec &&
      current.st_ctim.tv_nsec == original.st_ctim.tv_nsec && !renameat(dir, temp, dir, name))
    return true;
  unlinkat(dir, temp, 0);
  return false;
}

// The only difference in demand mode is the RunAtLoad flag. Always
// compare both complete generated templates before switching modes.
std::string on_demand_job(std::string job) {
  const auto pos = job.find("<key>RunAtLoad</key><true/>");
  if (pos == std::string::npos) return {};
  job.replace(job.find("<true/>", pos), 7, "<false/>");
  return job;
}

// The imported test profile rebuilds its LS database at login. Ask the
// system registrar for the original declarations in the user's Background
// session, before Aqua clients request dynamic types.
bool sync_file_type_job(int dir, bool enable, bool demand) {
  constexpr char name[] = "dev.mine.desktop.coretypes.plist";
  constexpr char job[] = R"plist(<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
  <key>Label</key><string>dev.mine.desktop.coretypes</string>
  <key>LimitLoadToSessionType</key><string>Background</string>
  <key>RunAtLoad</key><true/>
  <key>ProgramArguments</key><array>
    <string>/bin/sh</string>
    <string>-c</string>
    <string>if [ "$UID" = 501 ]; then
      "$@" &amp;
      registrar=$!
      for delay in 7 2 3 4 6; do
        /bin/sleep "$delay"
        if /bin/launchctl kickstart gui/501/dev.mine.desktop.backdrop; then
          /bin/launchctl kickstart gui/501/com.apple.networkserviceproxy
          /bin/launchctl kickstart gui/501/com.apple.swcd
          /bin/launchctl kickstart gui/501/dev.mine.desktop.webstart
          break
        fi
      done
      wait "$registrar"
    fi</string>
    <string>coretypes</string>
    <string>/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/Versions/A/Support/lsregister</string>
    <string>-f</string>
    <string>/System/Library/CoreServices/CoreTypes.bundle</string>
  </array>
</dict></plist>
)plist";
  constexpr char serial_job[] = R"plist(<?xml version="1.0" encoding="UTF-8"?>
<plist version="1.0"><dict>
  <key>Label</key><string>dev.mine.desktop.coretypes</string>
  <key>LimitLoadToSessionType</key><string>Background</string>
  <key>RunAtLoad</key><true/>
  <key>ProgramArguments</key><array>
    <string>/bin/sh</string>
    <string>-c</string>
    <string>if [ "$UID" = 501 ]; then
      "$@"
      for delay in 7 2 3 4 6; do
        /bin/sleep "$delay"
        if /bin/launchctl kickstart gui/501/dev.mine.desktop.backdrop; then
          /bin/launchctl kickstart gui/501/com.apple.networkserviceproxy
          /bin/launchctl kickstart gui/501/com.apple.swcd
          exec /bin/launchctl kickstart gui/501/dev.mine.desktop.webstart
        fi
      done
    fi</string>
    <string>coretypes</string>
    <string>/System/Library/Frameworks/CoreServices.framework/Versions/A/Frameworks/LaunchServices.framework/Versions/A/Support/lsregister</string>
    <string>-f</string>
    <string>/System/Library/CoreServices/CoreTypes.bundle</string>
  </array>
</dict></plist>
)plist";
  const auto manual = on_demand_job(job);
  if (manual.empty()) return false;
  const std::string selected = demand ? manual : std::string(job);
  // The exclusive boot lock is held. Never overwrite another user's file
  // or remove anything other than this exact job when switching profiles.
  const int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
  bool ok = false;
  bool missing = fd < 0 && errno == ENOENT;
  if (fd >= 0) {
    // Earlier test builds also forced app registration during login.
    // Replace only a byte-for-byte match for either known generated job.
    constexpr char apps[] = R"plist(    <string>/System/Library/CoreServices/Finder.app</string>
    <string>/System/Library/CoreServices/Dock.app</string>
    <string>/System/Applications/System Settings.app</string>
)plist";
    constexpr char extra[] = "    <string>/System/Applications</string>\n";
    // Older launch agents did not request the Aqua service on demand.
    // The previous preview requested just the backdrop in an
    // on-demand-only Aqua domain. Migrate only this exact template.
    // Some Aqua sessions miss the initial network XPC event. The new
    // template requests the existing services without restarting them.
    // Derive the previous template byte for byte before matching older ones.
    std::string previous_shell(serial_job);
    const auto requests = previous_shell.find(R"jobs(          /bin/launchctl kickstart gui/501/com.apple.networkserviceproxy
)jobs");
    if (requests == std::string::npos) { close(fd); return false; }
    previous_shell.insert(requests, R"jobs(          /bin/launchctl kickstart gui/501/com.apple.Dock.agent
          /bin/launchctl kickstart gui/501/com.apple.Finder
          /bin/launchctl kickstart gui/501/com.apple.SystemUIServer.agent
          /bin/launchctl kickstart gui/501/com.apple.MenuBarAgent
)jobs");
    const std::string previous_manual = on_demand_job(previous_shell);
    std::string web_only(serial_job);
    const auto net = web_only.find("          /bin/launchctl kickstart gui/501/com.apple.networkserviceproxy\n");
    const auto web = web_only.find("          exec /bin/launchctl kickstart gui/501/dev.mine.desktop.webstart");
    if (net != std::string::npos && web != std::string::npos && net < web)
      web_only.erase(net, web - net);
    std::string backdrop_only(web_only);
    const auto begin_web = backdrop_only.find("then\n          exec /bin/launchctl kickstart gui/501/dev.mine.desktop.webstart");
    if (begin_web != std::string::npos) {
      const auto end_web = backdrop_only.find("\n        fi", begin_web);
      if (end_web != std::string::npos)
        backdrop_only.replace(begin_web, end_web + 11 - begin_web, "then break; fi");
    }
    std::string original(job);
    const size_t begin = original.find("    <string>if [");
    original.replace(begin, original.find("</string>", begin) - begin,
        R"previous(    <string>if [ "$UID" = 501 ]; then exec "$@"; fi)previous");
    std::string previous(original);
    previous.insert(previous.find("  </array>"), apps);
    auto legacy = previous;
    legacy.insert(legacy.find("  </array>"), extra);
    struct stat st{};
    char buf[sizeof job + sizeof apps + sizeof extra + 512];
    const auto len = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1
        && st.st_size > 0 && size_t(st.st_size) <= sizeof buf && idroid::system_jobs::read_all(fd, buf, st.st_size) ? st.st_size : -1;
    const bool automatic = len == sizeof job - 1 && !memcmp(buf, job, sizeof job - 1);
    const bool manual_job = len == static_cast<ssize_t>(manual.size()) &&
        !memcmp(buf, manual.data(), manual.size());
    if (len < 0 || len != st.st_size) { close(fd); return false; }
    const bool obsolete = std::string_view(buf, len) == serial_job ||
        std::string_view(buf, len) == on_demand_job(serial_job) ||
        std::string_view(buf, len) == previous_shell ||
        std::string_view(buf, len) == previous_manual ||
        (len == static_cast<ssize_t>(web_only.size()) &&
        !memcmp(buf, web_only.data(), web_only.size())) ||
        (len == static_cast<ssize_t>(backdrop_only.size()) &&
        !memcmp(buf, backdrop_only.data(), backdrop_only.size())) ||
        (len == static_cast<ssize_t>(original.size()) &&
        !memcmp(buf, original.data(), original.size())) ||
        (len == static_cast<ssize_t>(previous.size()) &&
        !memcmp(buf, previous.data(), previous.size())) ||
        (len == static_cast<ssize_t>(legacy.size()) && !memcmp(buf, legacy.data(), legacy.size()));
    close(fd);
    if (!automatic && !manual_job && !obsolete) return false;
    if (!enable) return !unlinkat(dir, name, 0);
    if (demand ? manual_job : automatic) return true;
    return upgrade_backdrop(dir, name, st, {selected.begin(), selected.end()}, 0644);
  }
  if (missing) {
    ok = !enable;
    if (enable) {
      const int out = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0644);
      if (out >= 0) {
        ok = idroid::system_jobs::write_all(out, selected.data(), selected.size(), write);
        if (close(out)) ok = false;
        if (!ok) unlinkat(dir, name, 0);
      }
    }
  }
  return ok;
}

bool select_test_file_types(const std::string& root, bool enable, bool demand=false) {
  constexpr int directory = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  int dir = open((root + idroid::path::kMacDataMount).c_str(), directory);
  if (dir < 0) return false;
  for (const char* child : {"Library", "LaunchAgents"}) {
    const int next = openat(dir, child, directory);
    const int error = errno;
    close(dir);
    if (next < 0) return !enable && error == ENOENT;
    dir = next;
  }
  const bool ok = sync_file_type_job(dir, enable, demand);
  close(dir);
  return ok;
}

// Optional static wallpaper for the preview user. Only install files supplied
// in this HAP, without replacing local content or following guest symlinks.
bool preview_backdrop(const std::string& root, const std::string& resources, bool enable,
                      bool demand=false, bool warm_web=true) {
  if (resources.empty()) return true;
  constexpr int directory = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
  int data = open((root + idroid::path::kMacDataMount).c_str(), directory);
  if (data < 0) return false;
  int library = openat(data, "Library", directory);
  close(data);
  if (library < 0) return false;
  int agents = openat(library, "LaunchAgents", directory);
  if (agents < 0) { close(library); return false; }
  constexpr char applications[] = "dev.mine.desktop.applications.plist";
  constexpr char trigger[] = "dev.mine.desktop.register.plist";
  auto sync_job = [&](int dir, const char* name, mode_t mode, bool install) {
    std::ifstream source(resources + "/" + name, std::ios::binary | std::ios::ate);
    const auto size = source.tellg();
    if (size <= 0 || size > 1024 * 1024) return false;
    std::vector<char> bytes(static_cast<size_t>(size));
    if (!source.seekg(0).read(bytes.data(), size)) return false;
    std::vector<char> alternate;
    if (!strcmp(name, applications)) {
      auto manual = on_demand_job({bytes.begin(),bytes.end()});
      if (manual.empty()) return false;
      alternate.assign(manual.begin(),manual.end());
      if (demand) bytes.swap(alternate);
    }
    int fd = openat(dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0) {
      struct stat st{};
      const bool valid = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
                         st.st_size > 0 && st.st_size <= 1024 * 1024;
      std::vector<char> prior(valid ? st.st_size : 0);
      const bool loaded = valid && idroid::system_jobs::read_all(fd, prior.data(), prior.size());
      if (loaded && !alternate.empty() && prior == alternate) {
        close(fd);
        return install ? upgrade_backdrop(dir,name,st,bytes,mode) : !unlinkat(dir,name,0);
      }
      if (loaded && install && prior != bytes &&
          idroid::system_jobs::previous_helper(name, prior.data(), prior.size())) {
        const bool updated = upgrade_backdrop(dir, name, st, bytes, mode);
        close(fd);
        return updated;
      }
      close(fd);
      return loaded && prior == bytes && (install || !unlinkat(dir, name, 0));
    }
    if (errno != ENOENT) return false;
    if (!install) return true;
    fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return false;
    bool ok = idroid::system_jobs::write_all(fd, bytes.data(), bytes.size(), write) && fchmod(fd, mode) == 0;
    if (close(fd)) ok = false;
    if (!ok) unlinkat(dir, name, 0);
    return ok;
  };
  const auto sync = [&](int dir, const char* name, mode_t mode) {
    return sync_job(dir,name,mode,enable);
  };
  const auto program = [&]{ return sync(library, "mine-desktop-backdrop", 0755); };
  const auto agent = [&]{ return sync(agents, "dev.mine.desktop.backdrop.plist", 0644); };
  const bool ok = enable ? program() && agent() : agent() && program();
  constexpr char web[] = "mine-web-start";
  constexpr char web_agent[] = "dev.mine.desktop.webstart.plist";
  if (access((resources + "/" + web).c_str(), R_OK) == 0 &&
      access((resources + "/" + web_agent).c_str(), R_OK) == 0) {
    if (enable && !warm_web) {
      // Keep the installed executable. Remove only the matching managed job
      // before launchd can discover it. This is reversible on the next boot.
      const bool removed = sync_job(agents, web_agent, 0644, false);
      printf("macOS desktop WebKit warmup suppressed=%d\n", int(removed));
    } else {
      const bool installed = enable ?
          (sync(library, web, 0755) && sync(agents, web_agent, 0644)) :
          (sync(agents, web_agent, 0644) && sync(library, web, 0755));
      if (!installed) puts("macOS desktop WebKit preparation unavailable");
    }
  }
  const bool have_apps = access((resources + "/" + applications).c_str(), R_OK) == 0;
  const bool registered = have_apps && sync(agents,applications,0644);
  if (have_apps && !registered) puts("macOS preview application registration job unavailable");
  bool coordinated = !demand;
  if (access((resources + "/" + trigger).c_str(), R_OK) == 0) {
    int daemons = openat(library, "LaunchDaemons", directory);
    coordinated = daemons >= 0 && sync_job(daemons,trigger,0644,enable && demand && registered);
    if (daemons >= 0) close(daemons);
    if (!coordinated) puts("macOS desktop registration coordinator unavailable");
  }
  constexpr char workspace[] = "dev.mine.desktop.workspace-test.plist";
  if (enable && access((resources + "/" + workspace).c_str(), R_OK) == 0 &&
      !sync(agents, workspace, 0644))
    puts("macOS Aqua check job unavailable");
  constexpr char job[] = "dev.mine.desktop.network.plist";
  if (access((resources + "/" + job).c_str(), R_OK) == 0) {
    int daemons = openat(library, "LaunchDaemons", directory);
    if (daemons < 0 || !sync(daemons, job, 0644))
      puts("macOS desktop network job unavailable");
    if (daemons >= 0) close(daemons);
  }
  close(agents);
  close(library);
  return ok && (!demand || (coordinated && registered));
}

#ifndef MINE_RUNTIME_CHILD
void child_exited(int32_t pid, int32_t signal) {
  OH_LOG_Print(LOG_APP, signal ? LOG_WARN : LOG_INFO, kDomain, kTag,
               "ncp exit pid=%{public}d status=%{public}d", pid, signal);
  std::lock_guard lock(g_session.mutex);
  if (g_session.accept_exit(pid, signal)) {
    const bool reason = signal == 5 && idroid::boot::confirmed(g_session.pressure_fd);
    const bool retry = g_session.finish(signal, reason, g_session.mode, g_session.stage_index);
    diagnostics.record("child exit pid=%d status=%d retry=%d", int(pid), int(signal), int(retry));
    g_session.devices.disconnect();
    g_session.set_pressure_fd(-1);
    g_session.last_exit = g_session.stopping && signal == SIGTERM ? 0 : signal;
    if (retry) {
      g_session.stage_detail = g_session.window_restart ?
          "窗口管理器启动超时，正在重新启动桌面…" : g_session.login_restart ?
          "首次登录服务等待超时，正在重新启动桌面…" : "系统暂时无法创建首个进程，正在重新准备会话…";
      OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "macOS startup recovery scheduled pid=%{public}d", pid);
      try {
        std::thread([] {
          std::this_thread::sleep_for(std::chrono::milliseconds(750));
          run_reserved_child(true);
        }).detach();
      } catch (...) { g_session.failed(-EAGAIN); }
    } else if (signal != 0) {
      g_session.stage_detail = "会话已退出（状态 " + std::to_string(signal) + "）";
    } else if (g_session.stage_index < 4) {
      g_session.stage_detail = "任务已正常完成";
    }
    if (!retry) {
      auto idle_fn = notify_gpu_idle.load(std::memory_order_acquire);
      try {
        std::thread([idle_fn] {
          std::this_thread::sleep_for(std::chrono::milliseconds(300));
          {
            std::lock_guard lock(g_session.mutex);
            if (g_session.running) return;
          }
          if (idle_fn) idle_fn();
          constexpr int kFlushTcache = -1002;
          constexpr int kPurge = -101;
          constexpr int kPurgeAll = -104;
          (void)mallopt(kFlushTcache, 0);
          (void)mallopt(kPurge, 0);
          (void)mallopt(kPurgeAll, 0);
        }).detach();
      } catch (...) {}
    }
  }
}

#endif
int check_memory_copy() {
  const size_t page = sysconf(_SC_PAGESIZE);
  auto* src = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (src == MAP_FAILED) return 1;
  auto* dst = static_cast<char*>(mmap(nullptr, 2 * page, PROT_READ | PROT_WRITE,
                                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (dst == MAP_FAILED) {
    munmap(src, 2 * page);
    return 1;
  }
  memset(src, 'x', 2 * page);
  memset(dst, 'y', 2 * page);
  int status = 1;
  if (mprotect(src + page, page, PROT_NONE) == 0 &&
      mprotect(dst + page, page, PROT_READ) == 0) {
    const ssize_t valid = idroid::copy_local(dst, src, 4);
    printf("copy_local ordinary bytes=%zd\n", valid);
    const ssize_t source_prefix = idroid::copy_local(dst, src + page - 2, 4);
    printf("copy_local protected source bytes=%zd\n", source_prefix);
    const ssize_t dest_prefix = idroid::copy_local(dst + page - 2, src, 4);
    printf("copy_local protected destination bytes=%zd\n", dest_prefix);
    errno = 0;
    const ssize_t write_failure = idroid::copy_local(dst + page, src, 1);
    const int write_error = errno;
    errno = 0;
    const ssize_t read_failure = idroid::copy_local(dst, src + page, 1);
    const int read_error = errno;
    printf("copy_local read prefix=%zd write prefix=%zd read errno=%d write errno=%d\n",
           source_prefix, dest_prefix, read_error, write_error);
    if (valid == 4 && source_prefix == 2 && dest_prefix == 2 && dst[0] == 'x' && dst[page] == 'y' &&
        read_failure == -1 && read_error == EFAULT && write_failure == -1 && write_error == EFAULT)
      status = 0;
  }
  munmap(dst, 2 * page);
  munmap(src, 2 * page);
  return status;
}

#ifndef MINE_RUNTIME_CHILD
void forward_log(int fd, int pid, std::string diagnostic) {
  // One short record per test boot. Preserve the first fault even if
  // the downstream hilog stream drops messages during UI startup.
  int trace = diagnostic.empty() ? -1 : open(diagnostic.c_str(),
      O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
  if (FILE* input = fdopen(fd, "r")) {
    char line[512];
    while (fgets(line, sizeof line, input)) {
      line[strcspn(line, "\n")] = '\0';
      if (trace >= 0 && std::string_view(line).find("macOS Finder fault pid ") == 0) {
        dprintf(trace, "%s\n", line);
        close(trace);
        trace = -1;
      }
      OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "[%{public}d] %{public}s", pid, line);
      diagnostics.guest(line);
      note_log_line(pid, line);
    }
    fclose(input);
  } else {
    close(fd);
  }
  if (trace >= 0) close(trace);
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "ncp log closed pid=%{public}d", pid);
}

int start_child(const char* dir, const char* mode, const char* resources, const std::string& chip) {
  static const bool exit_callback = [] {
    using Register = decltype(&OH_Ability_RegisterNativeChildProcessExitCallback);
    auto register_callback = reinterpret_cast<Register>(
        dlsym(RTLD_DEFAULT, "OH_Ability_RegisterNativeChildProcessExitCallback"));
    return register_callback && register_callback(child_exited) == NCP_NO_ERROR;
  }();
  if (!exit_callback)
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "ncp exit callback unavailable");
  int channel[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, channel) != 0) return -errno;
  std::string params = std::string(mode) + "\n" + dir + "\n" + resources;
  if (!strncmp(mode, "macos-", 6)) {
    auto detect_refresh = [&]() -> uint32_t {
      uint32_t rate = 60u;
      if (void* dm = dlopen("libnative_display_manager.so", RTLD_LAZY | RTLD_LOCAL)) {
        using GetRate = int32_t (*)(uint32_t*);
        if (auto get_rate = reinterpret_cast<GetRate>(
                dlsym(dm, "OH_NativeDisplayManager_GetDefaultDisplayRefreshRate"))) {
          uint32_t hz = 0;
          if (get_rate(&hz) == 0 && hz >= 60) {
            rate = hz > 120 ? 120u : hz;
          }
        }
      }
      return rate;
    };
    std::lock_guard lock(gpu_mutex);
    const bool legacy = diagnostics.legacy_gpu();
    const bool high_refresh = !gpu_display.compatibility && !gpu_display.readback && !legacy;
    const uint32_t refresh_hz = high_refresh ? detect_refresh() : 60u;
    params += "\n" + chip + "\n" + gpu_name;
    // The worker owns the imported volume. Pass the selected renderer
    // profile with this launch instead of remembering it in the volume.
    params += '\n';
    params += gpu_display.worker_profile(legacy);
    params += '\n';
    params += std::to_string(refresh_hz);
  }
  int pressure[2] = {-1, -1};
  const bool desktop = strstr(mode, "desktop") || !strcmp(mode, "macos-native-ui-test");
  const bool forwarding = desktop && !strncmp(mode, "macos-", 6) &&
      socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pressure) == 0;
  int audio[2] = {-1, -1};
  const bool speaker = (!strcmp(mode, "macos-native-ui-test") ||
                        !strcmp(mode, "macos-native-full-desktop")) &&
      socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, audio) == 0;
  // Pass only coarse state, never handles to host hardware or UI services.
  int device_fd = -1;
  if (desktop && !strncmp(mode, "macos-", 6)) {
    std::lock_guard lock(g_session.mutex);
    device_fd = g_session.devices.start();
  }
  NativeChildProcess_Fd readings{const_cast<char*>(kDevicesFd), device_fd, nullptr};
  NativeChildProcess_Fd hint{const_cast<char*>(kPressureFd), pressure[1], device_fd >= 0 ? &readings : nullptr};
  NativeChildProcess_Fd pcm{const_cast<char*>(kSpeakerFd), audio[1], forwarding ? &hint : hint.next};
  NativeChildProcess_Fd log_fd{const_cast<char*>(kLogFd), channel[1], speaker ? &pcm : pcm.next};
  NativeChildProcess_Args args{params.data(), {&log_fd}};
  NativeChildProcess_Options options{};
  options.isolationMode = NCP_ISOLATION_MODE_NORMAL;
  int32_t pid = -1;
  // Keep UI dependencies out of the native runtime inherited by launchd.
  int code = OH_Ability_StartNativeChildProcess("libiharmony_runtime.so:IHarmonyChild", args, options, &pid);
  if (device_fd >= 0 && code == NCP_ERR_INVALID_PARAM && pid <= 0) {
    // Only retry a definite rejection, never a timeout against the same volume.
    (forwarding ? hint : speaker ? pcm : log_fd).next = nullptr;
    {
      std::lock_guard lock(g_session.mutex);
      g_session.devices.disconnect();
    }
    OH_LOG_Print(LOG_APP, LOG_WARN, kDomain, kTag, "ncp retry without host devices");
    code = OH_Ability_StartNativeChildProcess("libiharmony_runtime.so:IHarmonyChild", args, options, &pid);
  }
  if (device_fd >= 0) close(device_fd);
  close(channel[1]);
  if (forwarding) close(pressure[1]);
  if (speaker) close(audio[1]);
  if (code != 0 || pid <= 0) {
    if (device_fd >= 0) {
      std::lock_guard lock(g_session.mutex);
      g_session.devices.disconnect();
    }
    if (forwarding) close(pressure[0]);
    if (speaker) close(audio[0]);
    close(channel[0]);
    return code ? code : -ECHILD;
  }
  diagnostics.record("child start pid=%d audio=%d", int(pid), int(speaker));
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "ncp started mode=%{public}s pid=%{public}d", mode, pid);
  bool early;
  int32_t early_status;
  {
    std::lock_guard lock(g_session.mutex);
    g_session.pid = pid;
    early = g_session.early_pid == pid;
    early_status = g_session.early_status;
    g_session.set_pressure_fd(forwarding ? pressure[0] : -1);
    g_session.last_exit = 0;
    g_session.mode = mode;
    g_session.boot_uuid.clear();
    g_session.splash = {};
    g_session.stage_index = 0;
    g_session.stage_detail = "正在准备 macOS 运行环境与数据卷…";
    g_session.started_ms = now_ms();
    g_session.recent_logs.clear();
    if (g_session.stopping && g_session.early_pid != pid)
      kill(pid, SIGTERM);
  }
  if (speaker) {
    // The native child loads libiharmony.so too. Keep OHAudio and its
    // dependencies out of launchd and its fork descendants. Keep one
    // module reference for the lifetime of the UI process, like the GPU.
    try {
      std::thread([](int fd) {
        using RunSpeaker = void (*)(int);
        static const auto run=[]() -> RunSpeaker {
          auto* module=dlopen("libiharmony_speaker.so", RTLD_NOW | RTLD_LOCAL);
          if (!module) return nullptr;
          auto entry=reinterpret_cast<RunSpeaker>(dlsym(module,"MineRunSpeaker"));
          if (!entry) dlclose(module);
          return entry;
        }();
        if (run) run(fd);
        else {
          OH_LOG_Print(LOG_APP,LOG_ERROR,0x1200,kTag,"macOS PCM module unavailable");
          close(fd);
        }
      },audio[0]).detach();
    }
    catch (...) { close(audio[0]); }
  }
  std::thread(forward_log, channel[0], pid,
              !strcmp(mode, "macos-native-ui-test") ? std::string(dir) + "/finder-fault.log" : "").detach();
  if (early) child_exited(pid, early_status);
  return 0;
}

int run_reserved_child(bool recovery) {
  std::string directory, mode, resources, chip;
  {
    std::lock_guard lock(g_session.mutex);
    if (g_session.stopping) {
      g_session.failed(-ECANCELED);
      return -ECANCELED;
    }
    directory = g_session.directory;
    mode = g_session.mode;
    resources = g_session.resources;
    chip = g_session.chip;
  }
  const auto gpu = !hardware_mode(mode) ? GpuState::Ready :
      ensure_gpu_host(directory, mode == "macos-desktop-trace", mode == "macos-native-ui-test" || mode == "macos-native-full-desktop");
  const bool ready = gpu == GpuState::Ready;
  if (hardware_mode(mode))
    diagnostics.record("gpu init state=%s", gpu == GpuState::Starting ? "timeout" : gpu_state_name(gpu));
  {
    std::lock_guard lock(g_session.mutex);
    if (g_session.stopping) {
      g_session.failed(-ECANCELED);
      return -ECANCELED;
    }
  }
  const int result = ready ? start_child(directory.c_str(), mode.c_str(), resources.c_str(), chip) : -ENODEV;
  if (result) {
    diagnostics.record("launch failed gpuReady=%d status=%d", int(ready), result);
    std::lock_guard lock(g_session.mutex);
    g_session.failed(result);
    if (!ready && !g_session.stopping)
      g_session.stage_detail = gpu == GpuState::Starting ? "GPU 初始化等待超过 15 秒（状态 -19）" :
                                                         diagnostics.gpu_failure();
  }
  if (result || recovery)
    OH_LOG_Print(LOG_APP, result ? LOG_ERROR : LOG_INFO, kDomain, kTag,
                 "macOS native start recovery=%{public}d result=%{public}d", int(recovery), result);
  return result;
}

bool compact_ram_host() {
  struct sysinfo si{};
  if (sysinfo(&si) || !si.mem_unit) return false;
  const uint64_t total = uint64_t(si.totalram) * si.mem_unit;
  return total > 0 && total < (20ull << 30);
}

bool effective_panel_small(const std::string& dir) {
  if (access((dir + "/macos-panel-small").c_str(), F_OK) == 0) return true;
  if (access((dir + "/macos-panel-full").c_str(), F_OK) == 0) return false;
  return compact_ram_host();
}

int request_guest(const char* dir, const char* mode, const char* resources, const std::string& chip,
                  bool compatibility = false) {
#ifdef IHARMONY_VULKAN_SMOKE
  if (strcmp(mode, "vulkan-smoke") == 0) return iharmony_vulkan_smoke();
#endif
  {
    const bool desktop = !strcmp(mode, "macos-native-full-desktop") || !strcmp(mode, "macos-native-ui-test");
    if (compatibility && strcmp(mode, "macos-native-full-desktop")) return -EINVAL;
    const auto display = idroid::boot::Display::select(compatibility,
        desktop && effective_panel_small(dir),
        desktop && access((std::string(dir) + "/macos-panel-readback").c_str(), F_OK) == 0);
    std::scoped_lock lock(g_session.mutex, gpu_mutex, g_import.mutex);
    if (g_import.active || g_session.running) return -EBUSY;
    if (desktop && gpu_state != GpuState::Idle && display != gpu_display) {
      diagnostics.record("%s","gpu display restart required");
      return -EALREADY;
    }
    if (!g_session.reserve()) return -EBUSY;
    if (desktop) {
      gpu_display = display;
      diagnostics.record("gpu boot compat=%d small=%d readback=%d", int(display.compatibility),
                         int(display.small), int(display.readback));
    }
    g_session.directory = dir;
    g_session.fresh_login = !strcmp(mode,"macos-native-full-desktop") &&
        access((g_session.directory + "/.first-desktop-login").c_str(), F_OK) == 0;
    if (g_session.fresh_login) diagnostics.record("%s","first login armed");
    else if (compatibility) {
      // An upgraded installation may already have consumed its first
      // login marker before crashing. Keep all LoginStall guards in force.
      g_session.fresh_login = true;
      diagnostics.record("%s","compat login armed");
    }
    g_session.mode = mode;
    g_session.resources = resources;
    g_session.chip = chip;
    g_session.last_exit = 0;
    g_session.splash = {};
    g_session.stage_index = 0;
    g_session.stage_detail = "正在准备运行环境…";
    g_session.started_ms = now_ms();
    g_session.recent_logs.clear();
    g_session.boot_uuid.clear();
  }
  if (!hardware_mode(mode)) return run_reserved_child(false);
  try {
    std::thread([] { run_reserved_child(false); }).detach();
  } catch (...) {
    std::lock_guard lock(g_session.mutex);
    g_session.failed(-EAGAIN);
    return -EAGAIN;
  }
  return 0;
}

napi_value start(napi_env env, napi_callback_info info) {
  size_t argc = 5;
  napi_value args[5];
  char dir[1024], mode[32], resources[1024]{}, chip[128]{};
  size_t length = 0;
  int status = -EINVAL;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) == napi_ok && argc >= 2 &&
      napi_get_value_string_utf8(env, args[0], dir, sizeof dir, &length) == napi_ok &&
      length && length < sizeof dir - 1 && dir[0] == '/' && !strchr(dir, '\n') &&
      napi_get_value_string_utf8(env, args[1], mode, sizeof mode, &length) == napi_ok &&
      length && length < sizeof mode - 1 &&
      (argc == 2 || (napi_get_value_string_utf8(env, args[2], resources, sizeof resources, &length) == napi_ok &&
                     length < sizeof resources - 1 && !strchr(resources, '\n')))) {
    if (argc > 3 && (napi_get_value_string_utf8(env, args[3], chip, sizeof chip, &length) != napi_ok ||
                     length >= sizeof chip - 1)) chip[0] = 0;
    bool compatibility = false;
    if (argc < 5 || napi_get_value_bool(env, args[4], &compatibility) == napi_ok)
      status = request_guest(dir, mode, resources, mine::hardware::label(chip), compatibility);
  }
  napi_value result;
  napi_create_int32(env, status, &result);
  return result;
}

bool read_napi_string(napi_env env, napi_value value, std::string* out, size_t max_len = 1024) {
  size_t len = 0;
  if (napi_get_value_string_utf8(env, value, nullptr, 0, &len) != napi_ok || len >= max_len) return false;
  out->assign(len, '\0');
  size_t copied = 0;
  if (napi_get_value_string_utf8(env, value, out->data(), len + 1, &copied) != napi_ok) return false;
  out->resize(copied);
  return true;
}

napi_value make_napi_string(napi_env env, const std::string& text) {
  napi_value result = nullptr;
  napi_create_string_utf8(env, text.c_str(), text.size(), &result);
  return result;
}

napi_value stop_session(napi_env env, napi_callback_info) {
  int32_t target_pid = -1;
  {
    std::lock_guard lock(g_session.mutex);
    target_pid = g_session.stop();
  }
  int status = 0;
  if (target_pid > 0) {
    if (kill(target_pid, SIGTERM) != 0 && errno != ESRCH) {
      status = -errno;
    } else {
      std::lock_guard lock(g_session.mutex);
      if (g_session.running && g_session.pid == target_pid) {
        g_session.stage_detail = "正在停止 macOS 会话…";
      }
    }
  }
  napi_value result;
  napi_create_int32(env, status, &result);
  return result;
}

napi_value inspect_environment(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  std::string dir;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 1 ||
      !read_napi_string(env, args[0], &dir) || dir.empty() || dir[0] != '/') {
    return make_napi_string(env, "{}");
  }

  const std::string full_root = dir + "/macos-full-import";
  const std::string minimal_root = dir + "/macos-root";
  const std::string pac_dir = dir + "/macos-pac";
  const std::string profile_dir = finder_profile_dir(dir);

  const bool full_import_ready = access((full_root + "/.full-import-ready").c_str(), R_OK) == 0;
  const bool minimal_root_ready = access((minimal_root + "/usr/lib/dyld").c_str(), R_OK) == 0;
  const bool native_cache_ready = first_run_native_cache(dir) || access((pac_dir + "/dyld_shared_cache_arm64e").c_str(), R_OK) == 0 ||
                                  access((pac_dir + "/dyld").c_str(), R_OK) == 0;
  const bool native_images_ready = access((pac_dir + "/native-images.sha256").c_str(), R_OK) == 0 ||
                                   access((pac_dir + "/images").c_str(), R_OK) == 0;
  const bool no_wireless = access((dir + "/macos-no-wireless-hardware").c_str(), F_OK) == 0;
  const bool setup_ramdisk = access((dir + "/macos-setup-ramdisk").c_str(), F_OK) == 0;
  const bool apple_push = access((dir + "/macos-apple-push").c_str(), F_OK) == 0;
  const bool app_services = access((dir + "/macos-app-services").c_str(), F_OK) == 0;
  const bool idle_pageout = access((dir + kIdlePageoutFlag).c_str(), F_OK) == 0;
  const bool panel_small = effective_panel_small(dir);
  const bool panel_readback = access((dir + "/macos-panel-readback").c_str(), F_OK) == 0;

  std::string active_volume = "missing";
  unsigned long long original_inode = 0, test_inode = 0;
  bool test_profile_ready = false;
  const std::string active_data = full_root + idroid::path::kMacDataMount;
  const std::string inactive_data = profile_dir + idroid::path::kMacDataMount;
  struct stat a{}, b{};
  const bool has_active = lstat(active_data.c_str(), &a) == 0 && S_ISDIR(a.st_mode);
  const bool has_inactive = lstat(inactive_data.c_str(), &b) == 0 && S_ISDIR(b.st_mode);
  std::ifstream ids(profile_dir + "/volume-inodes");
  if ((ids >> original_inode >> test_inode) && original_inode && test_inode && original_inode != test_inode) {
    if (has_active && has_inactive) {
      test_profile_ready = true;
      if (a.st_ino == test_inode && b.st_ino == original_inode) active_volume = "finder";
      else if (a.st_ino == original_inode && b.st_ino == test_inode) active_volume = "setup";
      else active_volume = "single";
    }
  } else if (has_active) {
    active_volume = "single";
  }

  GpuState current_gpu;
  {
    std::lock_guard lock(gpu_mutex);
    current_gpu = gpu_state;
  }

  bool session_running = false;
  int32_t session_pid = -1;
  std::string session_mode;
  int64_t elapsed_sec = 0;
  {
    std::lock_guard lock(g_session.mutex);
    session_running = g_session.running;
    session_pid = g_session.pid;
    session_mode = g_session.mode;
    if (session_running && g_session.started_ms > 0) {
      elapsed_sec = std::max<int64_t>(0, (now_ms() - g_session.started_ms) / 1000);
    }
  }

  std::string json = "{";
  json += "\"fullImportReady\":" + std::string(full_import_ready ? "true" : "false");
  json += ",\"minimalRootReady\":" + std::string(minimal_root_ready ? "true" : "false");
  json += ",\"nativeCacheReady\":" + std::string(native_cache_ready ? "true" : "false");
  json += ",\"localRestoreReady\":" + std::string(first_run_native_cache(dir) ? "true" : "false");
  json += ",\"nativeImagesReady\":" + std::string(native_images_ready ? "true" : "false");
  json += ",\"activeVolume\":\"" + active_volume + "\"";
  json += ",\"originalInode\":" + std::to_string(original_inode);
  json += ",\"testInode\":" + std::to_string(test_inode);
  json += ",\"testProfileReady\":" + std::string(test_profile_ready ? "true" : "false");
  json += ",\"noWirelessHardware\":" + std::string(no_wireless ? "true" : "false");
  json += ",\"setupRamdisk\":" + std::string(setup_ramdisk ? "true" : "false");
  json += ",\"applePush\":" + std::string(apple_push ? "true" : "false");
  json += ",\"appServices\":" + std::string(app_services ? "true" : "false");
  json += ",\"idlePageout\":" + std::string(idle_pageout ? "true" : "false");
  json += ",\"panelSmall\":" + std::string(panel_small ? "true" : "false");
#ifndef NDEBUG
  json += ",\"desktopBalanceAvailable\":true";
  json += ",\"desktopBalance\":" + std::string(access((dir + "/macos-desktop-balance").c_str(), F_OK) == 0 ? "true" : "false");
  json += ",\"desktopLocal\":" + std::string(access((dir + "/macos-desktop-local").c_str(), F_OK) == 0 ? "true" : "false");
#endif
  json += ",\"panelReadback\":" + std::string(panel_readback ? "true" : "false");
  json += ",\"gpuState\":\"" + std::string(gpu_state_name(current_gpu)) + "\"";
  json += ",\"sessionRunning\":" + std::string(session_running ? "true" : "false");
  json += ",\"sessionPid\":" + std::to_string(session_pid);
  json += ",\"sessionMode\":\"" + json_escape(session_mode) + "\"";
  json += ",\"elapsedSec\":" + std::to_string(elapsed_sec);
  json += "}";
  return make_napi_string(env, json);
}

napi_value select_data_volume_napi(napi_env env, napi_callback_info info) {
  size_t argc = 2;
  napi_value args[2];
  std::string dir, target;
  int status = -EINVAL;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) == napi_ok && argc >= 2 &&
      read_napi_string(env, args[0], &dir) && read_napi_string(env, args[1], &target) &&
      !dir.empty() && dir[0] == '/' && (target == "finder" || target == "setup")) {
    bool running = false;
    {
      std::lock_guard lock(g_session.mutex);
      running = g_session.running;
    }
    if (running) {
      status = -EBUSY;
    } else {
      const std::string scratch = dir + "/macos-session";
      mkdir(scratch.c_str(), 0700);
      const int lock_fd = open((scratch + "/boot.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
      if (lock_fd < 0) {
        status = -errno;
      } else if (flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
        status = -EBUSY;
        close(lock_fd);
      } else {
        const std::string root = dir + "/macos-full-import";
        const std::string profile = finder_profile_dir(dir);
        status = select_full_data(root, profile, target == "finder") ? 0 : -ENOENT;
        close(lock_fd);
      }
    }
  }
  napi_value result;
  napi_create_int32(env, status, &result);
  return result;
}

napi_value set_config_flag(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value args[3];
  std::string dir, name;
  bool enabled = false;
  int status = -EINVAL;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) == napi_ok && argc >= 3 &&
      read_napi_string(env, args[0], &dir) && read_napi_string(env, args[1], &name) &&
      napi_get_value_bool(env, args[2], &enabled) == napi_ok && !dir.empty() && dir[0] == '/') {
    const char* file = nullptr;
    if (name == "no-wireless") file = "/macos-no-wireless-hardware";
    else if (name == "setup-ramdisk") file = "/macos-setup-ramdisk";
    else if (name == "apple-push") file = "/macos-apple-push";
    else if (name == "app-services") file = "/macos-app-services";
    else if (name == "idle-pageout") file = kIdlePageoutFlag;
    else if (name == "panel-small") file = "/macos-panel-small";
#ifndef NDEBUG
    else if (name == "desktop-balance") file = "/macos-desktop-balance";
    else if (name == "desktop-local") file = "/macos-desktop-local";
#endif
    else if (name == "panel-readback") file = "/macos-panel-readback";
    if (file) {
      const std::string path = dir + file;
      if (name == "panel-small") {
        const std::string full_path = dir + "/macos-panel-full";
        if (enabled) {
          (void)unlink(full_path.c_str());
          const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
          if (fd >= 0) { close(fd); status = 0; }
          else status = -errno;
        } else {
          const int rc = (unlink(path.c_str()) == 0 || errno == ENOENT) ? 0 : -errno;
          if (rc == 0 && compact_ram_host()) {
            const int fd = open(full_path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
            if (fd >= 0) { close(fd); status = 0; }
            else status = -errno;
          } else {
            status = rc;
          }
        }
      } else if (enabled) {
        const int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
        if (fd >= 0) {
          close(fd);
          status = 0;
        } else {
          status = -errno;
        }
      } else {
        status = (unlink(path.c_str()) == 0 || errno == ENOENT) ? 0 : -errno;
      }
    }
  }
  napi_value result;
  napi_create_int32(env, status, &result);
  return result;
}

napi_value take_diagnostic_log(napi_env env, napi_callback_info) {
  return make_napi_string(env, diagnostics.take_with_memory());
}

napi_value check_graphics(napi_env env, napi_callback_info) {
  static const auto report = [] {
    return mine::vulkan_check::Probe{}.run(diagnostics);
  }();
  return make_napi_string(env, report);
}

napi_value read_session_status(napi_env env, napi_callback_info info) {
  bool direct = true;
  uint32_t readbacks = 0;
  size_t argc = 2;
  napi_value args[2];
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) == napi_ok && argc == 2) {
    napi_get_value_bool(env, args[0], &direct);
    napi_get_value_uint32(env, args[1], &readbacks);
  }
  GpuState current_gpu;
  std::string adapter;
  {
    std::lock_guard lock(gpu_mutex);
    current_gpu = gpu_state;
    adapter = gpu_name;
  }
  std::string json;
  const uint64_t rss_kib = read_self_rss_kib();
  {
    std::lock_guard lock(g_session.mutex);
    if (g_session.running && g_session.stopping && g_session.pid > 0) {
      const int error = kill(g_session.pid,0) == 0 ? 0 : errno;
      if (g_session.stopped_without_callback(idroid::boot::steady_ms(),error)) {
        diagnostics.record("stop completed without exit callback pid=%d",int(g_session.pid));
        g_session.devices.disconnect();
        g_session.set_pressure_fd(-1);
        g_session.last_exit = 0;
        g_session.stage_detail = "macOS 会话已停止";
      }
    }
    if (g_session.splash.before_desktop(now_ms(),panel_presents.load(),readbacks) &&
        g_session.needs_login_restart(g_session.pressure_fd,g_session.mode,g_session.stage_index,true)) {
      if (kill(g_session.pid,SIGTERM) == 0) {
        g_session.window_restart=true;
        g_session.stage_detail="窗口管理器启动超时，正在重新启动桌面…";
        diagnostics.record("%s","window handoff restarting");
      } else {
        diagnostics.record("%s","window handoff restart failed");
      }
    } else if (g_session.fresh_login && !g_session.splash.finder_ms && !g_session.splash.dock_ms &&
        g_session.needs_login_restart(g_session.pressure_fd,g_session.mode,g_session.stage_index)) {
      if (kill(g_session.pid,SIGTERM) == 0) {
        g_session.login_restart = true;
        g_session.stage_detail = "首次登录服务等待超时，正在重新启动桌面…";
        diagnostics.record("%s","first login restarting");
      } else {
        g_session.fresh_login = false;
        diagnostics.record("%s","first login restart failed");
      }
    }
    const int64_t elapsed = (g_session.running && g_session.started_ms > 0)
        ? std::max<int64_t>(0, (now_ms() - g_session.started_ms) / 1000) : 0;
    json = "{";
    json += "\"running\":" + std::string(g_session.running ? "true" : "false");
    json += ",\"pid\":" + std::to_string(g_session.pid);
    json += ",\"lastExitCode\":" + std::to_string(g_session.last_exit);
    json += ",\"mode\":\"" + json_escape(g_session.mode) + "\"";
    json += ",\"gpuState\":\"" + std::string(gpu_state_name(current_gpu)) + "\"";
    json += ",\"elapsedSec\":" + std::to_string(elapsed);
    const auto compiling_fn = read_gpu_compiling.load(std::memory_order_acquire);
    const bool gpu_compiling = g_session.running && current_gpu == GpuState::Ready &&
        compiling_fn && compiling_fn() > 0;
    const bool loading = g_session.running && g_session.stage_index == 4 &&
        g_session.mode == "macos-native-full-desktop" &&
        g_session.splash.waiting(now_ms(), panel_presents.load(), direct, readbacks,
                                 panel_failed_at.load(), gpu_compiling);
    json += ",\"stageIndex\":" + std::to_string(loading ? 3 : g_session.stage_index);
    const bool desktop = !loading && g_session.running && !g_session.stopping &&
        g_session.stage_index == 4 && g_session.mode == "macos-native-full-desktop";
    const auto& splash = g_session.splash;
    const auto detail = desktop ? (splash.server_down ? "显示服务已退出，等待系统恢复" :
                                    !splash.finder_ms ? "显示服务已重新启动，等待用户桌面" :
                                    !splash.backdrop_ms ? "访达已启动，尚未收到背景组件响应" :
                                    splash.custom ? "访达和桌面背景已启动，使用自定义 Dock 设置" :
                                    splash.overlay_ms ? "访达、桌面背景和 Dock 图标已加载" :
                                    splash.dock_ms ? "检测到 Dock 窗口，尚未收到图标绘制确认" :
                                                     "访达已启动，尚未检测到 Dock 窗口") :
                        (gpu_compiling && g_session.running && !g_session.stopping &&
                         g_session.mode == "macos-native-full-desktop" && g_session.stage_index >= 3)
                            ? "正在预编译图形着色器（首次启动较慢，完成后将自动缓存）…" :
                        loading ? (!splash.backdrop_ms ? "正在加载桌面背景…" :
                                   splash.pending() ? (splash.dock_ms ? "正在加载 Dock 图标…" : "正在等待 Dock 窗口…") :
                                   "正在等待桌面画面刷新…") : g_session.stage_detail;
    json += ",\"stageDetail\":\"" + json_escape(detail) + "\"";
    json += ",\"bootUuid\":\"" + json_escape(g_session.boot_uuid) + "\"";
    json += ",\"rssKiB\":" + std::to_string(rss_kib);
    json += ",\"gpuName\":\"" + json_escape(adapter) + "\"";
    json += ",\"panelPresents\":" + std::to_string(panel_presents.load());
    json += ",\"recentLogs\":[";
    for (size_t i = 0; i < g_session.recent_logs.size(); ++i) {
      if (i > 0) json += ",";
      json += "\"" + json_escape(g_session.recent_logs[i]) + "\"";
    }
    json += "]}";
  }
  return make_napi_string(env, json);
}

struct DirUsage {
  uint64_t bytes = 0;
  uint64_t files = 0;
};

void scan_tree_bounded(const std::string& root, const std::string& skip_prefix,
                       DirUsage* out, size_t* budget, int64_t deadline_ms, bool* complete) {
  namespace fs = std::filesystem;
  std::error_code ec;
  if (!fs::exists(root, ec) || ec) return;
  fs::recursive_directory_iterator it(root, fs::directory_options::skip_permission_denied, ec), end;
  while (!ec && it != end) {
    if (*budget == 0 || now_ms() >= deadline_ms) {
      *complete = false;
      return;
    }
    --(*budget);
    const auto path_str = it->path().string();
    if (!skip_prefix.empty() && path_str == skip_prefix) {
      it.disable_recursion_pending();
      it.increment(ec);
      continue;
    }
    struct stat st{};
    if (lstat(path_str.c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
      out->bytes += static_cast<uint64_t>(st.st_blocks) * 512ULL;
      ++out->files;
    }
    it.increment(ec);
  }
}

napi_value read_storage_usage(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  std::string dir;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 1 ||
      !read_napi_string(env, args[0], &dir) || dir.empty() || dir[0] != '/') {
    return make_napi_string(env, "{\"complete\":false,\"totalBytes\":0,\"categories\":[]}");
  }

  size_t budget = 150000;
  const int64_t deadline = now_ms() + 1800;
  bool complete = true;

  const std::string full_root = dir + "/macos-full-import";
  const std::string active_data = full_root + idroid::path::kMacDataMount;
  DirUsage system_u, active_data_u, standby_data_u, pac_u, minimal_u, session_u, inbox_u;

  scan_tree_bounded(active_data, "", &active_data_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-test-profile", "", &standby_data_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-preview-profile", "", &standby_data_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-qa-profile", "", &standby_data_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-lab-profile", "", &standby_data_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-pac", "", &pac_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-session", "", &session_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-inbox", "", &inbox_u, &budget, deadline, &complete);
  scan_tree_bounded(dir + "/macos-root", "", &minimal_u, &budget, deadline, &complete);
  scan_tree_bounded(full_root, active_data, &system_u, &budget, deadline, &complete);

  const uint64_t total = system_u.bytes + active_data_u.bytes + standby_data_u.bytes +
                         pac_u.bytes + minimal_u.bytes + session_u.bytes + inbox_u.bytes;

  auto cat = [](const char* id, const DirUsage& u) {
    return std::string("{\"id\":\"") + id + "\",\"bytes\":" + std::to_string(u.bytes) +
           ",\"files\":" + std::to_string(u.files) + "}";
  };

  std::string json = "{\"complete\":" + std::string(complete ? "true" : "false") +
                     ",\"totalBytes\":" + std::to_string(total) + ",\"categories\":[" +
                     cat("system", system_u) + "," +
                     cat("activeData", active_data_u) + "," +
                     cat("standbyData", standby_data_u) + "," +
                     cat("pacCache", pac_u) + "," +
                     cat("minimalRoot", minimal_u) + "," +
                     cat("session", session_u) + "," +
                     cat("inbox", inbox_u) + "]}";
  return make_napi_string(env, json);
}

napi_value clean_storage(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value args[1];
  std::string dir;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) != napi_ok || argc < 1 ||
      !read_napi_string(env, args[0], &dir) || dir.empty() || dir[0] != '/') {
    return make_napi_string(env, "{\"ok\":false,\"removedFiles\":0,\"freedBytes\":0,\"message\":\"参数无效\"}");
  }
  {
    std::lock_guard lock(g_session.mutex);
    if (g_session.running) {
      return make_napi_string(env, "{\"ok\":false,\"removedFiles\":0,\"freedBytes\":0,\"message\":\"请先停止运行中的 macOS 会话后再清理\"}");
    }
  }
  const std::string scratch = dir + "/macos-session";
  mkdir(scratch.c_str(), 0700);
  const int lock_fd = open((scratch + "/boot.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (lock_fd < 0 || flock(lock_fd, LOCK_EX | LOCK_NB) != 0) {
    if (lock_fd >= 0) close(lock_fd);
    return make_napi_string(env, "{\"ok\":false,\"removedFiles\":0,\"freedBytes\":0,\"message\":\"会话锁仍被占用，请稍后重试\"}");
  }

  namespace fs = std::filesystem;
  uint64_t removed_files = 0;
  uint64_t freed_bytes = 0;
  std::error_code ec;

  // 1. Clean staged files in macos-inbox.
  const std::string inbox = dir + "/macos-inbox";
  if (fs::exists(inbox, ec) && !ec) {
    for (const auto& entry : fs::directory_iterator(inbox, ec)) {
      struct stat st{};
      if (lstat(entry.path().c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        freed_bytes += static_cast<uint64_t>(st.st_blocks) * 512ULL;
        if (fs::remove(entry.path(), ec) && !ec) ++removed_files;
      }
    }
  }
  // 2. Clean safe transient files in macos-session (preserve boot.lock & parked radio profile items).
  if (fs::exists(scratch, ec) && !ec) {
    for (const auto& entry : fs::directory_iterator(scratch, ec)) {
      const auto name = entry.path().filename().string();
      if (name == "boot.lock" || name == "com.apple.airportd.plist" ||
          name == "BTAudioHALPlugin.driver" || name == "var-before-layout") {
        continue;
      }
      struct stat st{};
      if (lstat(entry.path().c_str(), &st) == 0 && S_ISREG(st.st_mode)) {
        freed_bytes += static_cast<uint64_t>(st.st_blocks) * 512ULL;
        if (fs::remove(entry.path(), ec) && !ec) ++removed_files;
      }
    }
  }
  close(lock_fd);

  std::string json = "{\"ok\":true,\"removedFiles\":" + std::to_string(removed_files) +
                     ",\"freedBytes\":" + std::to_string(freed_bytes) +
                     ",\"message\":\"已完成安全清理（已保留系统镜像与 Data 卷）\"}";
  return make_napi_string(env, json);
}

#include "restore_entry.h"

napi_value read_import_status(napi_env env, napi_callback_info) {
  std::lock_guard lock(g_import.mutex);
  std::string json = "{";
  json += "\"active\":" + std::string(g_import.active ? "true" : "false");
  json += ",\"done\":" + std::string(g_import.done ? "true" : "false");
  json += ",\"failed\":" + std::string(g_import.failed ? "true" : "false");
  json += ",\"fileName\":\"" + json_escape(g_import.file_name) + "\"";
  json += ",\"detectedKind\":\"" + json_escape(g_import.detected_kind) + "\"";
  json += ",\"stage\":\"" + json_escape(g_import.stage) + "\"";
  json += ",\"savedPath\":\"" + json_escape(g_import.saved_path) + "\"";
  json += ",\"error\":\"" + json_escape(g_import.error) + "\"";
  json += ",\"bytesCopied\":" + std::to_string(g_import.bytes_copied);
  json += ",\"bytesTotal\":" + std::to_string(g_import.bytes_total);
  json += "}";
  return make_napi_string(env, json);
}

napi_value cancel_import(napi_env env, napi_callback_info) {
  {
    std::lock_guard lock(g_import.mutex);
    if (g_import.active && restore_channel >= 0) {
      g_import.cancel_requested.store(true);
      g_import.stage = "正在取消并清理导入";
      const char cancel = 1;
      send(restore_channel, &cancel, 1, MSG_NOSIGNAL | MSG_DONTWAIT);
    }
  }
  napi_value result;
  napi_create_int32(env, 0, &result);
  return result;
}

napi_value report_host_devices(napi_env env, napi_callback_info info) {
  napi_value args[13], result;
  size_t count = 13;
  int32_t v[7]{};
  bool valid = napi_get_cb_info(env, info, &count, args, nullptr, nullptr) == napi_ok &&
               (count == 7 || count == 10 || count == 13);
  for (unsigned i = 0; valid && i < 7; ++i)
    valid = napi_get_value_int32(env, args[i], &v[i]) == napi_ok;
  if (valid) {
    idroid::mac_hardware::Sample sample{v[0], bool(v[1] & 1), bool(v[1] & 2), bool(v[1] & 4),
                                       v[2], v[3], v[4], v[5], static_cast<unsigned>(v[6]),
                                       idroid::mac_hardware::battery_health(v[1])};
    idroid::mac_hardware::WifiInfo wifi{};
    if ((count == 10 || count == 13) && sample.wifi == 1 && sample.transport == 1 && sample.wifi_unit) {
      int32_t n;
      if (napi_get_value_int32(env, args[7], &n) == napi_ok && n >= -126 && n < 0) wifi.rssi = n;
      if (napi_get_value_int32(env, args[8], &n) == napi_ok && n >= 2400 && n <= 7125) wifi.frequency = n;
      char bytes[sizeof(wifi.ssid) + 1];
      size_t length, copied;
      if (napi_get_value_string_utf8(env, args[9], nullptr, 0, &length) == napi_ok &&
          length && length <= sizeof(wifi.ssid) &&
          napi_get_value_string_utf8(env, args[9], bytes, sizeof bytes, &copied) == napi_ok &&
          copied == length && !memchr(bytes, 0, length)) {
        wifi.length = length;
        memcpy(wifi.ssid, bytes, length);
      }
      if (count == 13) {
        if (napi_get_value_int32(env, args[10], &n) == napi_ok && n > 0 && n <= 10000)
          wifi.link_speed = static_cast<uint16_t>(n);
        if (napi_get_value_int32(env, args[11], &n) == napi_ok && n >= 0 && n <= 5)
          wifi.security = static_cast<uint8_t>(n);
        char bssid_str[24];
        size_t blen = 0, bcopied = 0;
        if (napi_get_value_string_utf8(env, args[12], nullptr, 0, &blen) == napi_ok && blen == 17 &&
            napi_get_value_string_utf8(env, args[12], bssid_str, sizeof bssid_str, &bcopied) == napi_ok &&
            bcopied == 17) {
          unsigned oct[6]{};
          if (sscanf(bssid_str, "%2x:%2x:%2x:%2x:%2x:%2x",
                     &oct[0], &oct[1], &oct[2], &oct[3], &oct[4], &oct[5]) == 6) {
            for (unsigned i = 0; i < 6; ++i) wifi.bssid[i] = static_cast<uint8_t>(oct[i]);
          }
        }
      }
    }
    std::lock_guard lock(g_session.mutex);
    g_session.devices.publish(sample, wifi);
  }
  napi_get_boolean(env, valid, &result);
  return result;
}

// The Ability callback must never wait for guest work or log consumption.
napi_value report_memory_level(napi_env env, napi_callback_info info) {
  size_t argc = 1;
  napi_value arg, result;
  int32_t value = -1;
  bool sent = false;
  if (napi_get_cb_info(env, info, &argc, &arg, nullptr, nullptr) == napi_ok && argc &&
      napi_get_value_int32(env, arg, &value) == napi_ok) {
    const auto note = idroid::pressure::level(value);
    {
      std::lock_guard lock(g_session.mutex);
      if (note && g_session.running && g_session.pressure_fd >= 0 &&
          (note != idroid::pressure::normal || note != g_session.last_pressure)) {
        sent = send(g_session.pressure_fd, &note, 1, MSG_DONTWAIT | MSG_NOSIGNAL) == 1;
        if (sent) g_session.last_pressure = note;
      }
    }
    if (note == idroid::pressure::warning || note == idroid::pressure::critical) {
      // Forward guest pressure first; then flush host caller thread cache.
      const int flushed = mallopt(M_FLUSH_THREAD_CACHE, 0);
      OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag,
                   "macOS host mallopt flush note=%u rc=%d", unsigned(note), flushed);
    }
  }
  napi_get_boolean(env, sent, &result);
  return result;
}

napi_value init(napi_env env, napi_value exports) {
  napi_property_descriptor methods[] = {
      {"reportHostDevices", nullptr, report_host_devices, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"reportMemoryLevel", nullptr, report_memory_level, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"setPanelSurface", nullptr, set_panel_surface, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"start", nullptr, start, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"stopSession", nullptr, stop_session, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"inspectEnvironment", nullptr, inspect_environment, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"selectDataVolume", nullptr, select_data_volume_napi, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"setConfigFlag", nullptr, set_config_flag, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"takeDiagnosticLog", nullptr, take_diagnostic_log, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"checkGraphics", nullptr, check_graphics, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"readSessionStatus", nullptr, read_session_status, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"readStorageUsage", nullptr, read_storage_usage, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"cleanStorage", nullptr, clean_storage, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"installApplicationFd", nullptr, install_application_fd, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"prepareRestoreFd", nullptr, prepare_restore_fd, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"readImportStatus", nullptr, read_import_status, nullptr, nullptr, nullptr, napi_default, nullptr},
      {"cancelImport", nullptr, cancel_import, nullptr, nullptr, nullptr, napi_default, nullptr},
  };
  napi_define_properties(env, exports, sizeof(methods) / sizeof(methods[0]), methods);
  return exports;
}

napi_module module = {1, 0, nullptr, init, "iharmony", nullptr, {}};
}  // namespace

extern "C" __attribute__((constructor)) void register_iharmony() {
  napi_module_register(&module);
}
#else
}  // namespace
#endif

#if defined(MINE_TECH_PREVIEW)
static void configure_idle_pageout(const std::string& dir) {
  const bool requested = access((dir + kIdlePageoutFlag).c_str(), F_OK) == 0;
  const auto enabled = [](const char* key) {
    const char* value = getenv(key);
    return value && !strcmp(value, "1");
  };
  const char* pretrim = getenv("MINE_TEST_CACHE_PRETRIM");
  if (requested && enabled("MINE_TEST_LOCAL_SERVICES") && enabled("MINE_TEST_SERVICE_MEMORY") &&
      enabled("MINE_TEST_TRACKED_REUSE") && enabled("MINE_TEST_RESERVE_MEMORY") &&
      (!pretrim || strcmp(pretrim, "0") != 0))
    setenv("MINE_TEST_IDLE_PAGEOUT", "1", 1);
  printf("macOS idle pageout requested=%d enabled=%d\n", int(requested), int(enabled("MINE_TEST_IDLE_PAGEOUT")));
}
#endif

extern "C" __attribute__((visibility("default"))) void IHarmonyChild(NativeChildProcess_Args args) {
  // Never inherit this opt-in from another session, including utility modes.
  unsetenv("MINE_TEST_IDLE_PAGEOUT");
  unsetenv("MINE_TEST_COMPACT_12G");
  unsetenv("MINE_TEST_COMPACT_16G");
  for (auto* fd = args.fdList.head; fd; fd = fd->next) {
    if (strcmp(fd->fdName, kLogFd) != 0) continue;
    if (dup2(fd->fd, STDOUT_FILENO) < 0 || dup2(fd->fd, STDERR_FILENO) < 0) _exit(125);
    if (fd->fd > STDERR_FILENO) close(fd->fd);
    break;
  }
  for (auto* fd = args.fdList.head; fd; fd = fd->next) {
    if (!strcmp(fd->fdName, kDevicesFd) && fd->fd > STDERR_FILENO) {
      if (!idroid::mac_hardware::attach(fd->fd)) puts("macOS host devices unavailable");
    } else if (!strcmp(fd->fdName, kPressureFd) && fd->fd > STDERR_FILENO) {
      idroid::ipc::bind_pressure_input(fd->fd);
    } else if (!strcmp(fd->fdName, kSpeakerFd) && fd->fd > STDERR_FILENO) {
      if (!fcntl(fd->fd, F_SETFL, O_NONBLOCK)) idroid::mac_audio::output = fd->fd;
      else close(fd->fd);
    }
  }
  setvbuf(stdout, nullptr, _IONBF, 0);
  std::string params = args.entryParams ? args.entryParams : "";
  const auto split = params.find('\n');
  if (split == std::string::npos) _exit(2);
  const std::string mode = params.substr(0, split);
  const auto resource_separator = params.find('\n', split + 1);
  const std::string dir = params.substr(split + 1, resource_separator == std::string::npos
      ? std::string::npos : resource_separator - split - 1);
  const auto chip_at = resource_separator == std::string::npos ? std::string::npos : params.find('\n', resource_separator + 1);
  const auto gpu_at = chip_at == std::string::npos ? std::string::npos : params.find('\n', chip_at + 1);
  const std::string resources = resource_separator == std::string::npos
      ? std::string() : params.substr(resource_separator + 1, chip_at - resource_separator - 1);
  const auto chip = chip_at == std::string::npos ? "" : params.substr(chip_at + 1, gpu_at - chip_at - 1);
  const auto profile_at = gpu_at == std::string::npos ? std::string::npos : params.find('\n', gpu_at + 1);
  const auto gpu = gpu_at == std::string::npos ? "" : params.substr(gpu_at + 1, profile_at - gpu_at - 1);
  const auto refresh_at = profile_at == std::string::npos ? std::string::npos : params.find('\n', profile_at + 1);
  const auto profile = profile_at == std::string::npos ? std::string_view{} :
      std::string_view(params).substr(profile_at + 1,
          refresh_at == std::string::npos ? std::string_view::npos : refresh_at - profile_at - 1);
  uint32_t host_refresh_hz = 60;
  if (refresh_at != std::string::npos) {
    const unsigned long parsed = strtoul(params.c_str() + refresh_at + 1, nullptr, 10);
    if (parsed >= 60 && parsed <= 120) host_refresh_hz = static_cast<uint32_t>(parsed);
  }
  const bool defer_web = idroid::boot::Display::defer_web(profile);
  printf("ncp entry mode=%s uid=%d page=%ld\n", mode.c_str(), getuid(), sysconf(_SC_PAGESIZE));
#ifndef MINE_RUNTIME_CHILD
  if (mode == "restore-ipsw" || mode == "install-application")
    run_restore_child(args, dir, resources, mode == "install-application");
#endif
  if (mode == "host") {
    const int status = idroid_host_probe();
    printf("host probe exit=%d\n", status);
    _exit(status);
  }
  if (mode == "memory") {
    idroid::log_init();
    idroid::install_signal_handlers();
    idroid::thread_prepare(false);
    const int status = check_memory_copy();
    printf("memory probe exit=%d\n", status);
    _exit(status);
  }
  if (mode == "thread") {
    idroid::log_init();
    idroid::install_signal_handlers();
    idroid::thread_prepare();
    puts("ikernel thread_prepare completed");
    _exit(0);
  }
  if (mode == "bare") {
    const std::string root = dir + "/arm64-probe";
    const char* command[] = {"ikernel", "--root", root.c_str(), "--scratch", root.c_str(),
                             "--log", "load,trap,enter", "--bare-probe", "/bare-arm64", nullptr};
    _exit(ikernel_main(9, const_cast<char**>(command)));
  }
  // Standalone tests use only the small CLI root. Never select or
  // swap a full desktop Data pair for this test.
  const bool io_test = mode == "macos-io-test";
  const bool cxx_test = mode == "macos-cxx-test";
  const bool cli_test = io_test || cxx_test;
  const bool trace_macos = mode == "macos-launchd-trace";
  const bool display_probe = mode == "macos-display-probe";
  const bool full_volumes = mode == "macos-full-volumes";
  const bool imported_desktop = mode == "macos-native-full-desktop";
  const bool ui_test = imported_desktop || mode == "macos-native-ui-test";
  if (imported_desktop && !first_run_native_cache(dir)) _exit(125);
  // Read the host preference once per session, before PID 1 scans its jobs.
  if (ui_test && access((dir + "/macos-apple-push").c_str(), F_OK) == 0)
    setenv("MINE_MAC_APPLE_PUSH", "1", 1);
  else
    unsetenv("MINE_MAC_APPLE_PUSH");
  if (ui_test) printf("macOS Apple push job enabled=%d\n", int(getenv("MINE_MAC_APPLE_PUSH") != nullptr));
  if (ui_test && access((dir + "/macos-app-services").c_str(), F_OK) == 0)
    setenv("MINE_MAC_APP_SERVICES", "1", 1);
  else
    unsetenv("MINE_MAC_APP_SERVICES");
  if (ui_test) printf("macOS extended app services enabled=%d\n", int(getenv("MINE_MAC_APP_SERVICES") != nullptr));
  const bool native_desktop = (ui_test && !imported_desktop) || mode == "macos-native-test-desktop";
  const bool test_desktop = mode == "macos-test-desktop" || native_desktop;
  const bool native_metal = mode == "macos-native-metal";
  const bool check_https = mode == "macos-native-https-check";
  const bool check_files = mode == "macos-native-file-check" || check_https;
  const bool native_abi = mode == "macos-native-abi" || native_metal || check_files;
  const bool abi_probe = mode == "macos-full-abi" || native_abi;
  const bool full_root = imported_desktop || test_desktop || full_volumes || abi_probe || mode == "macos-full-cli" || mode == "macos-full-desktop" ||
                         mode == "macos-full-desktop-trace";
  const bool full_trace = mode == "macos-full-desktop-trace";
  const bool desktop_trace = mode == "macos-desktop-trace" || full_trace;
  const bool desktop_macos = imported_desktop || test_desktop || mode == "macos-desktop" || mode == "macos-full-desktop" ||
                             desktop_trace || display_probe;
  const bool boot_macos = trace_macos || desktop_macos || mode == "macos-launchd";
  const bool metal_macos = mode == "macos-metal" || native_metal;
  if (cli_test || mode == "macos-cli" || full_root || boot_macos || metal_macos) {
    const std::string root = dir + (full_root ? "/macos-full-import" : "/macos-root");
    if (full_root && access((root + "/.full-import-ready").c_str(), R_OK) != 0) {
      puts("macOS full-volume import is incomplete");
      _exit(125);
    }
    const std::string scratch = dir + "/macos-session";
    if (mkdir(scratch.c_str(), 0700) != 0 && errno != EEXIST) {
      printf("macOS session directory: %s\n", strerror(errno));
      _exit(125);
    }
    // Keep the lock across guest forks so a second boot cannot reset the shared files.
    const int lock = open((scratch + "/boot.lock").c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX | LOCK_NB) != 0) {
      printf("macOS session lock: %s\n", strerror(errno));
      _exit(125);
    }
    auto& machine = mine::hardware::profile;
    mine::hardware::describe(machine, OH_GetManufacture(), OH_GetMarketName(), OH_GetProductModel(),
                             chip.c_str(), gpu.c_str());
    const bool has_id = mine::hardware::identity(machine, dir);
    printf("macOS hardware %s (%s) CPU %s GPU %s platform ID %s\n", machine.product.c_str(),
           machine.model.c_str(), machine.chip.c_str(), machine.gpu.c_str(), has_id ? "ready" : "unavailable");
    if (check_files) {
      // Diagnostics only see an already active test pair. Do not switch Data
      // or select an imported user's system for a standalone file probe.
      unsigned long long original = 0, test = 0;
      struct stat active{};
      std::ifstream ids(finder_profile_dir(dir) + "/volume-inodes");
      if (!(ids >> original >> test) || !original || !test || original == test ||
          lstat((root + idroid::path::kMacDataMount).c_str(), &active) ||
          !S_ISDIR(active.st_mode) || active.st_ino != test ||
          access((root + "/.full-metadata-restored").c_str(), F_OK)) _exit(125);
    } else if (full_root && !select_full_data(root, finder_profile_dir(dir), test_desktop)) {
      printf("macOS Data pair unavailable: %s\n", strerror(errno));
      _exit(125);
    }
    if (ui_test) {
      constexpr int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_DIRECTORY;
      int fd = open((root + idroid::path::kMacDataMount).c_str(), flags);
      for (const char* part : {"Library", "Preferences", "SystemConfiguration"}) {
        if (fd < 0) break;
        int next = openat(fd, part, flags);
        close(fd);
        fd = next;
      }
      if (fd >= 0) {
        if (mine::hardware::seed_name(fd, machine)) puts("macOS hardware initialized preview computer name");
        close(fd);
      }
    }
    if (ui_test && idroid::boot::Display::worker_small(profile))
      setenv("MINE_MACOS_PANEL_SMALL", "1", 1);
    const auto restored = root + "/.full-metadata-restored";
    const bool needs_metadata = !full_root || access(restored.c_str(), F_OK) != 0;
    if (access((root + "/usr/lib/dyld").c_str(), R_OK) != 0 ||
        (needs_metadata &&
         (!restore_firmware_metadata(root, &scratch) || !restore_macos_modes(root))) ||
        !attach_macos_private(root)) {
      printf("macOS root must contain staged dyld and valid filesystem metadata\n");
      _exit(125);
    }
    if (full_root && needs_metadata) {
      if (imported_desktop && !set_desktop_owner(root + idroid::path::kMacDataMount)) {
        puts("macOS local desktop home unavailable");
        _exit(125);
      }
      const int marker = open(restored.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
      if (marker < 0) {
        printf("macOS metadata completion marker: %s\n", strerror(errno));
        _exit(125);
      }
      close(marker);
    }
    // The 26B131 template contains the directory and mode, but the
    // unprivileged importer loses APFS uid/gid. Restore the dedicated
    // service home from the original _analyticsd record on the test Data
    // only. Never replace an owner recorded by the guest.
    if (imported_desktop || test_desktop) {
      const auto home = root + idroid::path::kMacDataMount + "/private/var/db/analyticsd";
      const int fd = open(home.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
      const uint32_t owner[2] = {263, 263};
      if (fd >= 0) {
        if (fsetxattr(fd, "user.idroid.owner", owner, sizeof owner, XATTR_CREATE) == 0)
          puts("macOS workspace restored analyticsd home owner");
        else if (errno != EEXIST)
          printf("macOS workspace owner restore error %d\n", errno);
        close(fd);
      }
    }
    if (imported_desktop) {
      printf("macOS volume icon v1 installed=%d\n", mine::icons::seed_volume_icon(root));
      const int moved = mine::icons::upgrade_indexes(root + idroid::path::kMacDataMount);
      printf("macOS icon render v1 indexes=%d\n", moved);
    }
    bool balanced = false;
#ifndef NDEBUG
      if (ui_test && test_desktop && mode == "macos-native-ui-test") {
        std::ifstream trial(dir + "/macos-icon-index");
        std::string bucket, key, extra;
        unsigned long long volume, active, saved;
        if ((trial >> bucket >> key >> volume >> active >> saved) && !(trial >> extra)) {
          const bool changed = mine::icons::switch_index(root + idroid::path::kMacDataMount,
                                                       bucket, key, volume, active, saved);
          printf("macOS icon index trial changed=%d\n", changed);
        }
      }
#endif
    if (ui_test) {
      setenv("MINE_TEST_VIRTUAL_DISPLAY", "1", 1);
      if (imported_desktop) {
        balanced = true;
#ifndef NDEBUG
        if (access((dir + "/macos-ui-waits").c_str(), F_OK) == 0)
          setenv("MINE_TEST_UI_WAITS", "1", 1);
#endif
        // Set defaults without overwriting explicit opt-out ("0") values.
        for (const char* flag : {"MINE_TEST_SERVICE_MEMORY", "MINE_TEST_WINDOW_RESERVE",
             "MINE_TEST_LOCAL_SERVICES", "MINE_TEST_SERVICE_BUDGET", "MINE_TEST_RESERVE_MEMORY",
             "MINE_TEST_CACHE_SOURCE", "MINE_TEST_CACHE_COMPACT",
             "MINE_TEST_TRACKED_REUSE"})
          setenv(flag, "1", 0);
        // Choose once before loading dyld. The pressure sampler starts later.
        const uint64_t host_phys = idroid::host_memory_stats::capacity().physical;
        const bool long_runs = idroid::host_memory_stats::long_cache_runs(
            host_phys,
            access((dir + "/macos-cache-long").c_str(), F_OK) == 0,
            access((dir + "/macos-cache-short").c_str(), F_OK) == 0);
        setenv("MINE_TEST_CACHE_LONG", long_runs ? "1" : "0", 0);
        if (idroid::host_memory_stats::tablet_12g_tier(host_phys) &&
            access((dir + "/macos-no-compact-12g").c_str(), F_OK) != 0)
          setenv("MINE_TEST_COMPACT_12G", "1", 1);
        else
          unsetenv("MINE_TEST_COMPACT_12G");
        if (idroid::host_memory_stats::compact_16g_tier(host_phys) &&
            access((dir + "/macos-no-compact-16g").c_str(), F_OK) != 0)
          setenv("MINE_TEST_COMPACT_16G", "1", 1);
        else
          unsetenv("MINE_TEST_COMPACT_16G");
        if (access((dir + "/macos-no-tracked-reuse").c_str(), F_OK) == 0)
          setenv("MINE_TEST_TRACKED_REUSE", "0", 1);
        if (access((dir + "/macos-no-service-heap").c_str(), F_OK) == 0)
          setenv("MINE_TEST_SERVICE_HEAP", "0", 1);
        if (access((dir + "/macos-no-cache-pretrim").c_str(), F_OK) == 0)
          setenv("MINE_TEST_CACHE_PRETRIM", "0", 1);
#if defined(MINE_TECH_PREVIEW)
        configure_idle_pageout(dir);
#endif
        if (access((dir + "/macos-no-file-snapshot").c_str(), F_OK) == 0)
          setenv("MINE_TEST_FILE_SNAPSHOT","0",1);
        else
          setenv("MINE_TEST_FILE_SNAPSHOT","1",0);
        if (access((dir + "/macos-no-lazy-cache").c_str(), F_OK) == 0)
          setenv("MINE_TEST_LAZY_CACHE","0",1);
        else
          setenv("MINE_TEST_LAZY_CACHE","1",0);
        printf("macOS policy tracked_reuse=%s service_heap=%s pretrim=%s lazy_cache=%s compact_12g=%d compact_16g=%d refresh_hz=%u\n",
               getenv("MINE_TEST_TRACKED_REUSE") ? getenv("MINE_TEST_TRACKED_REUSE") : "default",
               getenv("MINE_TEST_SERVICE_HEAP") ? getenv("MINE_TEST_SERVICE_HEAP") : "default",
               getenv("MINE_TEST_CACHE_PRETRIM") ? getenv("MINE_TEST_CACHE_PRETRIM") : "default",
               getenv("MINE_TEST_LAZY_CACHE") ? getenv("MINE_TEST_LAZY_CACHE") : "default",
               int(getenv("MINE_TEST_COMPACT_12G") != nullptr),
               int(getenv("MINE_TEST_COMPACT_16G") != nullptr),
               host_refresh_hz);
        bool controls = false;
        const bool pcm = idroid::mac_audio::output >= 0 &&
            idroid::mac_audio::prepare(root + idroid::path::kMacDataMount, resources, &controls);
        if (pcm) setenv("MINE_TEST_CLOCK_24MHZ", "1", 1);
        printf("macOS local desktop PCM ready=%d controls=%d\n", pcm, controls);
      }
#ifndef NDEBUG
      else {
      const bool speaker = idroid::mac_audio::output >= 0 &&
          finder_profile_dir(dir) != dir + "/macos-test-profile" &&
          idroid::mac_audio::prepare(root + idroid::path::kMacDataMount, resources);
      printf("macOS PCM preview driver ready=%d\n", speaker);
      if (speaker || access((dir + "/macos-clock-24mhz").c_str(), F_OK) == 0)
        setenv("MINE_TEST_CLOCK_24MHZ", "1", 1);
      else
        unsetenv("MINE_TEST_CLOCK_24MHZ");
      // Drag metrics can run without forcing GPU writer or per-present logs.
      if (access((dir + "/macos-panel-timing").c_str(), F_OK) == 0 ||
          access((dir + "/macos-drag-metrics").c_str(), F_OK) == 0)
        setenv("MINE_TEST_DRAG_TIMING", "1", 1);
      else
        unsetenv("MINE_TEST_DRAG_TIMING");
      balanced = mode == "macos-native-ui-test" && access((dir + "/macos-desktop-balance").c_str(), F_OK) == 0;
      const bool trial_budget = access((dir + "/macos-service-budget").c_str(), F_OK) == 0;
      const bool budget = balanced || trial_budget;
      if (budget && access((dir + "/macos-service-cohort").c_str(), F_OK) == 0)
        setenv("MINE_TEST_SERVICE_COHORT", "1", 1);
      else
        unsetenv("MINE_TEST_SERVICE_COHORT");
      if (balanced)
        setenv("MINE_TEST_SERVICE_MEMORY", "1", 1);
      else
        unsetenv("MINE_TEST_SERVICE_MEMORY");
      // One persistent preference controls the measured desktop profile.
      // Turning off foreground priority also suspends the whole profile.
      const bool local = balanced && access((dir + "/macos-desktop-local").c_str(), F_OK)==0;
      if (local || (balanced && access((dir + "/macos-service-window").c_str(), F_OK)==0))
        setenv("MINE_TEST_WINDOW_RESERVE","1",1);
      else
        unsetenv("MINE_TEST_WINDOW_RESERVE");
      if (balanced && access((dir + "/macos-service-memory").c_str(), F_OK)==0)
        setenv("MINE_TEST_SERVICE_BURST","1",1);
      else
        unsetenv("MINE_TEST_SERVICE_BURST");
      if (balanced) puts("macOS desktop foreground profile enabled");
      if (local) {
        setenv("MINE_TEST_LOCAL_SERVICES","1",1);
        puts("macOS desktop local services trial enabled");
      } else unsetenv("MINE_TEST_LOCAL_SERVICES");
      const bool survey = budget && access((dir + "/macos-cache-survey").c_str(), F_OK) == 0;
      if (survey) setenv("MINE_TEST_CACHE_SURVEY", "1", 1);
      else unsetenv("MINE_TEST_CACHE_SURVEY");
      if (budget && access((dir + "/macos-cache-pretrim").c_str(), F_OK)==0)
        setenv("MINE_TEST_CACHE_PRETRIM","1",1);
      else unsetenv("MINE_TEST_CACHE_PRETRIM");
      if (budget)
        setenv("MINE_TEST_SERVICE_BUDGET", "1", 1);
      else
        unsetenv("MINE_TEST_SERVICE_BUDGET");
      if (trial_budget)
        setenv("MINE_TEST_SERVICE_TRIAL", (dir + "/macos-service-trial").c_str(), 1);
      else
        unsetenv("MINE_TEST_SERVICE_TRIAL");
      if (budget || access((dir + "/macos-reserve-memory").c_str(), F_OK) == 0)
        setenv("MINE_TEST_RESERVE_MEMORY", "1", 1);
      else
        unsetenv("MINE_TEST_RESERVE_MEMORY");
      // Measure cache trimming independently of launchd slot admission.
      if (access((dir + "/macos-exec-memory").c_str(), F_OK) == 0)
        setenv("MINE_TEST_EXEC_MEMORY", "1", 1);
      else
        unsetenv("MINE_TEST_EXEC_MEMORY");
      if (access((dir + "/macos-service-heap").c_str(), F_OK) == 0)
        setenv("MINE_TEST_SERVICE_HEAP", "1", 1);
      else
        unsetenv("MINE_TEST_SERVICE_HEAP");
      if (balanced && local && access((dir + "/macos-tracked-reuse").c_str(), F_OK) == 0) {
        setenv("MINE_TEST_TRACKED_REUSE", "1", 1);
        puts("macOS tracked reusable pages trial enabled");
      } else unsetenv("MINE_TEST_TRACKED_REUSE");
      if (balanced || access((dir + "/macos-cache-source").c_str(), F_OK) == 0)
        setenv("MINE_TEST_CACHE_SOURCE", "1", 1);
      else
        unsetenv("MINE_TEST_CACHE_SOURCE");
      const bool drain=access((dir + "/macos-drain-reclaim").c_str(), F_OK) == 0;
      if (drain) setenv("MINE_TEST_DRAIN_RECLAIM", "1", 1);
      else unsetenv("MINE_TEST_DRAIN_RECLAIM");
      if (drain || access((dir + "/macos-desktop-reclaim").c_str(), F_OK) == 0)
        setenv("MINE_TEST_DESKTOP_RECLAIM", "1", 1);
      else
        unsetenv("MINE_TEST_DESKTOP_RECLAIM");
      if (balanced || access((dir + "/macos-cache-compact").c_str(), F_OK) == 0)
        setenv("MINE_TEST_CACHE_COMPACT", "1", 1);
      else
        unsetenv("MINE_TEST_CACHE_COMPACT");
      if (local)
        setenv("MINE_TEST_CACHE_LONG", "1", 1);
      else
        unsetenv("MINE_TEST_CACHE_LONG");
      if (access((dir + "/macos-cache-data").c_str(), F_OK) == 0)
        setenv("MINE_TEST_CACHE_DATA", "1", 1);
      else
        unsetenv("MINE_TEST_CACHE_DATA");
      if (access((dir + "/macos-cache-pressure").c_str(), F_OK) == 0)
        setenv("MINE_TEST_CACHE_PRESSURE", "1", 1);
      else
        unsetenv("MINE_TEST_CACHE_PRESSURE");
      if (access((dir + "/macos-launch-demand").c_str(), F_OK) == 0)
        setenv("MINE_TEST_LAUNCH_DEMAND", "1", 1);
      else
        unsetenv("MINE_TEST_LAUNCH_DEMAND");
      if (access((dir + "/macos-panel-layers").c_str(), F_OK) == 0)
        setenv("MINE_TEST_PANEL_LAYERS", "1", 1);
      else
        unsetenv("MINE_TEST_PANEL_LAYERS");
      if (access((dir + "/macos-port-lifecycle").c_str(), F_OK) == 0)
        setenv("MINE_TEST_PORT_LIFECYCLE", "1", 1);
      else
        unsetenv("MINE_TEST_PORT_LIFECYCLE");
      if (access((dir + "/macos-ui-waits").c_str(), F_OK) == 0)
        setenv("MINE_TEST_UI_WAITS", "1", 1);
      else
        unsetenv("MINE_TEST_UI_WAITS");
      if (access((dir + "/macos-url-sample").c_str(), F_OK) == 0)
        setenv("MINE_TEST_URL_SAMPLE", "1", 1);
      else
        unsetenv("MINE_TEST_URL_SAMPLE");
      }
#endif
      setenv("MINE_DESKTOP_NET", (dir + "/macos-network.json").c_str(), 1);
      if (access((dir + "/macos-native-dnssd").c_str(), F_OK) == 0) setenv("MINE_NATIVE_DNSSD", "1", 1);
      else unsetenv("MINE_NATIVE_DNSSD");
    }
    unsetenv("MINE_TEST_STATIC_BACKDROP");
    if (imported_desktop || test_desktop) {
      const bool preview = imported_desktop || finder_profile_dir(dir) != dir + "/macos-test-profile";
      const bool demand = preview && balanced && !resources.empty();
      // Start only our two test jobs in the guest's 501 domain. Revert
      // both definitions before boot if the coordinator cannot be staged.
      // In compatibility mode, on 1.2, or on compact 12/16 GB hosts, leave
      // the first WebKit workload to Safari so login does not launch WebKit
      // workers during peak boot memory pressure. Finder, Dock, wallpaper
      // and network jobs start as before.
      const bool compact_mem = getenv("MINE_TEST_COMPACT_12G") != nullptr ||
                               getenv("MINE_TEST_COMPACT_16G") != nullptr;
      const bool warm_web = !imported_desktop || (!defer_web && !compact_mem);
      if (!demand || !select_test_file_types(root,true,true) ||
          !preview_backdrop(root,resources,true,true,warm_web)) {
        if (demand) puts("macOS desktop registration falling back to RunAtLoad");
        if (!select_test_file_types(root,ui_test))
          puts("macOS workspace could not configure test user file type registration");
        if (preview && !preview_backdrop(root, resources, ui_test, false, warm_web))
          puts("macOS workspace static backdrop not installed");
      } else if (getenv("MINE_TEST_LOCAL_SERVICES") &&
                 access((dir + "/macos-system-wallpaper").c_str(), F_OK) < 0 && errno == ENOENT) {
        // Only the local preview with verified helper and Aqua jobs has
        // its own opaque desktop. Keep the normal provider on any fallback.
        setenv("MINE_TEST_STATIC_BACKDROP","1",1);
        puts("macOS local preview using static desktop background");
      }
    }
    if (imported_desktop && !prepare_desktop_images(root)) {
      printf("macOS local image cache unavailable: %s\n", strerror(errno));
      _exit(125);
    }
    if (full_root && desktop_macos) {
      const bool absent = access((dir + "/macos-no-wireless-hardware").c_str(), F_OK) == 0;
      if (!absent && errno != ENOENT) _exit(125);
      const bool no_wifi = absent || (imported_desktop && !idroid::mac_hardware::source);
      if (!select_radio_profile(root, scratch, no_wifi, absent || imported_desktop)) {
        printf("macOS radio profile selection failed: %s\n", strerror(errno));
        _exit(125);
      }
    }
    const char* program = check_files ? "/Library/MineTLV/pathlookup" :
                          cxx_test ? "/usr/local/bin/mine-cxx-test" :
                          io_test ? "/usr/local/bin/mine-io-test" :
                          abi_probe ? "/Library/mine-desktop-abi" :
                          boot_macos ? "/sbin/launchd" :
                          metal_macos ? "/usr/local/bin/metalclear" :
                          full_volumes ? "/bin/df" : "/usr/bin/sw_vers";
    // Keep boot progress and failures, but don't continuously trace IPC,
    // unimplemented calls or frame timings in an interactive session.
#ifndef NDEBUG
    if (ui_test && access((dir + "/macos-settings-io").c_str(), F_OK) == 0)
      setenv("MINE_TEST_SETTINGS_IO", "1", 1);
    else
      unsetenv("MINE_TEST_SETTINGS_IO");
#endif
    const bool normal_log = (io_test || ui_test) && access((dir + "/macos-verbose-log").c_str(), F_OK) != 0;
    const char* command[32] = {"ikernel", "--root", root.c_str(), "--scratch", scratch.c_str(),
                             "--macos", "--panel-port", desktop_macos ? "27042" : "0", "--log",
                             trace_macos ? "load,missing,trap,caller,enter,path" :
                             metal_macos ? "load,missing,path,trap,enter" :
                             (display_probe || desktop_trace) ? "load,missing,trap,enter,caller,frames,path,vm" :
                             normal_log ? "load" : desktop_macos ? "load,missing,frames" : boot_macos ? "load,missing,path" : "load,missing",
                             "--only", trace_macos ? "WindowServer,loginwindow,opendirectoryd,runningboardd" :
                             display_probe ? "WindowServer,loginwindow,dirhelper,cfprefsd,clocksyncd" :
                             full_trace ? "WindowServer,coreservicesd,dirhelper,loginwindow,Language Chooser,Setup Assistant,SetupAssistantSpringboard,"
                                          "mbsystemadministration,MiniLauncher,writeconfig,logind,xpcroleaccountd" :
                             desktop_trace ? "launchd,WindowServer,loginwindow,Language Chooser,coreservicesd,Setup Assistant,"
                                             "SetupAssistantSpringboard,MiniLauncher,"
                                             "mbsystemadministration,diskimagescontroller,opendirectoryd,"
                                             "bootinstalld,CoreServicesUIAgent,runningboardd,dirhelper" : native_metal ? "mine-desktop-abi" : metal_macos ? "metalclear" : "",
                             "--share-cache-text", (cli_test || native_abi || native_desktop || imported_desktop) ? "--native-pauth" : "--rewritten-pauth", "--breakpoint-svc",
                             "--host-tls"};
    int argc = 16;
    char refresh_arg[16]{};
    uint32_t target_refresh = ui_test ? host_refresh_hz : 60;
#ifndef NDEBUG
    // Compare Core Animation pacing with the measured 120 Hz native
    // panel. Keep ordinary starts and non-UI checks on their defaults.
    if (ui_test && access((dir + "/macos-panel-beat120").c_str(), F_OK) == 0) {
      target_refresh = 120;
    }
#endif
    if (ui_test && access((dir + "/macos-panel-beat60").c_str(), F_OK) == 0) {
      target_refresh = 60;
    }
    if (ui_test && target_refresh > 60 && target_refresh <= 120) {
      snprintf(refresh_arg, sizeof refresh_arg, "%u", target_refresh);
      command[argc++] = "--refresh";
      command[argc++] = refresh_arg;
    }
    const std::string cache = dir + (first_run_native_cache(dir) ? kImportedCache : "/macos-pac");
    if (imported_desktop || cli_test || native_abi || native_desktop) {
      // Keep the installed cache and prepared system available for comparison.
      command[argc++] = "--macos-native-cache";
      command[argc++] = cache.c_str();
      if (imported_desktop || native_desktop || check_files) command[argc++] = "--macos-native-images";
    }
    // The standalone HTTP check uses the same host DNS-SD endpoint as
    // Finder. There is no mDNSResponder daemon in a one-process test.
    if ((abi_probe && !check_https) || full_trace) command[argc++] = "--macos-path-sockets";
    else if (imported_desktop || native_desktop || check_https) command[argc++] = "--macos-stream-sockets";
    const auto socket_path = dir + "/idroid-gpu.sock";
    if (metal_macos || desktop_macos) {
      command[argc++] = "--gpu";
      command[argc++] = socket_path.c_str();
    }
    if (desktop_trace) {
      command[argc++] = "--guest-env";
      command[argc++] = "OS_ACTIVITY_DT_MODE=1";
    }
    if (display_probe) {
      command[argc++] = "--guest-env";
      command[argc++] = "XBS_DISABLE_LIBINFO=YES";
    }
    if (!resources.empty()) {
      command[argc++] = "--macos-resources";
      command[argc++] = resources.c_str();
    }
    if (cxx_test) {
      // Private to this command, never applied to a GUI boot or a full Data.
      command[argc++] = "-e";
      command[argc++] = "DYLD_LIBRARY_PATH=/usr/local/bin/mine-cxx-libs";
    }
    command[argc++] = program;
    if (check_files) command[argc++] = check_https ? "--https" : "--selftest";
    if (io_test) command[argc++] = "selftest";
    if (cxx_test) command[argc++] = "throw";
    if (full_volumes) {
      command[argc++] = "/System/Cryptexes/OS";
      command[argc++] = "/System/Volumes/Preboot/Cryptexes/OS";
      command[argc++] = "/System/Cryptexes/App";
      command[argc++] = "/System/Volumes/Preboot/Cryptexes/App";
    }
#if defined(MINE_UPDATE_LOOKUP_TRIAL)
    // The imported desktop sets defaults in release builds too. The debug
    // profile controls above apply only to the alternate test desktop.
    if (imported_desktop) {
      const char* local = getenv("MINE_TEST_LOCAL_SERVICES");
      if (local && !strcmp(local, "1")) {
        idroid::system_jobs::claim_update_trial(dir.c_str());
        puts("macOS imported desktop requested update lookup trial");
      }
    }
#endif
    _exit(ikernel_main(argc, const_cast<char**>(command)));
  }

  // No fallback to an unrelated guest root for unknown launch modes.
  _exit(2);
}
