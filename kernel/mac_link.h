// SPDX-License-Identifier: GPL-3.0-or-later
// Map a socket's selected source to the same link exported by NET_RT_IFLIST.
#pragma once
#include "mac_wifi.h"
#include "darwin.h"
#include <atomic>
#include <errno.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/timerfd.h>
#include <unistd.h>
#include <time.h>

namespace idroid::maclink {
struct Link {
  char name[IFNAMSIZ];
  uint32_t index, type, mtu;
};

inline uint32_t functional_type(const char* name, unsigned flags) {
  if (flags & IFF_LOOPBACK) return 1;
  const std::string_view id(name, strnlen(name, IFNAMSIZ));
  if (id.starts_with("rmnet")) return 5;
  if (flags & IFF_POINTOPOINT) return 0;
  if (mac_wifi::unit(id)) return 3;
  if (id.starts_with("eth") && id.size()>3 && id.find_first_not_of("0123456789",3)==id.npos) return 2;
  return 0;
}

// Match the flag subset exposed by src/bridge/ifaddrs.cpp. Bits 10..15
// have different meanings on the two kernels.
inline uint16_t darwin_flags(unsigned flags) {
  constexpr unsigned common = IFF_UP | IFF_BROADCAST | IFF_DEBUG | IFF_LOOPBACK |
      IFF_POINTOPOINT | IFF_NOTRAILERS | IFF_RUNNING | IFF_NOARP | IFF_PROMISC | IFF_ALLMULTI;
  static_assert(common == 0x3ff);
  return (flags & common) | ((flags & IFF_MULTICAST) ? 0x8000 : 0);
}

struct InterfaceRequest {
  char name[16];
  uint8_t data[16];
};
static_assert(sizeof(InterfaceRequest) == 32 && IFNAMSIZ == 16);
enum : uint32_t {
  kFlags = 0xc0206911, kAddress = 0xc0206921, kBroadcast = 0xc0206923, kNetmask = 0xc0206925,
  kMtu = 0xc0206933, kDevMtu = 0xc0206944, kCap = 0xc020695b, kLinkQuality = 0xc020698a,
  kEFlags = 0xc020698e, kType = 0xc020699f, kExpensive = 0xc02069a0,
  kFunctionalType = 0xc02069ad, kGenId = 0xc02069d9,
  kProtoAttach = 0xc0206950, kAutoAddr = 0xc0206926, kArpIpll = 0xc0206928,
  kInfoIn6 = 0xc030694c, kProtoAttachIn6 = 0xc080696e, kLlStartIn6 = 0xc0806982,
  kAFlagIn6 = 0xc1206949,
};
inline bool interface_query(uint32_t op) {
  return op == kFlags || op == kAddress || op == kBroadcast || op == kNetmask ||
         op == kMtu || op == kDevMtu || op == kCap || op == kLinkQuality ||
         op == kEFlags || op == kType || op == kExpensive || op == kFunctionalType ||
         op == kGenId;
}
inline bool interface_in6_query(uint32_t op) {
  return op == kInfoIn6 || op == kAFlagIn6 || op == kProtoAttach || op == kAutoAddr ||
         op == kArpIpll || op == kProtoAttachIn6 || op == kLlStartIn6;
}

// XNU net/if_private.h, ifr_type. SystemConfiguration's update_ift_family
// caches the family and subfamily from SIOCGIFTYPE independently of IOKit
// and SIOCGIFFUNCTIONALTYPE. An infrastructure radio is still IFT_ETHER
// when it is off or another adapter has the default route.
inline int describe_type(InterfaceRequest& req, unsigned flags) {
  const auto type = functional_type(req.name, flags);
  if (type != 1 && type != 2 && type != 3) return ENOTSUP;
  const uint32_t fields[] = {type == 1 ? 24u : 6u, type == 1 ? 1u : 2u, type == 3 ? 3u : 0u};
  memcpy(req.data, fields, sizeof fields);
  return 0;
}

// Darwin's ifmediareq is packed to 4 even on arm64. The user list points
// into guest memory. Only the dispatcher may copy one media word to it.
#pragma pack(push,4)
struct MediaRequest {
  char name[16];
  int32_t current, mask, status, active, count;
  uint64_t list;
};
#pragma pack(pop)
static_assert(sizeof(MediaRequest)==44 && __builtin_offsetof(MediaRequest,list)==36);
inline bool media_query(uint32_t op) {
  return op==0xc02c6938u || op==0xc02c6948u; // SIOCGIFMEDIA, SIOCGIFXMEDIA
}

// Only automatic media selection is available on the shared adapter.
// A running link implies neither DNS nor public Internet connectivity.
inline int describe_media(MediaRequest& req, unsigned flags, const mac_hardware::Sample& sample) {
  if (flags & (IFF_LOOPBACK|IFF_POINTOPOINT)) return ENOTSUP;
  const auto type=functional_type(req.name,flags);
  if (type!=2 && type!=3) return ENOTSUP;
  // configd's KernelEventMonitor reads IFM_AVALID before IFM_ACTIVE.
  // A second RUNNING adapter or VPN can hide the station. Report unknown
  // in that case, without declaring either a connection or a disconnect.
  const bool down=!mac_wifi::running(flags) || (type==3 && sample.wifi==0);
  const bool up=type==2 ? !down : mac_wifi::associated(sample,mac_wifi::unit(req.name),flags);
  req.current=type==3 ? 0x80 : 0x20;  // IFM_IEEE80211 or IFM_ETHER, IFM_AUTO
  req.mask=0;
  req.status=up ? 3 : down ? 1 : 0; // IFM_AVALID, IFM_ACTIVE
  req.active=up ? req.current : (req.current|2); // IFM_NONE
  req.count=1;
  return 0;
}

inline int read_media(int fd, MediaRequest& req, const mac_hardware::Sample& sample) {
  if (!req.name[0] || !memchr(req.name,0,sizeof req.name) || req.count<0) return EINVAL;
  struct ifreq native{};
  memcpy(native.ifr_name,req.name,sizeof req.name);
  if (::ioctl(fd,SIOCGIFFLAGS,&native)<0) return errno;
  return describe_media(req,static_cast<unsigned short>(native.ifr_flags),sample);
}

// Linux ifreq can be larger than the Darwin argument. Never pass the guest
// buffer or the guest's request code to the host ioctl.
inline int read_interface(int fd, uint32_t op, InterfaceRequest& req,
                          const mac_hardware::Sample& sample = {}) {
  if (!interface_query(op)) return ENOTTY;
  if (!req.name[0] || !memchr(req.name, 0, sizeof req.name)) return EINVAL;
  struct ifreq native{};
  const char* name = !strcmp(req.name, "lo0") ? "lo" : req.name;
  memcpy(native.ifr_name, name, strlen(name) + 1);
  if (::ioctl(fd, (op == kMtu || op == kDevMtu) ? SIOCGIFMTU : SIOCGIFFLAGS, &native) < 0) return errno;
  if (op == kType) return describe_type(req, static_cast<unsigned short>(native.ifr_flags));
  if (op == kAddress || op == kNetmask || op == kBroadcast) {
    if (op == kBroadcast && !(native.ifr_flags & IFF_BROADCAST)) return EADDRNOTAVAIL;
    const auto command = op == kAddress ? SIOCGIFADDR : op == kNetmask ? SIOCGIFNETMASK : SIOCGIFBRDADDR;
    if (::ioctl(fd, command, &native) < 0) return errno;
    if (native.ifr_addr.sa_family != AF_INET) return EADDRNOTAVAIL;
    // Darwin sockaddr_in carries a length byte and an 8-bit family.
    // Return only the IPv4 address, never the host union or its padding.
    static_assert(sizeof(sockaddr_in) == sizeof req.data);
    memset(req.data, 0, sizeof req.data);
    req.data[0] = sizeof req.data;
    req.data[1] = 2;
    memcpy(req.data+4, &native.ifr_addr.sa_data[2], 4);
    return 0;
  }
  if (op == kFlags) {
    const uint16_t flags = darwin_flags(native.ifr_flags);
    memcpy(req.data, &flags, sizeof flags);
  } else if (op == kDevMtu) {
    const int32_t devmtu[3] = {native.ifr_mtu, 68, native.ifr_mtu};
    memcpy(req.data, devmtu, sizeof devmtu);
  } else if (op == kCap || op == kEFlags) {
    const uint64_t zero = 0;
    memcpy(req.data, &zero, sizeof zero);
  } else if (op == kGenId) {
    const uint64_t gen = 1;
    memcpy(req.data, &gen, sizeof gen);
  } else if (op == kExpensive) {
    const bool lo = (native.ifr_flags & IFF_LOOPBACK) != 0;
    const uint32_t exp = (!lo && sample.transport == 3) ? 1u : 0u;
    memcpy(req.data, &exp, sizeof exp);
  } else {
    int32_t value;
    if (op == kMtu) value = native.ifr_mtu;
    else if (op == kFunctionalType) value = functional_type(name, native.ifr_flags);
    else {
      // SIOCGIFLINKQUALITYMETRIC: 100 (GOOD) when active, -2 (OFF) when down, -1 (UNKNOWN) otherwise.
      const unsigned f = static_cast<unsigned short>(native.ifr_flags);
      const auto ft = functional_type(name, f);
      if (f & IFF_LOOPBACK) value = 100;
      else if (ft == 3) {
        if (mac_wifi::associated(sample, mac_wifi::unit(name), f)) value = 100;
        else if (!mac_wifi::running(f) || sample.wifi == 0) value = -2;
        else value = -1;
      } else {
        value = mac_wifi::running(f) ? 100 : -2;
      }
    }
    memcpy(req.data, &value, sizeof value);
  }
  return 0;
}

inline uint32_t interface_mtu(int fd, const char* name) {
  InterfaceRequest req{};
  const size_t n = strnlen(name, sizeof req.name);
  if (n == sizeof req.name) return 0;
  memcpy(req.name, name, n);
  if (read_interface(fd, kMtu, req)) return 0;
  int32_t mtu;
  memcpy(&mtu, req.data, sizeof mtu);
  return mtu > 0 ? uint32_t(mtu) : 0;
}

// NECP COPY_INTERFACE looks up an attached adapter by index, even while
// a VPN owns the default route. Verify the name again after the two host
// queries so a rename or unplug cannot attach stale data to a different ID.
inline Link adapter_by_index(uint32_t index) {
  Link link{};
  if (!index || index > UINT16_MAX || !if_indextoname(index, link.name)) return {};
  const int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return {};
  unsigned flags = 0;
  if (!mac_wifi::interface_flags(fd, link.name, flags)) {
    link.type = functional_type(link.name, flags);
    if (link.type == 2 || link.type == 3) link.mtu = interface_mtu(fd, link.name);
  }
  close(fd);
  if (!link.mtu || if_nametoindex(link.name) != index) return {};
  link.index = index;
  return link;
}

// An IPv6 link-local address may exist on several links. Require a matching
// zone when the socket carries one. IPv4-mapped sockets use the IPv4 list.
inline Link find(const ifaddrs* entries, uint32_t source, const sockaddr_in6* six = nullptr) {
  if (six && IN6_IS_ADDR_V4MAPPED(&six->sin6_addr)) {
    memcpy(&source, six->sin6_addr.s6_addr + 12, sizeof source);
    six = nullptr;
  }
  if (six ? IN6_IS_ADDR_UNSPECIFIED(&six->sin6_addr) : !source) return {};
  const char* name = nullptr;
  for (auto* p = entries; p; p = p->ifa_next) {
    if (!p->ifa_name || !p->ifa_addr || !(p->ifa_flags & IFF_UP)) continue;
    if (six) {
      if (p->ifa_addr->sa_family != AF_INET6) continue;
      const auto* ip = reinterpret_cast<const sockaddr_in6*>(p->ifa_addr);
      if (!IN6_ARE_ADDR_EQUAL(&ip->sin6_addr, &six->sin6_addr)) continue;
      if (six->sin6_scope_id && ip->sin6_scope_id && six->sin6_scope_id != ip->sin6_scope_id)
        continue;
    } else if (p->ifa_addr->sa_family != AF_INET ||
               reinterpret_cast<const sockaddr_in*>(p->ifa_addr)->sin_addr.s_addr != source) continue;
    if (name && strcmp(name, p->ifa_name)) return {}; // Ambiguous route.
    name = p->ifa_name;
  }
  if (!name || !*name || strnlen(name, IFNAMSIZ) == IFNAMSIZ) return {};
  for (auto* p = entries; p; p = p->ifa_next) {
    if (!p->ifa_name || strcmp(name, p->ifa_name) || !(p->ifa_flags & IFF_UP)) continue;
    if (p->ifa_addr && p->ifa_addr->sa_family != AF_PACKET) continue;
    const auto* packet = reinterpret_cast<const sockaddr_ll*>(p->ifa_addr);
    unsigned index = packet && packet->sll_ifindex > 0 ?
        unsigned(packet->sll_ifindex) : if_nametoindex(name);
    if (!index || index > UINT16_MAX) return {}; // Darwin sockaddr_dl width.
    if (six && six->sin6_scope_id && six->sin6_scope_id != index) return {};
    Link link{};
    memcpy(link.name, name, strlen(name) + 1);
    link.index = index;
    link.type = functional_type(name, p->ifa_flags);
    return link;
  }
  return {};
}

// ARM64 Darwin SIOCGCONNINFO. The padding belongs to the caller.
struct ConnectionInfo {
  uint32_t cid, flags, index;
  int32_t error;
  uint64_t src;
  uint32_t src_len, pad;
  uint64_t dst;
  uint32_t dst_len, aux_type;
  uint64_t aux;
  uint32_t aux_len, tail;
};
static_assert(sizeof(ConnectionInfo) == 64 && __builtin_offsetof(ConnectionInfo, dst) == 32 &&
              __builtin_offsetof(ConnectionInfo, aux) == 48);

// Convert only actual socket addresses. Never copy host padding beyond the
// family-specific size, even if the guest supplied a larger capacity.
inline size_t endpoint(const sockaddr_storage& address, uint8_t* dst, size_t available) {
  const bool v4 = address.ss_family == AF_INET;
  if (!v4 && address.ss_family != AF_INET6) return 0;
  const uint8_t size = v4 ? sizeof(sockaddr_in) : sizeof(sockaddr_in6);
  if (available > size) available = size;
  if (available) dst[0] = size;
  if (available > 1) dst[1] = v4 ? 2 : 30;
  if (available > 2) memcpy(dst+2, reinterpret_cast<const uint8_t*>(&address)+2, available-2);
  return size;
}

inline uint32_t source_address(int fd) {
  sockaddr_in local{};
  socklen_t n = sizeof local;
  if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &n) ||
      n != sizeof local || local.sin_family != AF_INET) return 0;
  return local.sin_addr.s_addr;
}

