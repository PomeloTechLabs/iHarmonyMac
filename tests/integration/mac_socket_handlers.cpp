// SPDX-License-Identifier: GPL-3.0-or-later
// Linux host integration: actual Darwin network dispatcher, path resolver,
// guest memory copies and Unix sockets. Only process identity and unrelated
// notification/VM hooks are supplied by the test.
#include <cassert>
#include <filesystem>
#include <sys/wait.h>
#include "guest_context.h"
#include "bsd_net.cpp"
#if defined(__x86_64__)
#undef mcontext_t
#undef ucontext_t
#endif

namespace idroid {
char g_exe_path[1024];
int create_host_thread(pthread_t* thread, const pthread_attr_t* attr, void* (*fn)(void*), void* arg) {
  return pthread_create(thread, attr, fn, arg);
}
namespace vm { uint64_t g_heap_start, g_heap_end; }
namespace loader { bool macos_profile() { return true; } }
namespace memobj { bool prepare_write(uint64_t, uint64_t) { return false; } }
namespace kevent {
void socket_opened(int) {}
void socket_listening(int) {}
void socket_connecting(int) {}
}
namespace proc {
int guest = 401;
bool confined = false;
int child = -1;
int parent = getpid();
Cred& cred() { static Cred current{501,501,501,20,20,20}; return current; }
int32_t self_pid() { return guest; }
bool sandboxed(int32_t) { return confined; }
bool container_of_pid(int32_t, char* out, size_t cap) {
  const char* home = "/Users/mine-test/Library/Containers/org.example/Data";
  if (!confined || cap <= strlen(home)) return false;
  strcpy(out, home);
  return true;
}
int32_t guest_pid_of(int32_t host) {
  return host == parent ? 401 : host == child ? 402 : -1;
}
}
}

