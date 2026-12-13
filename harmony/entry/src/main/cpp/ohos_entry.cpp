// SPDX-License-Identifier: GPL-3.0-or-later
#include <AbilityKit/native_child_process.h>
#include <hilog/log.h>
#include <napi/native_api.h>

#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <fcntl.h>
#include <fstream>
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

enum class GpuState { Idle, Starting, Ready, Failed };
std::mutex gpu_mutex;
std::condition_variable gpu_changed;
GpuState gpu_state = GpuState::Idle;

void update_gpu_state(GpuState state) {
  {
    std::lock_guard lock(gpu_mutex);
    gpu_state = state;
  }
  gpu_changed.notify_all();
}

void run_gpu_host(const std::string& dir, bool trace) {
  setenv("XDG_CACHE_HOME", dir.c_str(), 1);
  void* host = dlopen("libiharmony_gpu.so", RTLD_NOW | RTLD_LOCAL);
  using RunHost = int (*)(int, char**, void (*)());
  auto run = host ? reinterpret_cast<RunHost>(dlsym(host, "idroid_gpu_host_main")) : nullptr;
  if (run) {
    const auto socket_path = dir + "/idroid-gpu.sock";
    const char* argv[] = {"gpu-host", trace ? "--trace-draws" : "-v", "--surface-ram", "512", socket_path.c_str(), nullptr};
    const int status = run(5, const_cast<char**>(argv), [] { update_gpu_state(GpuState::Ready); });
    OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "GPU host stopped with status %{public}d", status);
  } else {
    OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "GPU host load failed: %{public}s", dlerror());
  }
  update_gpu_state(GpuState::Failed);
}

bool ensure_gpu_host(const std::string& dir, bool trace) {
  std::unique_lock lock(gpu_mutex);
  // The hardware Vulkan driver is visible to the UI application process. One GPU
  // host lives there for the lifetime of the process and serves its guest NCPs.
  if (gpu_state == GpuState::Idle) {
    gpu_state = GpuState::Starting;
    try {
      std::thread(run_gpu_host, dir, trace).detach();
    } catch (...) {
      gpu_state = GpuState::Failed;
      gpu_changed.notify_all();
    }
  }
  gpu_changed.wait_for(lock, std::chrono::seconds(15),
                       [] { return gpu_state != GpuState::Starting; });
  return gpu_state == GpuState::Ready;
}

bool hardware_mode(std::string_view mode) {
  return mode == "launchd-gpu" || mode == "metaldev" || mode == "metalclear" || mode == "macos-metal" || mode == "macos-native-metal" ||
         mode == "macos-desktop" || mode == "macos-desktop-trace" || mode == "macos-display-probe" ||
         mode == "macos-full-desktop" || mode == "macos-full-desktop-trace" || mode == "macos-test-desktop" ||
         mode == "macos-native-test-desktop" || mode == "macos-native-ui-test";
}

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