inline uint64_t now_ns() {
  timespec ts{};
  if (clock_gettime(CLOCK_MONOTONIC, &ts)) return 0;
  return uint64_t(ts.tv_sec) * 1000000000 + ts.tv_nsec;
}

// Cache only positive matches. Always reselect the source on the actual
// socket. A different source bypasses the cache even inside the 1s window.
struct Cache {
  uint64_t stamp;
  uint32_t source;
  Link link;
  bool valid(uint32_t ip, uint64_t now) const {
    return ip && source == ip && link.index && stamp && now >= stamp && now - stamp < 1000000000;
  }
};

// This descriptor is scoped to our single default resolver, not a hardware
// identifier. Generation changes invalidate a client's cached configuration.
struct AgentRef {
  uint32_t generation;
  uint8_t uuid[16];
};
inline constexpr AgentRef dns_agent{0,{0x69,0x48,0x4d,0x43,0x4e,0x53,0x4e,0x12,
                                    0x91,0x02,0x64,0x6e,0x73,0x30,0x30,0x31}};
struct AgentHeader {
  uint8_t uuid[16];
  char domain[32], type[32], description[128];
  uint32_t flags, bytes;
};
static_assert(sizeof(AgentRef)==20 && sizeof(AgentHeader)==216);
struct PathState {
  uint32_t index, source, internet;
  uint8_t data[2048];
};
static_assert(sizeof(PathState)==2060);
struct PathInfo {
  uint32_t generation;
  bool internet;
  // 1 is the attached interface without a matching desktop lease. A
  // verified lease can have its own generation even without a DNS agent.
  uint32_t interface_generation = 1;
};
// Shared by the desktop processes under the socket registry lock. Never
// inherit DNS from a stale heartbeat, a new address or a different interface.
struct Resolver {
  PathState state;
  uint64_t stamp;
  uint32_t generation, bytes;
  static constexpr uint64_t lifetime = 15000000000ull;
  bool fresh(uint64_t now) const { return stamp && now >= stamp && now - stamp < lifetime; }
  bool update(const PathState& next, uint32_t size, uint64_t now) {
    if (!next.index || !next.source || size>sizeof state.data) {
      const bool changed = stamp != 0;
      state={};
      stamp=bytes=0;
      return changed;
    }
    const bool changed = !fresh(now) || size!=bytes || memcmp(&state,&next,12+size);
    if (changed) {
      if (++generation < 2) generation = 2;
      state=next;
      bytes=size;
    }
    stamp=now;
    return changed;
  }
  PathInfo for_route(uint32_t index, uint32_t source, uint64_t now) const {
    if (!fresh(now) || index!=state.index || source!=state.source) return {};
    return {bytes ? generation : 0, state.internet==1, generation};
  }
  int copy_agent(const void* id, void* dst, size_t capacity, PathInfo path) const {
    if (!path.generation || generation!=path.generation || !bytes ||
        memcmp(id,dns_agent.uuid,16)) return ENOENT;
    AgentHeader header{{},"SystemConfig","DNSAgent","DNSAgent-_defaultDNS",3,bytes};
    if (capacity<sizeof header+bytes) return EINVAL;
    memcpy(header.uuid,dns_agent.uuid,16);
    memcpy(dst,&header,sizeof header);
    memcpy(static_cast<char*>(dst)+sizeof header,state.data,bytes);
    return 0;
  }
};

