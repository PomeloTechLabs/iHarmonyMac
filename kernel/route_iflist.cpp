// SPDX-License-Identifier: GPL-3.0-or-later
#include "darwin.h"
#include "trap.h"
#include "host_memory.h"
#include "mac_link.h"
#include "vm.h"
#include "../src/bridge/ifaddrs.hpp"

#include <arpa/inet.h>
#include <cstring>
#include <linux/rtnetlink.h>
#include <memory>
#include <new>
#include <vector>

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
  uint8_t data[144]; // 96 bytes in v1, 16 queue bytes and 128 bytes of if_data64 in v2
};

struct AddressHeader {
  uint16_t length;
  uint8_t version, type;
  uint32_t addresses, flags;
  uint16_t index, padding;
  uint32_t metric;
};

static_assert(sizeof(InterfaceHeader)==160 && offsetof(InterfaceHeader,data)==16);
static_assert(sizeof(AddressHeader) == 20);

struct Snapshot {
  uint64_t handle = 0;
  mine_ifaddrs_info info{};
  std::unique_ptr<mine_ifaddr_record[]> records;
  std::unique_ptr<char[]> names;
  int load() {
    info.struct_size=sizeof info;
    const int error=mine::guest_ifaddrs_create(&handle,&info);
    if (error) return error;
    records.reset(new (std::nothrow) mine_ifaddr_record[info.count]);
    names.reset(new (std::nothrow) char[info.name_bytes]);
    if (!records || !names) return d::ENOMEM_;
    return mine::guest_ifaddrs_copy(handle,records.get(),info.count,names.get(),info.name_bytes);
  }
  ~Snapshot() { if (handle) mine::guest_ifaddrs_release(handle); }
};

size_t sockaddr_size(size_t length) { return (length + 3) & ~size_t{3}; }

uint16_t index_of(const mine_ifaddr_record& record) {
  uint16_t index;
  std::memcpy(&index, record.addr + 2, sizeof(index));
  return index;
}

// Probe only when filling records, never on a length-only query. Confine
// the descriptor to this snapshot and verify identity after the query.
struct LinkMtu {
  int fd=-1;
  ~LinkMtu() { if (fd>=0) close(fd); }
  uint32_t get(const char* host, const mine_ifaddr_record& item) {
    if ((item.flags&8) && !strcmp(host,"lo")) return 16384;
    if (fd<0) fd=socket(AF_INET,SOCK_DGRAM|SOCK_CLOEXEC,0);
    if (fd<0) return 0;
    const auto value=maclink::interface_mtu(fd,host);
    return if_nametoindex(host)==index_of(item) ? value : 0;
  }
};

struct Output {
  uint8_t* bytes;
  size_t capacity;
  size_t size = 0;
  bool fault = false;

  void append(const void* source, size_t length, size_t padded) {
    if (!fault && bytes && size <= capacity && padded <= capacity - size) {
      const auto start=reinterpret_cast<uintptr_t>(bytes);
      constexpr uint32_t zero=0;
      if (!vm::range_in_guest(start,size+padded) ||
          copy_local(bytes+size,source,length)!=ssize_t(length) ||
          (padded>length && copy_local(bytes+size+length,&zero,padded-length)!=ssize_t(padded-length)))
        fault=true;
    }
    size += padded;
  }
};
}  // namespace

// ARM64 Darwin ifmibdata, pack(4). Match iDroid's net_if_mib layout
// but use the actual sparse AF_LINK indices that NET_RT_IFLIST advertises.
struct InterfaceMib {
  char name[16];
  uint32_t pcount, flags, reserved[7];
  uint8_t type, subtype, physical, address_len, header_len, unused[3];
  uint32_t mtu;
  uint8_t stats[116];
};
static_assert(sizeof(InterfaceMib)==180 && offsetof(InterfaceMib,type)==52 &&
              offsetof(InterfaceMib,mtu)==60 && offsetof(InterfaceMib,flags)==20);