// Optional hardware profile for an already imported System. The host owns
// the Wi-Fi interface and supplies no Darwin HCI controller. Keep the two
// absent-device components outside the guest, without altering their bytes.
// The boot lock serializes this with Data selection. Never replace a file.
bool select_radio_profile(const std::string& root, const std::string& scratch, bool absent) {
  int saved = open(scratch.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (saved < 0) return false;
  auto select = [&](const char* folder, const char* name, bool directory) {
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
  bool ok = select("System/Library/LaunchDaemons", "com.apple.airportd.plist", false) &&
            select("System/Library/Audio/Plug-Ins/HAL", "BTAudioHALPlugin.driver", true);
  close(saved);
  return ok;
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

void child_exited(int32_t pid, int32_t signal) {
  OH_LOG_Print(LOG_APP, signal ? LOG_WARN : LOG_INFO, kDomain, kTag,
               "ncp exit pid=%{public}d status=%{public}d", pid, signal);
}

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

void forward_log(int fd, int pid) {
  if (FILE* input = fdopen(fd, "r")) {
    char line[512];
    while (fgets(line, sizeof line, input)) {
      line[strcspn(line, "\n")] = '\0';
      OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "[%{public}d] %{public}s", pid, line);
    }
    fclose(input);
  } else {
    close(fd);
  }
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "ncp log closed pid=%{public}d", pid);
}

int start_child(const char* dir, const char* mode, const char* resources) {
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
  NativeChildProcess_Fd log_fd{const_cast<char*>(kLogFd), channel[1], nullptr};
  NativeChildProcess_Args args{params.data(), {&log_fd}};
  NativeChildProcess_Options options{};
  options.isolationMode = NCP_ISOLATION_MODE_NORMAL;
  int32_t pid = -1;
  int code = OH_Ability_StartNativeChildProcess("libiharmony.so:IHarmonyChild", args, options, &pid);
  close(channel[1]);
  if (code != 0 || pid <= 0) {
    close(channel[0]);
    return code ? code : -ECHILD;
  }
  OH_LOG_Print(LOG_APP, LOG_INFO, kDomain, kTag, "ncp started mode=%{public}s pid=%{public}d", mode, pid);
  std::thread(forward_log, channel[0], pid).detach();
  return 0;
}

int request_guest(const char* dir, const char* mode, const char* resources) {
#ifdef IHARMONY_VULKAN_SMOKE
  if (strcmp(mode, "vulkan-smoke") == 0) return iharmony_vulkan_smoke();
#endif
  if (!hardware_mode(mode)) return start_child(dir, mode, resources);
  try {
    std::thread([directory = std::string(dir), requested = std::string(mode),
                 resource_dir = std::string(resources)] {
      const int result = ensure_gpu_host(directory, requested == "macos-desktop-trace")
          ? start_child(directory.c_str(), requested.c_str(), resource_dir.c_str()) : -ENODEV;
      if (result)
        OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "GPU guest launch failed: %{public}d", result);
    }).detach();
  } catch (...) {
    return -EAGAIN;
  }
  return 0;
}

napi_value start(napi_env env, napi_callback_info info) {
  size_t argc = 3;
  napi_value args[3];
  char dir[1024], mode[32], resources[1024]{};
  size_t length = 0;
  int status = -EINVAL;
  if (napi_get_cb_info(env, info, &argc, args, nullptr, nullptr) == napi_ok && argc >= 2 &&
      napi_get_value_string_utf8(env, args[0], dir, sizeof dir, &length) == napi_ok &&
      length && length < sizeof dir - 1 && dir[0] == '/' && !strchr(dir, '\n') &&
      napi_get_value_string_utf8(env, args[1], mode, sizeof mode, &length) == napi_ok &&
      length && length < sizeof mode - 1 &&
      (argc == 2 || (napi_get_value_string_utf8(env, args[2], resources, sizeof resources, &length) == napi_ok &&
                     length < sizeof resources - 1 && !strchr(resources, '\n')))) {
    status = request_guest(dir, mode, resources);
  }
  napi_value result;
  napi_create_int32(env, status, &result);
  return result;
}

napi_value init(napi_env env, napi_value exports) {
  napi_property_descriptor methods[] = {
      {"start", nullptr, start, nullptr, nullptr, nullptr, napi_default, nullptr},
  };
  napi_define_properties(env, exports, 1, methods);
  return exports;
}

napi_module module = {1, 0, nullptr, init, "iharmony", nullptr, {}};
}  // namespace

extern "C" __attribute__((constructor)) void register_iharmony() {
  napi_module_register(&module);
}