// NECP_CLIENT_RESULT_INTERFACE lists the participating interfaces separately
// from the selected route. Its payload is generation followed by index, both
// in host byte order. Do not advertise an interface when no route was found.
inline size_t path_result(void* destination, size_t available, const Link& link, bool desktop, PathInfo info={}) {
  struct __attribute__((packed)) Scalar { uint8_t type; uint32_t size, value; };
  struct __attribute__((packed)) Interface { uint8_t type; uint32_t size, generation, index; };
  static_assert(sizeof(Scalar) == 9 && sizeof(Interface) == 13);
  const uint32_t index = link.index;
  const uint32_t flags=index ? 0x24u | (desktop && info.internet ? 0x100000u : 0u) : 0u;
  const Scalar fields[] = {{7, 4, flags}, {2, 4, 1}, {5, 4, index},
                           {10, 4, link.mtu ? link.mtu : 1500u}};
  const Interface route{8, 8, info.interface_generation, index};
  const bool include = desktop && index;
  const bool dns = include && info.generation;
  const size_t length = sizeof fields + (include ? sizeof route : 0) + (dns ? 5+sizeof(AgentRef) : 0);
  if (available < length) return 0;
  memcpy(destination, fields, sizeof fields);
  if (include) memcpy(static_cast<uint8_t*>(destination) + sizeof fields, &route, sizeof route);
  if (dns) {
    auto* out=static_cast<uint8_t*>(destination)+sizeof fields+sizeof route;
    AgentRef ref=dns_agent;
    ref.generation=info.generation;
    const uint32_t size=sizeof ref;
    out[0]=6; // NECP_CLIENT_RESULT_NETAGENT
    memcpy(out+1,&size,4);
    memcpy(out+5,&ref,sizeof ref);
  }
  return length;
}

