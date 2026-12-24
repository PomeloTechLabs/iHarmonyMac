// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Included by ohos_entry.cpp inside its implementation namespace.
int restore_channel = -1;  // Protected by g_import.mutex.
constexpr char kRestoreSource[] = "restore-image";
constexpr char kRestoreStatus[] = "restore-status";

// The setup secret goes through the private socket once, before progress
// and cancellation. Never include it in Want, child parameters or logs.
struct DesktopSetup {
  unsigned char length{}, automatic{};
  char password[65]{};
  ~DesktopSetup() {
    volatile char* p = password;
    for (size_t i = 0; i < sizeof password; ++i) p[i] = 0;
  }
};

void report_restore_result(bool success, std::string error, bool app) {
  std::lock_guard lock(g_import.mutex);
  diagnostics.record(app ? "application finished ok=%d cancelled=%d" : "import finished ok=%d cancelled=%d",
                     int(success), int(g_import.cancel_requested.load()));
  restore_channel = -1;
  g_import.active = false;
  g_import.done = success;
  g_import.failed = !success;
  g_import.stage = app ? (success ? "应用已安装，启动 macOS 后请在访达的应用程序中打开" : "应用安装未完成") :
                         (success ? "系统已准备，可以启动 macOS" : "镜像准备失败");
  g_import.error = std::move(error);
}

void read_restore_progress(int channel, std::string dir, bool app) {
  // Keep a separate writer descriptor for the Cancel button and never let
  // fdopen close it until it has been removed from the tracker.
  const int reader = dup(channel);
  FILE* stream = reader >= 0 ? fdopen(reader, "r") : nullptr;
  if (!stream && reader >= 0) close(reader);
  bool success = false;
  const char* previous = nullptr;
  std::string failure = app ? "安装进程已结束，请重试" : "镜像准备进程已结束，请重试";
  char line[1024];
  while (stream && fgets(line, sizeof line, stream)) {
    std::string_view event(line);
    if (event.ends_with('\n')) event.remove_suffix(1);
    if (event == "done") {
      success = true;
    } else if (event.starts_with("error ")) {
      failure = event.substr(6);
    } else {
      char phase[32];
      unsigned long long done = 0, total = 0;
      if (sscanf(line, "%31s %llu %llu", phase, &done, &total) != 3) continue;
      std::string_view code(phase);
      const char* label = nullptr;
      if (code == "verify") label = "正在校验 IPSW";
      if (code == "appverify") label = "正在校验应用安装包";
      if (code == "appcopy") label = "正在复制完整应用";
      if (code == "appcommit") label = "正在保存应用";
      if (code == "system") label = "正在准备系统卷";
      if (code == "data") label = "正在创建用户数据卷";
      if (code == "cryptex") label = "正在准备系统框架";
      if (code == "apps") label = "正在准备 Safari 和应用卷";
      if (code == "desktop") label = "正在创建本地桌面账户";
      if (code == "cache") label = "正在校验动态链接缓存";
      if (code == "index") label = "正在建立启动文件索引";
      if (code == "commit") label = "正在保存启动配置";
      if (!label) continue;
      if (label != previous) {
        diagnostics.record(app ? "application phase=%s" : "import phase=%s", phase);
        previous = label;
      }
      std::lock_guard lock(g_import.mutex);
      if (!g_import.cancel_requested.load()) g_import.stage = label;
      g_import.bytes_copied = done;
      g_import.bytes_total = total;
    }
  }
  if (stream) fclose(stream);
  // Arm only a newly committed import, outside the guest filesystem.
  // Keep it until Finder starts. A cancelled boot or a host crash before
  // login must not exhaust the next attempt's bounded recovery.
  if (success && !app) {
    int marker = open((dir + "/.first-desktop-login").c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (marker >= 0) close(marker);
  }
  report_restore_result(success, success ? std::string() : std::move(failure), app);
  close(channel);
}

int open_restore_process(const std::string& dir, const std::string& resources,
                         int source, const std::string& name, const DesktopSetup* setup) {
  const bool app = !setup;
  if (resources.empty() || resources.front() != '/' ||
      dir.find('\n') != std::string::npos || resources.find('\n') != std::string::npos) return -EINVAL;
  std::scoped_lock lock(g_session.mutex, g_import.mutex);
  if (g_import.active || g_session.running) return -EBUSY;
  struct stat target{};
  if (lstat((dir + "/macos-full-import").c_str(), &target) == 0) {
    if (!app) return -EEXIST;
    if (!S_ISDIR(target.st_mode)) return -ENOTDIR;
  } else if (app || errno != ENOENT) return -errno;
  int sockets[2];
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sockets) != 0) return -errno;
  if (setup && send(sockets[0], setup, sizeof *setup, MSG_NOSIGNAL) != sizeof *setup) {
    close(sockets[0]);
    close(sockets[1]);
    return -EIO;
  }
  std::string parameters = (app ? "install-application\n" : "restore-ipsw\n") + dir + "\n" + resources;
  NativeChildProcess_Fd status{const_cast<char*>(kRestoreStatus), sockets[1], nullptr};
  NativeChildProcess_Fd input{const_cast<char*>(kRestoreSource), source, &status};
  NativeChildProcess_Args args{parameters.data(), {&input}};
  NativeChildProcess_Options options{};
  options.isolationMode = NCP_ISOLATION_MODE_NORMAL;
  int32_t pid = -1;
  const auto result = OH_Ability_StartNativeChildProcess("libiharmony.so:IHarmonyChild", args, options, &pid);
  close(sockets[1]);
  if (result != 0 || pid <= 0) {
    close(sockets[0]);
    return result ? result : -ECHILD;
  }
  restore_channel = sockets[0];
  g_import.active = true;
  g_import.done = false;
  g_import.failed = false;
  g_import.cancel_requested.store(false);
  g_import.file_name = name;
  g_import.detected_kind = app ? "Mac 应用 DMG" : "Apple Silicon IPSW";
  g_import.stage = app ? "正在检查应用程序目录" : "正在检查镜像与存储空间";
  g_import.saved_path.clear();
  g_import.error.clear();
  g_import.bytes_copied = 0;
  g_import.bytes_total = 0;
  std::thread(read_restore_progress, sockets[0], dir, app).detach();
  return 0;
}

