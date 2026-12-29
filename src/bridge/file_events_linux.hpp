// SPDX-License-Identifier: MIT
#pragma once

#include "../../sdk/include/mine/fsevents_abi.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <deque>
#include <filesystem>
#include <string>
#include <string_view>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unordered_map>
#include <utility>
#include <vector>
#include <unistd.h>

namespace mine::linux_file_events {
namespace fs = std::filesystem;
constexpr uint32_t fileEvents = 0x10, watchRoot = 0x04;
constexpr uint32_t mustScan = 0x01, kernelDropped = 0x04, rootChanged = 0x20, unmount = 0x80;
constexpr uint32_t created = 0x100, removed = 0x200, metadata = 0x400, renamed = 0x800,
    modified = 0x1000, isFile = 0x10000, isDirectory = 0x20000, isSymlink = 0x40000;
constexpr uint32_t fsMask = IN_MODIFY | IN_ATTRIB | IN_CREATE | IN_DELETE | IN_MOVED_FROM |
    IN_MOVED_TO | IN_MOVE_SELF | IN_DELETE_SELF | IN_UNMOUNT;
inline std::atomic<uint64_t> currentEvent = 0;

inline uint64_t eventID(int advance) {
    if (!advance) return currentEvent.load(std::memory_order_relaxed);
    auto now = std::chrono::system_clock::now().time_since_epoch();
    auto ticks = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(now).count());
    uint64_t previous = currentEvent.load(std::memory_order_relaxed);
    uint64_t next;
    do { next = std::max(previous + 1, ticks); }
    while (!currentEvent.compare_exchange_weak(previous, next, std::memory_order_relaxed));
    return next;
}

inline bool atOrBelow(std::string_view path, std::string_view root) {
    return root == "/" || path == root ||
           (path.size() > root.size() && path.starts_with(root) && path[root.size()] == '/');
}

inline std::string append(std::string_view parent, std::string_view name) {
    auto path = std::string(parent);
    if (path.empty() || path.back() != '/') path += '/';
    path += name;
    return path;
}
struct EventPath {
    fs::path host;
    std::string guest;
};
struct FileEvents {
    int fd = -1;
    uint32_t options;
    std::vector<EventPath> roots;
    std::unordered_map<int, std::vector<EventPath>> watched;
    alignas(inotify_event) std::array<unsigned char, 8192> buffer{};
    size_t offset = 0, available = 0, nextRoot = 0;
    uint32_t rescan = 0;
    std::vector<std::pair<std::string, uint32_t>> pending;
    size_t nextPending = 0;
    size_t maxWatches = 0;
    bool watchTruncated = false;

    explicit FileEvents(uint32_t flags) : options(flags) {}
    ~FileEvents() { if (fd >= 0) close(fd); }

    bool addWatch(const fs::path &host, const std::string &guest) {
        if (fd < 0) return false;
        if (maxWatches && watched.size() >= maxWatches) {
            watchTruncated = true;
            return false;
        }
        int watch = inotify_add_watch(fd, host.c_str(), fsMask | IN_DONT_FOLLOW);
        if (watch < 0) {
            if (errno == ENOSPC || errno == ENOMEM || errno == EMFILE) watchTruncated = true;
            return false;
        }
        auto &names = watched[watch];
        if (std::none_of(names.begin(), names.end(), [&](const auto &entry) { return entry.guest == guest; }))
            names.push_back({host, guest});
        return true;
    }

    bool addTree(const fs::path &host, const std::string &guest) {
        if (!addWatch(host, guest)) return false;
        std::error_code error;
        if (!fs::is_directory(fs::symlink_status(host, error))) return !error;
        for (fs::directory_iterator it(host, error); !error && it != fs::directory_iterator(); it.increment(error)) {
            auto status = it->symlink_status(error);
            if (!error && fs::is_directory(status) &&
                !addTree(it->path(), append(guest, it->path().filename().native())))
                return false;
        }
        return !error;
    }

    // Breadth-first watch attachment with an optional cap. Transient child errors
    // (vanishing temp dirs or unreadable entries) are skipped instead of failing
    // the root, and hitting maxWatches or ENOSPC truncates cleanly.
    bool addTreeBounded(const fs::path &host, const std::string &guest, size_t limit) {
        maxWatches = limit;
        if (!addWatch(host, guest)) return false;
        std::error_code error;
        if (!fs::is_directory(fs::symlink_status(host, error))) return !error;
        std::deque<EventPath> queue;
        queue.push_back({host, guest});
        while (!queue.empty()) {
            EventPath cur = std::move(queue.front());
            queue.pop_front();
            if (maxWatches && watched.size() >= maxWatches) {
                watchTruncated = true;
                break;
            }
            error.clear();
            fs::directory_iterator it(cur.host, error);
            if (error) continue;
            for (; it != fs::directory_iterator(); ) {
                std::error_code stErr;
                auto status = it->symlink_status(stErr);
                if (!stErr && fs::is_directory(status)) {
                    const fs::path childHost = it->path();
                    const std::string childGuest = append(cur.guest, childHost.filename().native());
                    if (addWatch(childHost, childGuest)) {
                        queue.push_back({childHost, childGuest});
                    } else if (watchTruncated) {
                        return true;
                    }
                }
                error.clear();
                it.increment(error);
                if (error) break;
            }
        }
        return true;
    }