// A path for a local socket does not depend on the physical uplink.
// Darwin NECP_CLIENT_PARAMETER values are packed TLVs. Validate the entire
// record before acting on a hint, including records moved by CLAIM.
struct Destination {
  bool local{}, listener{};
  static Destination parse(const uint8_t* p, size_t remaining) {
    Destination result;
    while (remaining) {
      if (remaining < 5) return {};
      uint32_t n;
      memcpy(&n, p + 1, sizeof n);
      if (n > remaining - 5) return {};
      const auto* value = p + 5;
      if (*p == 9 && n >= 4 && !memcmp(value, "lo0", 4)) {
        result.local = true;  // bound interface, including the terminator
      } else if (*p == 250 && n >= 4) {
        uint32_t flags;
        memcpy(&flags, value, sizeof flags);
        result.listener = flags & 8;
      } else if ((*p == 12 || *p == 13) && n >= 17) {
        // Prefix length, followed by sockaddr_in or sockaddr_in6.
        const auto* addr = value + 1;
        if (addr[0] == 16 && addr[1] == 2) result.local |= addr[4] == 127;
        if (n >= 29 && addr[0] == 28 && addr[1] == 30) {
          static constexpr uint8_t v6[16] = {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1};
          static constexpr uint8_t mapped[13] = {0,0,0,0,0,0,0,0,0,0,255,255,127};
          result.local |= !memcmp(addr + 8, v6, sizeof v6) ||
                          !memcmp(addr + 8, mapped, sizeof mapped);
        }
      }
      remaining -= 5 + n;
      p += 5 + n;
    }
    return result;
  }
};