extern "C" __attribute__((visibility("default"))) void IHarmonyChild(NativeChildProcess_Args args) {
  for (auto* fd = args.fdList.head; fd; fd = fd->next) {
    if (strcmp(fd->fdName, kLogFd) != 0) continue;
    if (dup2(fd->fd, STDOUT_FILENO) < 0 || dup2(fd->fd, STDERR_FILENO) < 0) _exit(125);
    if (fd->fd > STDERR_FILENO) close(fd->fd);
    break;
  }
  setvbuf(stdout, nullptr, _IONBF, 0);
  std::string params = args.entryParams ? args.entryParams : "";
  const auto split = params.find('\n');
  if (split == std::string::npos) _exit(2);
  const std::string mode = params.substr(0, split);
  const auto resource_separator = params.find('\n', split + 1);
  const std::string dir = params.substr(split + 1, resource_separator == std::string::npos
      ? std::string::npos : resource_separator - split - 1);
  const std::string resources = resource_separator == std::string::npos
      ? std::string() : params.substr(resource_separator + 1);
  printf("ncp entry mode=%s uid=%d page=%ld\n", mode.c_str(), getuid(), sysconf(_SC_PAGESIZE));
  if (mode == "stage") {
    // Move the old staged /etc directory out of the way of the firmware's link marker.
    const auto name = dir + "/ios-root/etc";
    struct stat info;
    if (lstat(name.c_str(), &info) != 0) _exit(errno == ENOENT ? 0 : 1);
    if (!S_ISDIR(info.st_mode)) _exit(0);
    const auto backup = dir + "/ios-partial-etc";
    const int moved = rename(name.c_str(), backup.c_str());
    printf("preserve partial /etc result=%d errno=%d\n", moved, moved == 0 ? 0 : errno);
    _exit(moved != 0);
  }
  if (mode == "links") {
    const std::string link = dir + "/iharmony-native-link-probe";
    errno = 0;
    const int result = symlink("ios-root", link.c_str());
    printf("native sandbox symlink result=%d errno=%d\n", result, errno);
    if (!result) unlink(link.c_str());
    const std::string file = dir + "/ios-root/sbin/fsck";
    errno = 0;
    const int chmod_result = chmod(file.c_str(), 0700);
    printf("native sandbox chmod result=%d errno=%d\n", chmod_result, errno);
    errno = 0;
    const int access_result = access(file.c_str(), X_OK);
    printf("native sandbox X_OK result=%d errno=%d\n", access_result, errno);
    const auto marker = dir + "/iharmony-link-marker-probe";
    const int fd = open(marker.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) _exit(1);
    const char target[] = "ios-root";
    errno = 0;
    const int set = fsetxattr(fd, idroid::path::kLinkAttribute, target, sizeof target - 1, 0);
    printf("virtual link metadata result=%d errno=%d\n", set, errno);
    struct stat info;
    char actual[sizeof target] = {};
    const bool verified = idroid::path::lstat(marker.c_str(), &info) == 0 && S_ISLNK(info.st_mode) &&
        idroid::path::readlink(marker.c_str(), actual, sizeof actual) == sizeof target - 1 &&
        strcmp(actual, target) == 0;
    printf("virtual link lstat/readlink verified=%d\n", verified);
    close(fd);
    unlink(marker.c_str());
    _exit(set != 0 || !verified || chmod_result != 0 || access_result != 0);
  }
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
  const bool trace_macos = mode == "macos-launchd-trace";
  const bool display_probe = mode == "macos-display-probe";
  const bool full_volumes = mode == "macos-full-volumes";
  const bool ui_test = mode == "macos-native-ui-test";
  const bool native_desktop = ui_test || mode == "macos-native-test-desktop";
  const bool test_desktop = mode == "macos-test-desktop" || native_desktop;
  const bool native_metal = mode == "macos-native-metal";
  const bool native_abi = mode == "macos-native-abi" || native_metal;
  const bool abi_probe = mode == "macos-full-abi" || native_abi;
  const bool full_root = test_desktop || full_volumes || abi_probe || mode == "macos-full-cli" || mode == "macos-full-desktop" ||
                         mode == "macos-full-desktop-trace";
  const bool full_trace = mode == "macos-full-desktop-trace";
  const bool desktop_trace = mode == "macos-desktop-trace" || full_trace;
  const bool desktop_macos = test_desktop || mode == "macos-desktop" || mode == "macos-full-desktop" ||
                             desktop_trace || display_probe;
  const bool boot_macos = trace_macos || desktop_macos || mode == "macos-launchd";
  const bool metal_macos = mode == "macos-metal" || native_metal;
  if (mode == "macos-cli" || full_root || boot_macos || metal_macos) {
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
    if (full_root && !select_full_data(root, dir + "/macos-test-profile", test_desktop)) {
      printf("macOS Data pair unavailable: %s\n", strerror(errno));
      _exit(125);
    }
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
    if (test_desktop) {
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
    if (ui_test) setenv("MINE_TEST_VIRTUAL_DISPLAY", "1", 1);
    if (full_root && desktop_macos) {
      const bool absent = access((dir + "/macos-no-wireless-hardware").c_str(), F_OK) == 0;
      if (!absent && errno != ENOENT) _exit(125);
      if (!select_radio_profile(root, scratch, absent)) {
        printf("macOS radio profile selection failed: %s\n", strerror(errno));
        _exit(125);
      }
    }
    const char* program = abi_probe ? "/Library/mine-desktop-abi" :
                          boot_macos ? "/sbin/launchd" :
                          metal_macos ? "/usr/local/bin/metalclear" :
                          full_volumes ? "/bin/df" : "/usr/bin/sw_vers";
    const char* command[32] = {"ikernel", "--root", root.c_str(), "--scratch", scratch.c_str(),
                             "--macos", "--panel-port", desktop_macos ? "27042" : "0", "--log",
                             trace_macos ? "load,missing,trap,caller,enter,path" :
                             metal_macos ? "load,missing,path,trap,enter" :
                             (display_probe || desktop_trace) ? "load,missing,trap,enter,caller,frames,path,vm" :
                             desktop_macos ? "load,missing,frames" : boot_macos ? "load,missing,path" : "load,missing",
                             "--only", trace_macos ? "WindowServer,loginwindow,opendirectoryd,runningboardd" :
                             display_probe ? "WindowServer,loginwindow,dirhelper,cfprefsd,clocksyncd" :
                             full_trace ? "WindowServer,coreservicesd,dirhelper,loginwindow,Language Chooser,Setup Assistant,SetupAssistantSpringboard,"
                                          "mbsystemadministration,MiniLauncher,writeconfig,logind,xpcroleaccountd" :
                             desktop_trace ? "launchd,WindowServer,loginwindow,Language Chooser,coreservicesd,Setup Assistant,"
                                             "SetupAssistantSpringboard,MiniLauncher,"
                                             "mbsystemadministration,diskimagescontroller,opendirectoryd,"
                                             "bootinstalld,CoreServicesUIAgent,runningboardd,dirhelper" : native_metal ? "mine-desktop-abi" : metal_macos ? "metalclear" : "",
                             "--share-cache-text", (native_abi || native_desktop) ? "--native-pauth" : "--rewritten-pauth", "--breakpoint-svc",
                             "--host-tls"};
    int argc = 16;
    const std::string cache = dir + "/macos-pac";
    if (native_abi || native_desktop) {
      // Keep the installed cache and prepared system available for comparison.
      command[argc++] = "--macos-native-cache";
      command[argc++] = cache.c_str();
      if (native_desktop) command[argc++] = "--macos-native-images";
    }
    if (abi_probe || full_trace) command[argc++] = "--macos-path-sockets";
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
    command[argc++] = program;
    if (full_volumes) {
      command[argc++] = "/System/Cryptexes/OS";
      command[argc++] = "/System/Volumes/Preboot/Cryptexes/OS";
      command[argc++] = "/System/Cryptexes/App";
      command[argc++] = "/System/Volumes/Preboot/Cryptexes/App";
    }
    _exit(ikernel_main(argc, const_cast<char**>(command)));
  }

  const char* program = nullptr;
  if (mode == "hello") program = "/usr/local/bin/hello";
  if (mode == "foundation") program = "/usr/local/bin/foundation";
  if (mode == "semshare") program = "/usr/local/bin/semshare";
  if (mode == "sendonce") program = "/usr/local/bin/sendonce";
  if (mode == "df") program = "/bin/df";
  if (mode == "vm_stat") program = "/usr/bin/vm_stat";
  const bool hardware = hardware_mode(mode);
  const bool boot = mode == "launchd" || mode == "launchd-shared" || mode == "launchd-gpu";
  if (boot) program = "/sbin/launchd";
  if (mode == "metaldev") program = "/usr/local/bin/metaldev";
  if (mode == "metalclear") program = "/usr/local/bin/metalclear";
  if (mode == "newfs") program = "/sbin/newfs_apfs";
  if (!program) _exit(2);
  const std::string root = dir + "/ios-root";
  if (boot) {
    if (!restore_firmware_metadata(root)) _exit(125);
    for (const char* tool : {"/sbin/fsck", "/sbin/mount",
                             "/System/Library/Filesystems/apfs.fs/fsck_apfs",
                             "/System/Library/Filesystems/apfs.fs/mount_apfs",
                             "/System/Library/Filesystems/apfs.fs/apfs_boot_util",
                             "/usr/libexec/init_data_protection", "/usr/libexec/mobile_obliterator",
                             "/usr/libexec/MSUEarlyBootTask", "/usr/libexec/MobileAssetEarlyBootTask",
                             "/usr/libexec/cc_fips_test"}) {
      const std::string name = root + tool;
      if (idroid::path::virtual_link(name.c_str())) continue;
      if (chmod(name.c_str(), 0700) != 0)
        printf("restore guest mode %s: %s\n", tool, strerror(errno));
    }
    for (const char* tool : {"/sbin/fsck_apfs", "/sbin/mount_apfs"}) {
      const std::string name = root + tool;
      if (!idroid::path::virtual_link(name.c_str())) chmod(name.c_str(), 0700);
    }
  }
  const char* command[32] = {"ikernel", "--root", root.c_str(), "--panel-port",
                             boot ? "27042" : "0",
                             "--log", boot ? "load,missing,frames" : "load,missing",
                             "--rewritten-pauth", "--breakpoint-svc", "--host-tls"};
  int argc = 10;
  if (mode == "launchd-shared" || mode == "launchd-gpu") command[argc++] = "--share-cache-text";
  const auto socket_path = dir + "/idroid-gpu.sock";
  if (hardware) {
    command[argc++] = "--gpu";
    command[argc++] = socket_path.c_str();
    if (boot) {
      command[argc++] = "--guest-env";
      command[argc++] = "CA_DISABLE_PRECOMPILED_PIPELINES=1";
      command[argc++] = "--guest-env";
      command[argc++] = "CA_DISABLE_COMPRESSED_CG_IMAGES=1";
    }
  }
  if (mode == "df" || mode == "vm_stat") {
    command[argc++] = "-e";
    command[argc++] = "DYLD_PRINT_LIBRARIES=1";
  }
  command[argc++] = program;
  if (mode == "newfs") {
    const std::string disks = dir + "/disks";
    if (mkdir(disks.c_str(), 0700) != 0 && errno != EEXIST) {
      printf("cannot create guest disks: %s\n", strerror(errno));
      _exit(125);
    }
    const std::string image = disks + "/disk0s1";
    const int fd = open(image.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
      printf("cannot create new guest disk: %s\n", strerror(errno));
      _exit(125);
    }
    if (ftruncate(fd, 128ll << 30) != 0) {
      printf("cannot size sparse guest disk: %s\n", strerror(errno));
      close(fd);
      unlink(image.c_str());
      _exit(125);
    }
    close(fd);
    command[argc++] = "-C";
    command[argc++] = "-v";
    command[argc++] = "System";
    command[argc++] = "/dev/disk0s1";
  }
  _exit(ikernel_main(argc, const_cast<char**>(command)));
}