napi_value prepare_restore_fd(napi_env env, napi_callback_info info) {
  size_t count = 6, length = 0;
  napi_value args[6];
  DesktopSetup setup{};
  bool automatic = false;
  std::string dir, name, resources;
  int32_t fd = -1;
  int code = -EINVAL;
  if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) == napi_ok && count == 6 &&
      read_napi_string(env, args[0], &dir) && !dir.empty() && dir[0] == '/' &&
      napi_get_value_int32(env, args[1], &fd) == napi_ok && fd >= 0 &&
      read_napi_string(env, args[2], &name, 256) && read_napi_string(env, args[3], &resources) &&
      napi_get_value_string_utf8(env,args[4],nullptr,0,&length)==napi_ok && length>=6 && length<=64 &&
      napi_get_value_string_utf8(env,args[4],setup.password,sizeof setup.password,&length)==napi_ok &&
      napi_get_value_bool(env,args[5],&automatic)==napi_ok) {
    setup.length = length;
    setup.automatic = automatic;
    code = open_restore_process(dir, resources, fd, name, &setup);
  }
  napi_value value;
  napi_create_int32(env, code, &value);
  return value;
}

napi_value install_application_fd(napi_env env, napi_callback_info info) {
  size_t count = 3;
  napi_value args[3], value;
  int32_t fd = -1;
  int code = -EINVAL;
  std::string dir, resources;
  if (napi_get_cb_info(env, info, &count, args, nullptr, nullptr) == napi_ok && count == 3 &&
      read_napi_string(env, args[0], &dir) && !dir.empty() && dir[0] == '/' &&
      napi_get_value_int32(env, args[1], &fd) == napi_ok && fd >= 0 &&
      read_napi_string(env, args[2], &resources))
    code = open_restore_process(dir, resources, fd, "application.dmg", nullptr);
  napi_create_int32(env, code, &value);
  return value;
}