// A desktop NECP descriptor owns a set of path clients and their flow IDs.
// Model XNU's COPY_RESULT / COPY_UPDATED_RESULT / COPY_UPDATED_RESULT_FINAL
// (iDroid kernel/bsd_net.cpp). Keep the original route and resolver sources:
// only the verified desktop heartbeat can advertise DNS or global Internet.
struct PathClients {
  struct Id {
    uint8_t bytes[16];
    bool operator==(const Id& other) const { return !memcmp(bytes, other.bytes, sizeof bytes); }
    bool empty() const { return *this == Id{}; }
  };
  struct Client { Id id; bool read, offered; uint16_t size; };
  static_assert(sizeof(Client) == 20);
  struct Flow { Id id, owner; };
  static constexpr size_t max_clients = 512, max_flows = 1024, max_params = 2048;
  size_t count = 0, flows = 0, unread = 0, offered = 0;
  Link link{};
  uint32_t source = 0;
  PathInfo path{};
  bool observing = false;
  bool recheck = false;
  uint32_t resolver_epoch = 0;
  // The mapping starts zeroed. Only dirty slots used by actual clients, and
  // keep parameter storage separate so a small request touches a single page.
  Client clients[max_clients];
  Flow flow[max_flows];
  uint8_t parameters[max_clients][max_params];