int main() {
  using namespace idroid;
  using namespace idroid::gen;
  using namespace idroid::trap;
  namespace fs = std::filesystem;
  char tmp[] = "/tmp/ihmac-paths-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp);
  fs::create_directories(root/"private/var/tmp/mine-local-000001");
  fs::create_directory_symlink("private/var", root/"var");
  fs::create_directory_symlink("/var/run", root/"private/var/tmp/redirect");
  fs::create_directories(root/"private/var/run");
  path::set_root(tmp);
  LocalNames registry{};
  locals = &registry;

  auto base = reinterpret_cast<uint64_t>(mmap(reinterpret_cast<void*>(vm::kGuestLo),
      8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  assert(vm::range_in_guest(base, 8192));
  const uint64_t bad = base + 4096, value = base + 256, len = value + 16, name = base + 512;
  assert(!mprotect(gp<void>(bad), 4096, PROT_NONE));
  auto call = [](int op, std::initializer_list<uint64_t> args) {
    uint64_t a[8]{};
    std::copy(args.begin(), args.end(), a);
    Sys result{};
    assert(net_call(op, a, &result));
    return result;
  };
  auto address = [&](const std::string& text) -> uint64_t {
    assert(text.size() <= 104);
    auto p = gp<uint8_t>(base);
    p[0] = text.size() + 2;
    p[1] = 1;
    memcpy(p + 2, text.data(), text.size());
    return p[0];
  };
  auto option = [&](uint64_t fd, bool pid, uint32_t cap = 4) {
    *gp<uint32_t>(len) = cap;
    return call(B_getsockopt, {fd, pid ? 0u : 0xffffu, pid ? 2u : 0x1020u, value, len});
  };
  auto socket_fd = [&]() {
    auto fd = call(B_socket, {1, SOCK_STREAM, 0});
    assert(!fd.err);
    return fd.v0;
  };
  uint64_t server = socket_fd();
  assert(option(server, true).err == darwin::err(ENOTCONN));
  assert(call(B_bind, {server, bad, 8}).err == darwin::EFAULT_);
  assert(call(B_connect, {server, bad, 8}).err == darwin::EFAULT_);
  assert(call(B_bind, {server, base, address("")}).err == darwin::EINVAL_);
  for (auto path : {"/var/tmp/redirect/service", "/var/run/unknown", "/var/tmp/../run/service",
                    "/var/run/com.apple.launchd.FnbLlcxuFo/Listeners", "/Volumes/Host/tmp/ipc"})
    assert(call(B_bind, {server, base, address(path)}).err == darwin::EAFNOSUPPORT_);
  proc::confined = true;
  assert(!application_listener("/Users/mine-test/Library/Containers/other/Data/ipc", true));
  assert(application_listener("/Users/mine-test/Library/Containers/org.example/Data/ipc", true));
  assert(!application_listener("/tmp/ipc", false));
  proc::confined = false;

  const std::string target = "/var/tmp/mine-local-000001/" + std::string(76, 'x');
  assert(target.size() == 103);
  const auto length = address(target);
  assert(!call(B_bind, {server, base, length}).err);
  assert(!call(B_listen, {server, 4}).err);
  *gp<uint32_t>(len) = 106;
  assert(!call(B_getsockname, {server, name, len}).err);
  assert(*gp<uint32_t>(len) == length && !memcmp(gp<void>(base), gp<void>(name), length));
  assert(call(B_getsockname, {server, name, bad}).err == darwin::EFAULT_);
  assert(call(B_getsockname, {server, bad, len}).err == darwin::EFAULT_);
  *gp<uint32_t>(len) = 3;
  memset(gp<void>(name), 0xab, 106);
  assert(!call(B_getsockname, {server, name, len}).err);
  assert(*gp<uint32_t>(len) == length && !memcmp(gp<void>(base), gp<void>(name), 3));
  assert(*gp<uint8_t>(name + 3) == 0xab);
  uint64_t other = socket_fd();
  assert(call(B_bind, {other, base, length}).err == darwin::err(EADDRINUSE));
  close(other);
  proc::child = fork();
  assert(proc::child >= 0);
  if (!proc::child) {
    close(server);
    proc::guest = 402;
    uint64_t client = socket_fd();
    assert(!call(B_connect, {client, base, length}).err);
    *gp<uint32_t>(len) = 106;
    assert(!call(B_getpeername, {client, name, len}).err);
    assert(*gp<uint32_t>(len) == length && !memcmp(gp<void>(base), gp<void>(name), length));
    assert(!option(client, true).err && *gp<int>(value) == 401);
    memcpy(gp<void>(name), "hello", 5);
    assert(call(B_sendto, {client, name, 5}).v0 == 5);
    close(client);
    _exit(0);
  }
  auto accepted = call(B_accept, {server});
  assert(!accepted.err);
  uint64_t conn = accepted.v0;
  int status;
  assert(waitpid(proc::child, &status, 0) == proc::child && !status);
  assert(!option(conn, true).err && *gp<int>(value) == 402);
  proc::child = -1;
  assert(option(conn, true).err == darwin::ESRCH_);
  assert(option(conn, true, 1).err == darwin::EINVAL_);
  assert(option(conn, false, 2).err == darwin::EINVAL_);
  assert(call(B_getsockopt, {conn, 0, 2, value, bad}).err == darwin::EFAULT_);
  *gp<uint32_t>(len) = 4;
  assert(call(B_getsockopt, {conn, 0xffff, 0x1020, bad, len}).err == darwin::EFAULT_);
  assert(!option(conn, false).err && *gp<int>(value) == 5);
  assert(call(B_recvfrom, {conn, name, 2}).v0 == 2);
  assert(!option(conn, false).err && *gp<int>(value) == 3);
  assert(call(B_recvfrom, {conn, name+2, 3}).v0 == 3);
  assert(!option(conn, false).err && *gp<int>(value) == 0 && !memcmp(gp<void>(name), "hello", 5));
  close(conn);
  close(server);

  const std::string ssh = "/var/run/com.apple.launchd.FnbLlcxuFo";
  const auto dir = root / ssh.substr(1);
  fs::create_directories(dir);
  darwin::set_owner(dir.c_str(), -1, 501, 20);
  proc::guest = 1;
  server = socket_fd();
  auto size = address(ssh + "/Listeners");
  assert(!call(B_bind, {server, base, size}).err && !call(B_listen, {server, 1}).err);
  proc::guest = 401;
  other = socket_fd();
  assert(!chmod(dir.c_str(), 0755));
  assert(call(B_connect, {other, base, size}).err == darwin::EACCES_);
  assert(!chmod(dir.c_str(), 0700));
  assert(!call(B_connect, {other, base, size}).err);
  close(other);
  close(server);

  locals = nullptr;
  auto fds = []() { return std::distance(fs::directory_iterator("/proc/self/fd"), fs::directory_iterator{}); };
  const auto before = fds();
  for (int prot : {PROT_NONE, PROT_READ}) {
    assert(!mprotect(gp<void>(bad), 4096, prot));
    assert(call(B_socketpair, {1, SOCK_STREAM, 0, bad}).err == darwin::EFAULT_ && fds() == before);
  }
  assert(!call(B_socketpair, {1, SOCK_STREAM, 0, name}).err);
  auto pair = gp<int>(name);
  assert(!option(pair[0], true).err && *gp<int>(value) == 401);
  assert(!call(B_getsockopt, {uint64_t(pair[0]), 0xffff, 0x1008, value, len}).err && *gp<int>(value) == SOCK_STREAM);
  assert(!call(B_getsockopt, {uint64_t(pair[0]), 0xffff, 0x1001, value, len}).err && *gp<int>(value) > 0);
  assert(write(pair[1], "hello", 5) == 5);
  assert(!option(pair[0], false).err && *gp<int>(value) == 5);
  close(pair[0]);
  close(pair[1]);
  assert(!munmap(gp<void>(base), 8192));
  fs::remove_all(root);
  puts("Darwin Unix socket integration passed");
}
