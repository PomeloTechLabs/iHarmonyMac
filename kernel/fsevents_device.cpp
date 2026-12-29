// SPDX-License-Identifier: GPL-3.0-or-later
#include "fsevents_device.h"
#include "commpage.h"

#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdio>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <vector>

#include "../src/bridge/file_events_linux.hpp"
#include "darwin.h"
#include "host_memory.h"
#include "log.h"
#include "path.h"
#include "proc.h"
#include "vm.h"

namespace idroid::fsevents {
namespace {
namespace fs_events = mine::linux_file_events;
namespace d = darwin;
using trap::Sys;

constexpr char kDevice[] = "mine-fsevents";
constexpr uint32_t kClone = 0x80187301, kDeviceFilter = 0x800c7364;
constexpr uint32_t kWantCompact = 0x20007365, kWantExtended = 0x20007366;
constexpr uint32_t kCurrentId = 0x40087367;
constexpr size_t kEventTypes = 16;

struct CloneArgs {
  uint64_t actions;
  int32_t count;
  int32_t depth;
  uint64_t output;
};
static_assert(sizeof(CloneArgs) == 24);

struct Stream {
  std::array<int8_t, kEventTypes> actions{};
  std::atomic<bool> compact{false};
};

std::mutex streams_lock;
std::unordered_map<ino_t, std::shared_ptr<Stream>> streams;

bool is_control(int fd) {
  char path[64], target[64] = {};
  snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
  const auto length = readlink(path, target, sizeof(target) - 1);
  return length > 0 && strcmp(target, "/memfd:mine-fsevents (deleted)") == 0;
}

bool copy_guest(void* local, uint64_t address, size_t size, bool write = false) {
  if (!vm::range_in_guest(address, size)) return false;
  auto* guest = reinterpret_cast<void*>(address);
  return (write ? copy_local(guest, local, size) : copy_local(local, guest, size)) ==
         static_cast<ssize_t>(size);
}

uint64_t event_time() {
  return commpage::absolute_time();
}

template <typename T>
void append(std::vector<uint8_t>& bytes, T value) {
  const auto* data = reinterpret_cast<const uint8_t*>(&value);
  bytes.insert(bytes.end(), data, data + sizeof(value));
}

void field(std::vector<uint8_t>& bytes, uint16_t tag, const void* data, uint16_t size) {
  append(bytes, tag);
  append(bytes, size);
  const auto* begin = static_cast<const uint8_t*>(data);
  bytes.insert(bytes.end(), begin, begin + size);
}

int event_type(uint32_t flags) {
  if (flags & fs_events::removed) return 1;
  if (flags & fs_events::created) return flags & fs_events::isDirectory ? 7 : 0;
  if (flags & fs_events::modified) return 4;
  if (flags & fs_events::metadata) return 2;
  return -1;
}

void run_stream(int writer, ino_t inode, std::shared_ptr<Stream> stream,
                std::unique_ptr<fs_events::FileEvents> events) {
  const bool have_inotify = events && events->fd >= 0 && !events->roots.empty();
  pollfd descriptors[] = {{writer, 0, 0}, {have_inotify ? events->fd : -1, POLLIN, 0}};
  const nfds_t nfds = have_inotify ? 2 : 1;
  std::vector<uint8_t> packet;
  packet.reserve(4096);
  bool dropped = false;
  for (;;) {
    const int ready = poll(descriptors, nfds, -1);
    if (ready < 0 && errno == EINTR) continue;
    if (ready <= 0 || (descriptors[0].revents & (POLLHUP | POLLERR))) break;
    if (!have_inotify) continue;
    mine_fs_change change{};
    while (events->next(change)) {
      const int type = event_type(change.flags);
      // An unpaired move needs a rescan because Darwin's rename record carries both paths.
      dropped |= (change.flags & (fs_events::kernelDropped | fs_events::renamed)) != 0;
      if (dropped) {
        append(packet, int32_t{999});  // FSE_EVENTS_DROPPED
        append(packet, int32_t{});
        append(packet, uint16_t{0xb33f});
      } else if (type >= 0 && stream->actions[type] == 1) {
        append(packet, static_cast<int32_t>(type));
        append(packet, int32_t{});  // inotify has no originating guest PID
        field(packet, 2, change.path, strlen(change.path) + 1);
        char physical[path::kMax] = {};
        struct stat status{};
        if (!path::resolve(change.path, false, physical) && ::lstat(physical, &status) == 0)
          d::apply_guest_mode(status, physical, -1, false);
        const int32_t device = trap::volume_dev(physical);
        const uint64_t ino = status.st_ino;
        const uint32_t mode = status.st_mode;
        const uint32_t uid = status.st_uid;
        const uint32_t gid = status.st_gid;
        if (stream->compact.load(std::memory_order_relaxed)) {
          std::vector<uint8_t> info;
          append(info, ino);
          append(info, device);
          append(info, mode);
          append(info, uid);
          append(info, gid);
          field(packet, 12, info.data(), info.size());
        } else {
          field(packet, 9, &device, sizeof(device));
          field(packet, 7, &ino, sizeof(ino));
          field(packet, 10, &mode, sizeof(mode));
          field(packet, 8, &uid, sizeof(uid));
          field(packet, 11, &gid, sizeof(gid));
        }
        const uint64_t now = event_time();
        field(packet, 5, &now, sizeof(now));
        append(packet, uint16_t{0xb33f});
      }
      if (packet.empty()) continue;
      const auto sent = send(writer, packet.data(), packet.size(), MSG_NOSIGNAL | MSG_DONTWAIT);
      dropped = sent < 0;
      packet.clear();
      if (sent < 0 && errno != EAGAIN && errno != EINTR) break;
    }
  }
  close(writer);
  std::lock_guard hold(streams_lock);
  streams.erase(inode);
}

Sys clone_stream(uint64_t argument) {
  CloneArgs request{};
  if (!copy_guest(&request, argument, sizeof(request))) return Sys::fail(d::EFAULT_);
  if (request.count <= 0 || static_cast<size_t>(request.count) > kEventTypes || request.depth <= 0)
    return Sys::fail(d::EINVAL_);

  auto stream = std::make_shared<Stream>();
  if (!copy_guest(stream->actions.data(), request.actions, request.count)) return Sys::fail(d::EFAULT_);
  auto events = std::make_unique<fs_events::FileEvents>(fs_events::fileEvents);
  events->fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
  if (events->fd < 0 && errno != EMFILE && errno != ENFILE && errno != ENOMEM)
    return Sys::fail(d::err(errno));
  // Bound watches per stream (BFS) so fseventsd cannot exhaust HarmonyOS's
  // per-UID fs.inotify.max_user_watches ceiling and starve coreservicesd,
  // and skip roots already covered by an earlier resolved tree (e.g.
  // /private/var inside /System/Volumes/Data).
  constexpr size_t kMaxWatchesPerStream = 1024;
  bool any_resolved = false;
  for (const char* guest : {"/System/Volumes/Data", "/private/var"}) {
    char physical[path::kMax];
    if (path::resolve(guest, true, physical)) continue;
    any_resolved = true;
    const std::string_view phys_view(physical);
    const bool covered = std::any_of(events->roots.begin(), events->roots.end(),
        [&](const auto& r) { return fs_events::atOrBelow(phys_view, r.host.native()); });
    if (covered) continue;
    if (events->fd >= 0 && events->addTreeBounded(physical, guest, kMaxWatchesPerStream))
      events->roots.push_back({physical, guest});
  }
  if (!any_resolved) return Sys::fail(d::ENXIO_);
  const size_t watch_count = events->watched.size();
  const bool truncated = events->fd < 0 || events->watchTruncated || events->roots.empty();

  int pair[2];
  if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0, pair) < 0)
    return Sys::fail(d::err(errno));
  struct stat stat{};
  if (fstat(pair[0], &stat) != 0 || !copy_guest(&pair[0], request.output, sizeof(pair[0]), true)) {
    close(pair[0]);
    close(pair[1]);
    return Sys::fail(d::EFAULT_);
  }
  {
    std::lock_guard hold(streams_lock);
    streams.emplace(stat.st_ino, stream);
  }
  std::thread(run_stream, pair[1], stat.st_ino, std::move(stream), std::move(events)).detach();
  ILOG(kLoad, "macOS /dev/fsevents stream opened (pid %d, fd %d, watches %zu, truncated %d)",
       proc::self_pid(), pair[0], watch_count, truncated ? 1 : 0);
  return Sys::ok();
}
}  // namespace

int open_device() {
  if (proc::cred().euid != 0) { errno = EACCES; return -1; }
  return static_cast<int>(syscall(SYS_memfd_create, kDevice, 1 /* MFD_CLOEXEC */));
}

bool ioctl(int fd, uint32_t command, uint64_t argument, Sys* result) {
  if (command == kClone) {
    if (!is_control(fd)) return false;
    *result = clone_stream(argument);
    return true;
  }
  if (command != kWantCompact && command != kWantExtended &&
      command != kCurrentId && command != kDeviceFilter) return false;
  struct stat stat{};
  if (fstat(fd, &stat) != 0) return false;
  std::lock_guard hold(streams_lock);
  auto it = streams.find(stat.st_ino);
  if (it == streams.end()) return false;
  if (command == kWantCompact) it->second->compact.store(true, std::memory_order_relaxed);
  *result = Sys::ok();
  if (command == kCurrentId) {
    uint64_t now = event_time();
    if (!copy_guest(&now, argument, sizeof(now), true)) *result = Sys::fail(d::EFAULT_);
  }
  return true;
}
}  // namespace idroid::fsevents