  bool matches(const Link& next, uint32_t ip, PathInfo resolver) const {
    return source == ip && link.index == next.index && link.mtu == next.mtu &&
           link.type == next.type && path.generation == resolver.generation &&
           path.internet == resolver.internet &&
           path.interface_generation == resolver.interface_generation;
  }

  void refresh(const Link& next, uint32_t ip, PathInfo resolver) {
    if (matches(next, ip, resolver)) return;
    link = next;
    source = ip;
    path = resolver;
    for (size_t i = 0; i < count; ++i) clients[i].read = false;
    unread = count;
  }

  Client* find(Id id) {
    if (id.bytes[9] & 1) {
      for (size_t i = 0; i < flows; ++i)
        if (flow[i].id == id) { id = flow[i].owner; break; }
    }
    for (size_t i = 0; i < count; ++i)
      if (clients[i].id == id) return &clients[i];
    return nullptr;
  }

  Client* next(Id id) {
    if (!id.empty()) return find(id);
    for (size_t i = 0; i < count; ++i)
      if (!clients[i].read) return &clients[i];
    return nullptr;
  }

  void consume(Client& c) {
    if (!c.read) { c.read = true; --unread; }
  }

  bool remove(Id id) {
    Client* c = find(id);
    if (!c || !(c->id == id)) return false;
    consume(*c);
    if (c->offered) --offered;
    for (size_t i = 0; i < flows;) {
      if (flow[i].owner == id) flow[i] = flow[--flows];
      else ++i;
    }
    if (c != &clients[--count]) {
      *c = clients[count];
      memcpy(parameters[c - clients], parameters[count], c->size);
    }
    if (!count) observing = recheck = false;
    return true;
  }

  void remove_flow(Id id) {
    for (size_t i = 0; i < flows; ++i)
      if (flow[i].id == id) { flow[i] = flow[--flows]; break; }
  }

  // Preserve path_result for legacy descriptors. A tracked result includes
  // CLIENT_ID, so a wildcard reader knows whose update it just consumed.
  static constexpr size_t result_capacity = 95;
  size_t result(const Client& c, uint8_t (&out)[result_capacity]) const {
    size_t n = 0;
    auto put = [&](uint8_t type, const void* data, uint32_t size) {
      out[n] = type;
      memcpy(out + n + 1, &size, 4);
      memcpy(out + n + 5, data, size);
      n += 5 + size;
    };
    auto scalar = [&](uint8_t type, uint32_t value) { put(type, &value, 4); };
    const auto to = Destination::parse(parameters[&c - clients], c.size);
    const uint32_t external = link.index ? 0x24u | (path.internet ? 0x100000u : 0u)
                                         : to.listener ? 0x20u : 0u;
    scalar(7, to.local ? 0x23u : external);
    put(1, &c.id, sizeof c.id);
    scalar(2, 1);  // POLICY_RESULT: pass
    if (to.local) {
      // COPY_INTERFACE exposes lo0 at index 1, generation 1. Never
      // inherit an uplink's DNS agent, MTU or global Internet bit.
      const uint32_t iface[] = {1, 1};
      scalar(5, 1);
      put(8, iface, sizeof iface);
    } else if (link.index) {
      scalar(5, link.index);
      scalar(10, link.mtu ? link.mtu : 1500u);
      if (path.generation) {
        auto agent = dns_agent;
        agent.generation = path.generation;
        put(6, &agent, sizeof agent);
      }
      const uint32_t iface[] = {path.interface_generation, link.index};
      put(8, iface, sizeof iface);
    }
    return n;
  }

