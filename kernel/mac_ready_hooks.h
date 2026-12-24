// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <cstdint>

namespace idroid::ipc {

// One watcher thread per task. Only the head cookie crosses process
// boundaries. All link operations, including capture, run under the IPC
// lock in the watching task. No pointers into process memory in Port.
struct ReadyHooks {
  static constexpr uint32_t capacity = 16384; // kevent kMaxKnotes
  struct Link {
    uint64_t next;
    uint32_t generation, port;
  } links[capacity]{};

  Link* lookup(uint64_t token) {
    const auto i = uint32_t(token);
    if (i >= capacity || !(token >> 32)) return nullptr;
    auto& l = links[i];
    return l.generation == (token >> 32) ? &l : nullptr;
  }

  template<class Port>
  bool attach(Port* ports, uint32_t id, int task, uint64_t token) {
    const auto i = uint32_t(token);
    if (i >= capacity || !(token >> 32)) return false;
    // Reusing an index after exec must not splice an old generation
    // into a new chain. Forked children cannot unlink a parent's port.
    if (links[i].generation) {
      if (lookup(token)) return false;
      detach(ports, task, (uint64_t(links[i].generation) << 32) | i);
    }
    auto& p = ports[id];
    auto* head = p.hook_task == task ? lookup(p.hook_cookie) : nullptr;
    const bool watching = head && head->port == id;
    if (!watching) p.hook_posted = false;
    links[i] = {watching ? p.hook_cookie : 0, uint32_t(token >> 32), id};
    p.hook_task = task;
    p.hook_cookie = token;
    return true;
  }

  template<class Port>
  void detach(Port* ports, int task, uint64_t token) {
    auto* node = lookup(token);
    if (!node) return;
    // A name can be dead or rebound by now. Use the original port slot
    // and require membership in its current chain before changing it.
    auto& p = ports[node->port];
    if (p.hook_task == task) {
      auto* link = &p.hook_cookie;
      while (auto* current = lookup(*link)) {
        if (current->port != node->port) break;
        if (*link == token) {
          *link = node->next;
          if (!p.hook_cookie) {
            p.hook_task = -1;
            p.hook_posted = false;
          }
          break;
        }
        link = &current->next;
      }
    }
    *node = {};
  }

  // Snapshot complete generation-tagged cookies. Only the watcher reads
  // this buffer after unlocking. A ring drain visits each port once.
  struct Batch {
    uint64_t cookies[capacity];
    uint32_t count;
  };
  void capture(uint32_t id, uint64_t token, Batch& batch) {
    while (auto* item = lookup(token)) {
      if (item->port != id || batch.count == capacity) break;
      batch.cookies[batch.count++] = token;
      token = item->next;
    }
  }
};

} // namespace idroid::ipc