    bool isRoot(std::string_view guest) const {
        return std::any_of(roots.begin(), roots.end(), [&](const auto &root) { return root.guest == guest; });
    }

    void removeSubtree(std::string_view subtree) {
        for (auto it = watched.begin(); it != watched.end();) {
            auto &paths = it->second;
            std::erase_if(paths, [&](const auto &entry) { return atOrBelow(entry.guest, subtree); });
            if (paths.empty()) {
                inotify_rm_watch(fd, it->first);
                it = watched.erase(it);
            } else ++it;
        }
    }

    void enqueue(const EventPath &entry, const inotify_event &change) {
        uint32_t mask = change.mask, flags = 0;
        bool child = change.len && change.name[0], directory = mask & IN_ISDIR;
        std::string name = child ? append(entry.guest, change.name) : entry.guest;
        if (child && directory && (mask & (IN_MOVED_FROM | IN_DELETE))) removeSubtree(name);
        if (child && directory && (mask & (IN_MOVED_TO | IN_CREATE))) {
            if (maxWatches) addTreeBounded(entry.host / change.name, name, maxWatches);
            else addTree(entry.host / change.name, name);
            flags |= mustScan;
        }
        if (!child && (mask & (IN_MOVE_SELF | IN_DELETE_SELF | IN_UNMOUNT))) {
            bool root = isRoot(entry.guest);
            if (root || (mask & (IN_DELETE_SELF | IN_UNMOUNT))) removeSubtree(entry.guest);
            if (root && (options & watchRoot)) flags |= rootChanged;
            flags |= mustScan;
        }
        if (mask & IN_UNMOUNT) flags |= unmount;
        if (options & fileEvents) {
            auto host = child ? entry.host / change.name : entry.host;
            struct stat status{};
            if (!::lstat(host.c_str(), &status)) {
                if (S_ISLNK(status.st_mode)) flags |= isSymlink;
                else if (S_ISDIR(status.st_mode)) directory = true;
                else if (S_ISREG(status.st_mode)) flags |= isFile;
            }
            if (directory) flags |= isDirectory;
            if (mask & IN_CREATE) flags |= created;
            if (mask & (IN_DELETE | IN_DELETE_SELF)) flags |= removed;
            if (mask & IN_ATTRIB) flags |= metadata;
            if (mask & (IN_MOVED_FROM | IN_MOVED_TO | IN_MOVE_SELF)) flags |= renamed;
            if (mask & IN_MODIFY) flags |= modified;
        } else {
            // In directory mode notify the parent and ask clients to rescan
            // when a subtree could have changed before watches were attached.
            name = entry.guest;
            if (directory && (mask & (IN_MOVED_FROM | IN_DELETE))) flags |= mustScan;
        }
        pending.emplace_back(std::move(name), flags);
    }

    bool next(mine_fs_change &out) {
        for (;;) {
            if (rescan) {
                const auto &root = roots[nextRoot++].guest;
                std::memcpy(out.path, root.c_str(), root.size() + 1);
                out.id = eventID(1);
                out.flags = rescan;
                if (nextRoot == roots.size()) rescan = 0;
                return true;
            }
            if (nextPending < pending.size()) {
                auto &[name, flags] = pending[nextPending++];
                if (name.size() >= sizeof(out.path)) {
                    nextRoot = 0;
                    rescan = mustScan;
                    continue;
                }
                std::memcpy(out.path, name.c_str(), name.size() + 1);
                out.id = flags & rootChanged ? 0 : eventID(1);
                out.flags = flags;
                return true;
            }
            pending.clear();
            nextPending = 0;
            if (offset == available) {
                ssize_t length;
                do { length = read(fd, buffer.data(), buffer.size()); }
                while (length < 0 && errno == EINTR);
                if (length <= 0) return false;
                offset = 0;
                available = size_t(length);
            }
            const auto &change = *reinterpret_cast<const inotify_event *>(buffer.data() + offset);
            offset += sizeof(change) + change.len;
            if (change.mask & IN_Q_OVERFLOW) {
                for (const auto &root : roots) {
                    if (maxWatches) addTreeBounded(root.host, root.guest, maxWatches);
                    else addTree(root.host, root.guest);
                }
                nextRoot = 0;
                rescan = mustScan | kernelDropped;
                continue;
            }
            auto it = watched.find(change.wd);
            if (it == watched.end()) continue;
            if (change.mask & IN_IGNORED) {
                watched.erase(it);
                continue;
            }
            // A move can remove or add entries in the descriptor map.
            auto names = it->second;
            for (const auto &entry : names) enqueue(entry, change);
        }
    }
};

}  // namespace mine::linux_file_events