  // Guest memory may fault even after its address range has been checked.
  // Commit a read or registration only after its copy succeeds.
  template<typename Copy, typename Random>
  int action(uint64_t op, uint8_t* id, size_t id_size, uint8_t* buf, size_t size,
             size_t& length, Copy copy, Random random) {
    length = 0;
    const bool read = op == 4 || op == 16 || op == 26;
    if (read && id && id_size != sizeof(Id)) return ERANGE;
    if (!read && (!id || id_size != sizeof(Id))) return EINVAL;
    Id key{};
    if (op != 1 && id && !copy(&key, id, sizeof key)) return EFAULT;
    switch (op) {
      case 1: {  // ADD
        if (!size || !buf || size > max_params) return EINVAL;
        if (count == max_clients) return ENOMEM;
        if (!random(key.bytes, sizeof key)) return EIO;
        key.bytes[9] &= ~1;
        if (size && !copy(parameters[count], buf, size)) return EFAULT;
        if (!copy(id, &key, sizeof key)) return EFAULT;
        clients[count++] = {key, false, false, static_cast<uint16_t>(size)};
        ++unread;
        return 0;
      }
      case 2: return remove(key) ? 0 : ENOENT;
      case 3: {  // COPY_PARAMETERS
        const auto* c = find(key);
        if (!c) return ENOENT;
        if (!buf || !size || size < c->size) return EINVAL;
        if (c->size && !copy(buf, parameters[c - clients], c->size)) return EFAULT;
        length = c->size;
        return 0;
      }
      case 4: case 16: case 26: {
        if (!buf || !size) return EINVAL;
        auto* c = next(key);
        if (!c) return ENOENT;
        // Reading by client or flow ID can be the last operation before
        // a caller sleeps on this descriptor, just like a wildcard copy.
        observing = true;
        if (op != 4 && c->read) return 0;
        uint8_t out[result_capacity];
        const size_t n = result(*c, out);
        if (size < n) {
          if (op == 26) consume(*c);
          return EINVAL;
        }
        if (!copy(buf, out, n)) return EFAULT;
        consume(*c);
        length = n;
        return 0;
      }
      case 17: {  // ADD_FLOW
        if (size < 36) return EINVAL;
        auto* c = find(key);
        if (!c) return ENOENT;
        if (flows == max_flows) return ENOMEM;
        Id fid;
        if (!random(fid.bytes, sizeof fid)) return EIO;
        fid.bytes[9] |= 1;
        if (!copy(buf + 16, &fid, sizeof fid)) return EFAULT;
        flow[flows++] = {fid, c->id};
        return 0;
      }
      case 18:  // REMOVE_FLOW
        remove_flow(key);
        return 0;
      default: return ENOTSUP;
    }
  }

  // Keep the descriptor readable until the last result is consumed. Only
  // update monitors need a later recheck. No polling thread per process.
  itimerspec wakeup() const {
    itimerspec timer{};
    if (unread || (observing && count && recheck)) timer.it_value.tv_nsec = 1;
    else if (observing && count) timer.it_value.tv_sec = path.generation ? 15 : 5;
    return timer;
  }
};
static_assert(sizeof(PathClients::Id) == 16);

// COPY_INTERFACE returns a fixed ABI prefix and zeroes the requested tail.
// The caller validates the guest range; mapped pages can still fault.
template<typename Copy>
inline bool write_interface(uint8_t* out, size_t size, const void* prefix, size_t length, Copy copy) {
  if (size < length || !copy(out, prefix, length)) return false;
  static constexpr uint8_t zeros[256]{};
  while (length < size) {
    size_t n = size - length;
    if (n > sizeof zeros) n = sizeof zeros;
    if (!copy(out + length, zeros, n)) return false;
    length += n;
  }
  return true;
}