Sys interface_mib(const int* name, unsigned n, const uint64_t* args) {
  if (args[4] || args[5]) return Sys::fail(d::EPERM_);
  const bool count=n==5 && name[3]==1 && name[4]==1;
  const bool single=n==6 && name[3]==2 && name[4]>0 && name[4]<=UINT16_MAX && name[5]==1;
  const bool all=n==6 && name[3]==3 && name[4]==0 && name[5]==1;
  if (!(count || single || all) || name[2]) return Sys::fail(d::ENOENT_);
  if (!args[3]) return args[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
  size_t capacity=0;
  auto* len=reinterpret_cast<void*>(args[3]);
  if (!vm::range_in_guest(args[3],sizeof capacity) ||
      (args[2] && copy_local(&capacity,len,sizeof capacity)!=sizeof capacity))
    return Sys::fail(d::EFAULT_);
  Snapshot view;
  if (const int error=view.load()) return Sys::fail(error);
  uint32_t highest=0;
  size_t matches=0;
  auto select=[&](const mine_ifaddr_record& item) {
    return item.addr_length>=8 && item.addr[1]==kAfLink && index_of(item) &&
           (!single || index_of(item)==name[4]);
  };
  for (size_t i=0;i<view.info.count;i++) {
    const auto& item=view.records[i];
    if (!select(item)) continue;
    if (index_of(item)>highest) highest=index_of(item);
    ++matches;
  }
  if (single && matches!=1) return Sys::fail(d::ENOENT_);
  const size_t bytes=count ? sizeof highest : matches*sizeof(InterfaceMib);
  if (copy_local(len,&bytes,sizeof bytes)!=sizeof bytes) return Sys::fail(d::EFAULT_);
  if (!args[2]) return Sys::ok();
  if (capacity<bytes) return Sys::fail(d::ENOMEM_);
  if (!vm::range_in_guest(args[2],bytes)) return Sys::fail(d::EFAULT_);
  auto* out=reinterpret_cast<uint8_t*>(args[2]);
  if (count) return copy_local(out,&highest,sizeof highest)==sizeof highest ?
      Sys::ok() : Sys::fail(d::EFAULT_);

  // Only a local ioctl, no packets. Leave unknown counters and unavailable
  // MTUs zero. Never infer validation, broadcast a MAC or report a fake NIC.
  int error=0;
  LinkMtu mtu;
  for (size_t i=0;i<view.info.count;i++) {
    const auto& item=view.records[i];
    if (!select(item)) continue;
    InterfaceMib data{};
    const auto* host=view.names.get()+item.name_offset;
    const bool loop=(item.flags & 8) && !strcmp(host,"lo");
    const auto* guest=loop ? "lo0" : host;
    const auto size=strnlen(guest,sizeof data.name);
    if (size==sizeof data.name) { error=d::EINVAL_; break; }
    memcpy(data.name,guest,size);
    data.flags=item.flags;
    data.type=item.addr[4];
    data.address_len=loop ? 0 : item.addr[6];
    data.header_len=data.type==6 ? 14 : 0;
    data.mtu=mtu.get(host,item);
    if (copy_local(out,&data,sizeof data)!=sizeof data) { error=d::EFAULT_; break; }
    out+=sizeof data;
  }
  return error ? Sys::fail(error) : Sys::ok();
}

Sys route_iflist(int family, int index, const uint64_t* args, bool extended) {
  if (args[4] || args[5]) return Sys::fail(d::EPERM_);
  if (!args[3]) return args[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
  if (!vm::range_in_guest(args[3],sizeof(size_t))) return Sys::fail(d::EFAULT_);

  Snapshot snapshot;
  if (const int error=snapshot.load()) return Sys::fail(error);
  const auto& info=snapshot.info;
  const auto& names=snapshot.names;
  auto& records=snapshot.records;

  auto* length = reinterpret_cast<void*>(args[3]);
  size_t capacity=0;
  if (args[2] && copy_local(&capacity,length,sizeof capacity)!=sizeof capacity)
    return Sys::fail(d::EFAULT_);
  Output output{reinterpret_cast<uint8_t*>(args[2]), capacity};
  const size_t header_size=extended ? 160 : 112;
  LinkMtu mtu;
  for (size_t i = 0; i < info.count; ++i) {
    const auto& link = records[i];
    if (!link.addr_length || link.addr[1] != kAfLink) continue;
    const uint16_t link_index = index_of(link);
    if (index && index != link_index) continue;
    const auto link_size = sockaddr_size(link.addr_length);
    InterfaceHeader interface{};
    interface.length = header_size + link_size;
    interface.version = kRouteVersion;
    interface.type = extended ? 0x12 : kInterfaceInfo;
    interface.addresses = kInterfacePointer;
    interface.flags = link.flags;
    interface.index = link_index;
    auto* data=interface.data+(extended ? 16 : 0);
    data[0] = link.addr[4];
    data[3] = link.addr[6];
    data[4] = data[0]==6 ? 14 : 0;
    const char* name = names.get() + link.name_offset;
    if (output.bytes && !output.fault) {
      const auto value=mtu.get(name,link);
      std::memcpy(data+8,&value,sizeof value);
    }
    output.append(&interface, header_size, header_size);
    output.append(link.addr, link.addr_length, link_size);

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
  if (output.fault || copy_local(length,&copied,sizeof copied)!=sizeof copied)
    return Sys::fail(d::EFAULT_);
  return output.bytes && output.size > capacity ? Sys::fail(d::ENOMEM_) : Sys::ok();
}

namespace {
bool default_ipv4_route(uint32_t& out_index, uint32_t& out_gateway) {
  out_index = 0;
  out_gateway = 0;
  const uint32_t probe = htonl(0xc0000201u);  // 192.0.2.1 (RFC 5737 TEST-NET-1, no packet sent)
  int ufd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (ufd < 0) return false;
  sockaddr_in dst{}, src{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(80);
  dst.sin_addr.s_addr = probe;
  socklen_t slen = sizeof src;
  const bool routed = !connect(ufd, reinterpret_cast<sockaddr*>(&dst), sizeof dst) &&
                      !getsockname(ufd, reinterpret_cast<sockaddr*>(&src), &slen) &&
                      src.sin_family == AF_INET && src.sin_addr.s_addr != 0 &&
                      (ntohl(src.sin_addr.s_addr) >> 24) != 127;
  close(ufd);
  if (!routed) return false;

  int nl = socket(AF_NETLINK, SOCK_RAW | SOCK_CLOEXEC, NETLINK_ROUTE);
  if (nl >= 0) {
    struct Req {
      nlmsghdr hdr;
      rtmsg rt;
      struct { rtattr attr; uint32_t addr; } dst, from;
    } req{};
    req.hdr.nlmsg_len = sizeof req;
    req.hdr.nlmsg_type = RTM_GETROUTE;
    req.hdr.nlmsg_flags = NLM_F_REQUEST;
    req.rt.rtm_family = AF_INET;
    req.rt.rtm_src_len = req.rt.rtm_dst_len = 32;
    req.dst = {{sizeof req.dst, RTA_DST}, probe};
    req.from = {{sizeof req.from, RTA_SRC}, src.sin_addr.s_addr};
    sockaddr_nl kernel{};
    kernel.nl_family = AF_NETLINK;
    timeval tv{0, 50000};
    alignas(nlmsghdr) uint8_t buf[4096];
    ssize_t n = -1;
    if (!setsockopt(nl, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv) &&
        sendto(nl, &req, sizeof req, 0, reinterpret_cast<sockaddr*>(&kernel), sizeof kernel) == sizeof req)
      n = recv(nl, buf, sizeof buf, 0);
    close(nl);
    auto* h = reinterpret_cast<nlmsghdr*>(buf);
    if (n >= static_cast<ssize_t>(NLMSG_LENGTH(sizeof(rtmsg))) && h->nlmsg_type == RTM_NEWROUTE &&
        h->nlmsg_len <= static_cast<uint32_t>(n) && h->nlmsg_len >= NLMSG_LENGTH(sizeof(rtmsg)) &&
        reinterpret_cast<rtmsg*>(NLMSG_DATA(h))->rtm_type == RTN_UNICAST) {
      int len = static_cast<int>(RTM_PAYLOAD(h));
      for (auto* a = RTM_RTA(NLMSG_DATA(h)); RTA_OK(a, len); a = RTA_NEXT(a, len)) {
        if (a->rta_type == RTA_GATEWAY && RTA_PAYLOAD(a) == 4)
          memcpy(&out_gateway, RTA_DATA(a), 4);
        else if (a->rta_type == RTA_OIF && RTA_PAYLOAD(a) == 4)
          memcpy(&out_index, RTA_DATA(a), 4);
      }
    }
  }
  if (!out_index || out_index > UINT16_MAX) {
    ifaddrs* list = nullptr;
    if (!getifaddrs(&list)) {
      const auto link = maclink::find(list, src.sin_addr.s_addr);
      if (link.index && link.index <= UINT16_MAX) out_index = link.index;
      freeifaddrs(list);
    }
  }
  return out_index > 0 && out_index <= UINT16_MAX;
}

void put_darwin_sin(uint8_t* dst, uint32_t ip) {
  memset(dst, 0, 16);
  dst[0] = 16;
  dst[1] = kAfInet;
  memcpy(dst + 4, &ip, 4);
}
}  // namespace

// NET_RT_DUMP (1), NET_RT_FLAGS (2), NET_RT_DUMP2 (7), NET_RT_FLAGS_PRIV (10):
// Darwin arm64 routing table dump (rt_msghdr / rt_msghdr2, 92 bytes).
Sys route_dump(int af, int op, int flags_arg, const uint64_t* args) {
  if (args[4] || args[5]) return Sys::fail(d::EPERM_);
  if (!args[3]) return args[2] ? Sys::fail(d::EFAULT_) : Sys::ok();
  if (!vm::range_in_guest(args[3], sizeof(size_t))) return Sys::fail(d::EFAULT_);
  size_t capacity = 0;
  auto* length = reinterpret_cast<void*>(args[3]);
  if (args[2] && copy_local(&capacity, length, sizeof capacity) != sizeof capacity)
    return Sys::fail(d::EFAULT_);

  std::vector<uint8_t> out;
  uint32_t ifindex = 0, gateway = 0;
  if ((af == 0 || af == kAfInet) && default_ipv4_route(ifindex, gateway)) {
    const int32_t rflags = 0x1 | 0x40 | 0x800 | (gateway ? 0x2 : 0);  // UP, DONE, STATIC, [GATEWAY]
    const bool want = (op != 2 && op != 10) || (rflags & flags_arg) != 0;
    if (want) {
      const bool v2 = (op == 7);
      constexpr size_t kHdrLen = 92;
      const size_t gwlen = gateway ? 16 : 20;
      out.resize(kHdrLen + 16 + gwlen + 16, 0);
      uint8_t* m = out.data();
      const uint16_t msglen = static_cast<uint16_t>(out.size());
      memcpy(m + 0, &msglen, 2);
      m[2] = kRouteVersion;
      m[3] = v2 ? 0x14 : 0x04;  // RTM_GET2 / RTM_GET
      const uint16_t idx = static_cast<uint16_t>(ifindex);
      memcpy(m + 4, &idx, 2);
      memcpy(m + 8, &rflags, 4);
      const int32_t addrs = 0x1 | 0x2 | 0x4;  // RTA_DST | RTA_GATEWAY | RTA_NETMASK
      memcpy(m + 12, &addrs, 4);
      if (v2) {
        const int32_t refcnt = 1;
        memcpy(m + 16, &refcnt, 4);
      }
      put_darwin_sin(m + kHdrLen, 0);  // DST: 0.0.0.0
      uint8_t* gw = m + kHdrLen + 16;
      if (gateway) {
        put_darwin_sin(gw, gateway);
      } else {
        gw[0] = static_cast<uint8_t>(gwlen);
        gw[1] = kAfLink;
        memcpy(gw + 2, &idx, 2);
        gw[4] = 6;  // IFT_ETHER
      }
      put_darwin_sin(gw + gwlen, 0);  // NETMASK: 0.0.0.0
    }
  }
  const size_t total = out.size();
  if (copy_local(length, &total, sizeof total) != sizeof total)
    return Sys::fail(d::EFAULT_);
  if (!args[2]) return Sys::ok();
  if (capacity < total) return Sys::fail(d::ENOMEM_);
  if (total && (!vm::range_in_guest(args[2], total) ||
                copy_local(reinterpret_cast<void*>(args[2]), out.data(), total) != ssize_t(total)))
    return Sys::fail(d::EFAULT_);
  return Sys::ok();
}
}  // namespace idroid::trap