struct RestoreProgressChannel {
  int fd;
  std::atomic<bool> cancelled{false};
  std::mutex output;
};

int send_restore_progress(const char* phase, long long done, long long total, void* context) {
  auto& channel = *static_cast<RestoreProgressChannel*>(context);
  if (!channel.cancelled.load()) {
    char input;
    const auto n = recv(channel.fd, &input, 1, MSG_DONTWAIT);
    if (n >= 0) channel.cancelled.store(true);
  }
  if (strcmp(phase, "poll") != 0) {
    std::lock_guard report_lock(channel.output);
    char line[900];
    const bool status = !strcmp(phase, "done") || !strncmp(phase, "error ", 6);
    const auto count = status ? snprintf(line, sizeof line, "%.850s\n", phase) :
        snprintf(line, sizeof line, "%.31s %lld %lld\n", phase, done, total);
    size_t offset = 0;
    while (offset < static_cast<size_t>(count)) {
      const auto n = send(channel.fd, line + offset, count - offset, MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR) continue;
      if (n <= 0) break;
      offset += n;
    }
  }
  return channel.cancelled.load() ? 1 : 0;
}

[[noreturn]] void run_restore_child(NativeChildProcess_Args args, const std::string& dir,
                                    const std::string& resources, bool app) {
  RestoreProgressChannel channel{-1};
  int source = -1;
  for (auto* fd = args.fdList.head; fd; fd = fd->next) {
    if (!strcmp(fd->fdName, kRestoreSource)) source = fd->fd;
    if (!strcmp(fd->fdName, kRestoreStatus)) channel.fd = fd->fd;
  }
  if (source < 0 || channel.fd < 0) _exit(125);
  DesktopSetup setup{};
  if (!app && (recv(channel.fd,&setup,sizeof setup,MSG_WAITALL)!=sizeof setup || setup.length<6 ||
      setup.length>64 || setup.automatic>1)) _exit(125);
  using Prepare = int (*)(int, const char*, const char*, const void*, int, int, decltype(&send_restore_progress), void*);
  void* lib = dlopen("libmine_restore.so", RTLD_NOW | RTLD_LOCAL);
  if (!lib) {
    // A native child can have a narrower library search path than ArkUI.
    Dl_info image{};
    if (dladdr(reinterpret_cast<void*>(&run_restore_child), &image) &&
        image.dli_fname && image.dli_fname[0] == '/') {
      const auto sibling = std::filesystem::path(image.dli_fname).parent_path() / "libmine_restore.so";
      lib = dlopen(sibling.c_str(), RTLD_NOW | RTLD_LOCAL);
    }
  }
  if (app) {
    using Install = int (*)(int, const char*, decltype(&send_restore_progress), void*);
    const auto install = lib ? reinterpret_cast<Install>(dlsym(lib, "MineInstallApplicationDMG")) : nullptr;
    if (!install) {
      send_restore_progress("error 此版本缺少应用安装组件", 0, 0, &channel);
      _exit(125);
    }
    _exit(install(source, dir.c_str(), send_restore_progress, &channel));
  }
  const auto prepare = lib ? reinterpret_cast<Prepare>(dlsym(lib, "MinePrepareDesktopIPSW")) : nullptr;
  if (!prepare) {
    const char* error = dlerror();
    OH_LOG_Print(LOG_APP, LOG_ERROR, kDomain, kTag, "Desktop restore load: %{public}s",
                 error ? error : "no entry");
    send_restore_progress("error 此版本的镜像处理组件不可用", 0, 0, &channel);
    _exit(125);
  }
  _exit(prepare(source, dir.c_str(), resources.c_str(), setup.password, setup.length,
                setup.automatic, send_restore_progress, &channel));
}