// Local open-file aliases. Replacements are serialized with the host fork.
// A reader that doesn't hold that lock can check membership but must never
// dereference the object. Only the last alias in this process releases a view.
struct PathMonitors {
  static constexpr unsigned limit = 1024;
  void (*on_last_view)(PathClients&) = nullptr;
  bool close_on_fork[limit]{};
  std::atomic<PathClients*> files[limit]{};
  PathClients* get(int fd) const {
    return static_cast<unsigned>(fd) < limit ? files[fd].load() : nullptr;
  }
  void install(int fd, PathClients* next, bool original = false) {
    if (static_cast<unsigned>(fd) >= limit) return;
    close_on_fork[fd] = original;
    if (auto* last = replace(fd, next)) {
      if (on_last_view) on_last_view(*last);
      munmap(last, sizeof *last);
    }
  }

  // Called only for a tracked slot. A host or spawn close may have already
  // freed and reused the number. Never close the replacement file on reset.
  bool live(int fd) {
    if (!get(fd)) return false;
    itimerspec timer{};
    if (!timerfd_gettime(fd, &timer)) return true;
    install(fd, nullptr);
    return false;
  }

  int close_fd(int fd) {
    int rc = close(fd);
    const int saved = errno;
    if (get(fd)) install(fd, nullptr);
    errno = saved;
    return rc;
  }

  int duplicate(int fd, int arg, int command, int flags = 0) {
    // Never leave an alias outside the registry. For dup2, reject it
    // before replacing the caller's target descriptor.
    const bool tracked = get(fd);
    if (tracked && arg >= int(limit)) { errno = EMFILE; return -1; }
    const int to = command >= 0 ? fcntl(fd, command, arg) :
        flags & darwin::O_CLOEXEC_ ? dup3(fd, arg, O_CLOEXEC) : dup2(fd, arg);
    if (tracked && to >= int(limit)) {
      close(to);
      errno = EMFILE;
      return -1;
    }
    if (to >= 0 && to != fd && (get(fd) || get(to)))
      install(to, live(fd) ? get(fd) : nullptr, flags & darwin::O_CLOFORK_);
    return to;
  }

  // XNU necp_open defaults to both CLOFORK and CLOEXEC. Apply CLOFORK in
  // the child before spawn file actions. After them use the fd's current
  // FD_CLOEXEC bit so an explicit inheritance or ordinary dup survives.
  void reset(bool exec) {
    for (unsigned fd = 0; fd < limit; ++fd) {
      if (!live(fd)) continue;
      if (exec ? (fcntl(fd, F_GETFD) & FD_CLOEXEC) != 0 : close_on_fork[fd])
        close_fd(fd);
    }
  }
  PathClients* replace(int fd, PathClients* next) {
    if (static_cast<unsigned>(fd) >= limit) return nullptr;
    auto* old = files[fd].exchange(next);
    if (!old || old == next) return nullptr;
    for (auto& f : files) if (f.load() == old) return nullptr;
    return old;
  }
};

// A fault copying results to the guest must not take a queue lock while the
// shared descriptor lock is held. Stage the reply and undo that operation on
// a failed copy. The ID, not the client's array position, survives removals.
struct PathRequest {
  PathClients::Id key{};
  uint8_t data[PathClients::max_params];
  size_t length = 0;
  PathClients::Id consumed{};

  template<typename Random>
  int run(PathClients& state, uint64_t op, bool has_id, size_t id_size, size_t size,
          Random random) {
    if (op == 4 || op == 16 || op == 26) {
      auto* c = state.next(key);
      if (c && !c->read) consumed = c->id;
    }
    auto copy = [](void* dst, const void* src, size_t n) {
      memcpy(dst, src, n);
      return true;
    };
    return state.action(op, has_id ? key.bytes : nullptr, id_size, data, size,
                        length, copy, random);
  }

  void undo(PathClients& state, uint64_t op) const {
    if (op == 1) {
      state.remove(key);
    } else if (op == 17) {
      PathClients::Id flow;
      memcpy(&flow, data + 16, sizeof flow);
      state.remove_flow(flow);
    } else if (!consumed.empty()) {
      auto* c = state.find(consumed);
      if (c && c->read) {
        c->read = false;
        ++state.unread;
      }
    }
  }
};
} // namespace idroid::maclink
