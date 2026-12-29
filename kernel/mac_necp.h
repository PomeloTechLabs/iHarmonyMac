// SPDX-License-Identifier: GPL-3.0-or-later
// NECP CLIENT_ACTION_CLAIM (iDroid bd5541f4, kernel/bsd_net.cpp). A timerfd
// and its PathClients mapping are local to one process and its descendants.
// Only delegated clients need a shared record visible to unrelated processes.
#pragma once
#include "mac_link.h"

namespace idroid::maclink {
inline uint64_t delegated_upid(const uint8_t* bytes, size_t size) {
  uint64_t upid = 0;
  for (size_t at = 0; at < size;) {
    if (size - at < 5) return 0;
    uint32_t length;
    memcpy(&length, bytes + at + 1, sizeof length);
    if (length > size - at - 5) return 0;
    if (bytes[at] == 210 && length >= sizeof upid)
      memcpy(&upid, bytes + at + 5, sizeof upid);
    at += 5 + length;
  }
  return upid;
}

// Serialized by LocalNames::monitor_lock. No host descriptors, process
// pointers or route data cross the process boundary. IDs come from ADD.
struct PathOffers {
  using Id = PathClients::Id;
  using Client = PathClients::Client;
  using Flow = PathClients::Flow;
  struct Offer {
    int32_t creator;
    uint64_t receiver;
    Client client;
    uint8_t parameters[PathClients::max_params];
  };
  static constexpr size_t limit = 32;
  Offer slots[limit];
  // Bounded independently of the number of descriptors and processes.
  Flow flows[PathClients::max_flows];
  size_t nflows = 0;
  std::atomic<uint32_t> revision{};
  std::atomic<unsigned> active{};

  Offer* find(Id id) {
    for (auto& slot : slots)
      if (slot.creator && slot.client.id == id) return &slot;
    return nullptr;
  }

  int publish(PathClients& from, int32_t creator, uint64_t receiver) {
    auto& client = from.clients[from.count - 1];
    for (auto& slot : slots) {
      if (slot.creator) continue;
      slot.receiver = receiver;
      slot.client = client;
      memcpy(slot.parameters, from.parameters[from.count - 1], client.size);
      slot.creator = creator;
      client.offered = true;
      ++from.offered;
      ++active;
      return 0;
    }
    return ENOMEM;
  }

  void forget(Offer& slot) {
    for (size_t i = 0; i < nflows;) {
      if (flows[i].owner == slot.client.id) flows[i] = flows[--nflows];
      else ++i;
    }
    memset(slot.parameters, 0, slot.client.size);
    slot.creator = 0;
    --active;
    ++revision;
  }

  void retire(int32_t creator, PathClients* last = nullptr) {
    for (auto& slot : slots) {
      if (!slot.creator || slot.creator != creator) continue;
      if (!last || last->find(slot.client.id)) forget(slot);
    }
  }

  // A remote transfer cannot touch the source process's timerfd. Retire
  // the old client before any subsequent action and on the link heartbeat.
  bool reap(PathClients& state) {
    bool changed = false;
    for (size_t i = 0; state.offered && i < state.count;) {
      const auto& c = state.clients[i];
      if (c.offered && !find(c.id)) {
        state.remove(c.id);
        changed = true;
      } else ++i;
    }
    return changed;
  }

  void drop_flow(Id id) {
    for (size_t i = 0; i < nflows; ++i)
      if (flows[i].id == id) { flows[i] = flows[--nflows]; break; }
  }

  // Validate the receiver, both capacities and the exact client ID before
  // mutating either side. A repeated CLAIM on the owning descriptor is a no-op.
  int claim(PathClients& to, PathClients* from, Id id, uint64_t self) {
    if (!self || id.empty() || (id.bytes[9] & 1)) return ENOENT;
    auto* o = find(id);
    const Client* client;
    const uint8_t* params;
    if (from) {
      client = from->find(id);
      if (!client || (client->offered && !o)) return ENOENT;
      params = from->parameters[client - from->clients];
      if (delegated_upid(params, client->size) != self) return ENOENT;
      if (from == &to) {
        if (client->offered) {
          forget(*o);
          from->find(id)->offered = false;
          --from->offered;
        }
        return 0;
      }
    } else {
      if (!o || o->receiver != self) return ENOENT;
      client = &o->client;
      params = o->parameters;
    }
    const Flow* list = from ? from->flow : flows;
    size_t n = from ? from->flows : nflows, matching = 0;
    for (size_t i = 0; i < n; ++i) matching += list[i].owner == id;
    if (to.count == to.max_clients || matching > to.max_flows - to.flows) return ENOMEM;
    memcpy(to.parameters[to.count], params, client->size);
    // As in iDroid, a detached offer starts unread in the receiving
    // process. A local move can retain the read bit only for the same
    // result. Neither DNS nor route data crosses the offer table.
    const bool read = from && client->read && from->matches(to.link, to.source, to.path);
    to.clients[to.count++] = {id, read, false, client->size};
    if (!read) ++to.unread;
    for (size_t i = 0; i < n; ++i)
      if (list[i].owner == id) to.flow[to.flows++] = list[i];
    if (o) forget(*o);
    if (from) from->remove(id);
    return 0;
  }
};
static_assert(sizeof(PathOffers) < 100 * 1024);
} // namespace idroid::maclink
