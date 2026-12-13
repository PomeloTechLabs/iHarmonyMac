// SPDX-License-Identifier: GPL-3.0-or-later
#include "darwin.h"
#include "trap.h"
#include "../src/bridge/ifaddrs.hpp"

#include <cstring>
#include <memory>
#include <new>

namespace mine {
int darwin_errno(int error) { return idroid::darwin::err(error); }
}

namespace idroid::trap {
namespace {
namespace d = idroid::darwin;

constexpr uint8_t kRouteVersion = 5;
constexpr uint8_t kNewAddress = 0x0c;
constexpr uint8_t kInterfaceInfo = 0x0e;
constexpr uint8_t kAfLink = 18;
constexpr uint32_t kNetmask = 1 << 2;
constexpr uint32_t kInterfacePointer = 1 << 4;
constexpr uint32_t kInterfaceAddress = 1 << 5;
constexpr uint32_t kBroadcast = 1 << 7;
constexpr uint32_t kBroadcastOrPointToPointFlags = 0x12;
constexpr uint32_t kPointToPoint = 0x10;
constexpr uint32_t kBroadcastFlag = 0x02;
constexpr uint8_t kAfInet = 2;

// Darwin configd consumes both ifa_netmask and the RTAX_BRD slot of
// every IPv4 address, including lo0. Linux may leave ifa_dstaddr null.
// Preserve actual peer/broadcast addresses. For a local-only interface
// the address itself is the destination, as on a Darwin loopback.
void normalize_ipv4(mine_ifaddr_record& record) {
  if (record.addr_length != 16 || record.addr[1] != kAfInet) return;
  if (record.netmask_length != 16) {
    // Without a subnet prefix only the local host can be inferred.
    std::memset(record.netmask, 0, 16);
    record.netmask[0] = 16;
    record.netmask[1] = kAfInet;
    std::memset(record.netmask + 4, 0xff, 4);
    record.netmask_length = 16;
  }
  if (record.dst_length == 16 && record.dst[1] == kAfInet) return;
  std::memcpy(record.dst, record.addr, 16);
  record.dst_length = 16;
  if ((record.flags & kBroadcastFlag) && !(record.flags & kPointToPoint)) {
    for (int i = 4; i < 8; ++i)
      record.dst[i] |= static_cast<uint8_t>(~record.netmask[i]);
  }
}

struct InterfaceHeader {
  uint16_t length;
  uint8_t version, type;
  uint32_t addresses, flags;
  uint16_t index, padding;
  uint8_t data[96];  // Darwin if_data in NET_RT_IFLIST on ARM64.
};

struct AddressHeader {
  uint16_t length;
  uint8_t version, type;
  uint32_t addresses, flags;
  uint16_t index, padding;
  uint32_t metric;
};

static_assert(sizeof(InterfaceHeader) == 112);
static_assert(sizeof(AddressHeader) == 20);

struct Snapshot {
  uint64_t handle = 0;
  ~Snapshot() { if (handle) mine::guest_ifaddrs_release(handle); }
};

size_t sockaddr_size(size_t length) { return (length + 3) & ~size_t{3}; }

uint16_t index_of(const mine_ifaddr_record& record) {
  uint16_t index;
  std::memcpy(&index, record.addr + 2, sizeof(index));
  return index;
}

struct Output {
  uint8_t* bytes;
  size_t capacity;
  size_t size = 0;

  void append(const void* source, size_t length, size_t padded) {
    if (bytes && size <= capacity && padded <= capacity - size) {
      std::memcpy(bytes + size, source, length);
      if (padded > length) std::memset(bytes + size + length, 0, padded - length);
    }
    size += padded;
  }
};
}  // namespace

Sys route_iflist(int family, int index, const uint64_t* args) {
  if (args[4] || args[5]) return Sys::fail(d::EPERM_);
  if (!args[3]) return Sys::fail(d::EFAULT_);

  mine_ifaddrs_info info{};
  info.struct_size = sizeof(info);
  Snapshot snapshot;
  int error = mine::guest_ifaddrs_create(&snapshot.handle, &info);
  if (error) return Sys::fail(error);

  std::unique_ptr<mine_ifaddr_record[]> records(new (std::nothrow) mine_ifaddr_record[info.count]);
  std::unique_ptr<char[]> names(new (std::nothrow) char[info.name_bytes]);
  if (!records || !names) return Sys::fail(d::ENOMEM_);
  error = mine::guest_ifaddrs_copy(snapshot.handle, records.get(), info.count, names.get(), info.name_bytes);
  if (error) return Sys::fail(error);

  auto* length = reinterpret_cast<void*>(args[3]);
  size_t capacity;
  std::memcpy(&capacity, length, sizeof(capacity));
  Output output{reinterpret_cast<uint8_t*>(args[2]), capacity};
  for (size_t i = 0; i < info.count; ++i) {
    const auto& link = records[i];
    if (!link.addr_length || link.addr[1] != kAfLink) continue;
    const uint16_t link_index = index_of(link);
    if (index && index != link_index) continue;
    const auto link_size = sockaddr_size(link.addr_length);
    InterfaceHeader interface{};
    interface.length = sizeof(interface) + link_size;
    interface.version = kRouteVersion;
    interface.type = kInterfaceInfo;
    interface.addresses = kInterfacePointer;
    interface.flags = link.flags;
    interface.index = link_index;
    interface.data[0] = link.addr[4];
    interface.data[3] = link.addr[6];
    output.append(&interface, sizeof(interface), sizeof(interface));
    output.append(link.addr, link.addr_length, link_size);

    const char* name = names.get() + link.name_offset;
    for (size_t j = 0; j < info.count; ++j) {
      auto& record = records[j];
      if (!record.addr_length || record.addr[1] == kAfLink ||
          (family && record.addr[1] != family) ||
          std::strcmp(name, names.get() + record.name_offset) != 0) continue;
      normalize_ipv4(record);
      const auto netmask_size = sockaddr_size(record.netmask_length);
      const auto address_size = sockaddr_size(record.addr_length);
      const auto broadcast_size = (record.addr[1] == kAfInet || (record.flags & kBroadcastOrPointToPointFlags))
          ? sockaddr_size(record.dst_length) : 0;
      AddressHeader address{};
      address.length = sizeof(address) + netmask_size + address_size + broadcast_size;
      address.version = kRouteVersion;
      address.type = kNewAddress;
      address.addresses = kInterfaceAddress;
      if (netmask_size) address.addresses |= kNetmask;
      if (broadcast_size) address.addresses |= kBroadcast;
      address.index = link_index;
      output.append(&address, sizeof(address), sizeof(address));
      if (netmask_size) output.append(record.netmask, record.netmask_length, netmask_size);
      output.append(record.addr, record.addr_length, address_size);
      if (broadcast_size) output.append(record.dst, record.dst_length, broadcast_size);
    }
  }
  const size_t copied = output.bytes && output.size > capacity ? capacity : output.size;
  std::memcpy(length, &copied, sizeof(copied));
  return output.bytes && output.size > capacity ? Sys::fail(d::ENOMEM_) : Sys::ok();
}
}  // namespace idroid::trap
