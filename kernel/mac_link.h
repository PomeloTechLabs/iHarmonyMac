// SPDX-License-Identifier: GPL-3.0-or-later
// Map a socket's selected source to the same link exported by NET_RT_IFLIST.
#pragma once
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <netpacket/packet.h>
#include <netinet/in.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>

namespace idroid::maclink {
struct Link {
  char name[IFNAMSIZ];
  uint32_t index, type, mtu;
};

inline uint32_t functional_type(const char* name, unsigned flags) {
  if (flags & IFF_LOOPBACK) return 1;
  if (!strncmp(name, "wlan", 4) || !strncmp(name, "wifi", 4)) return 3;
  if (!strncmp(name, "eth", 3)) return 2;
  if (!strncmp(name, "rmnet", 5)) return 5;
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
  kFlags = 0xc0206911, kMtu = 0xc0206933, kLinkQuality = 0xc020698a,
  kFunctionalType = 0xc02069ad
};
inline bool interface_query(uint32_t op) {
  return op == kFlags || op == kMtu || op == kLinkQuality || op == kFunctionalType;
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
inline int describe_media(MediaRequest& req, unsigned flags) {
  if (flags & (IFF_LOOPBACK|IFF_POINTOPOINT)) return ENOTSUP;
  const auto type=functional_type(req.name,flags);
  if (type!=2 && type!=3) return ENOTSUP;
  const bool up=(flags & (IFF_UP|IFF_RUNNING))==(IFF_UP|IFF_RUNNING);
  req.current=type==3 ? 0x80 : 0x20;  // IFM_IEEE80211 or IFM_ETHER, IFM_AUTO
  req.mask=0;
  req.status=up ? 3 : 1; // IFM_AVALID, IFM_ACTIVE
  req.active=up ? req.current : (req.current|2); // IFM_NONE
  req.count=1;
  return 0;
}

inline int read_media(int fd, MediaRequest& req) {
  if (!req.name[0] || !memchr(req.name,0,sizeof req.name) || req.count<0) return EINVAL;
  struct ifreq native{};
  memcpy(native.ifr_name,req.name,sizeof req.name);
  if (::ioctl(fd,SIOCGIFFLAGS,&native)<0) return errno;
  return describe_media(req,static_cast<unsigned short>(native.ifr_flags));
}

// Linux ifreq can be larger than the Darwin argument. Never pass the guest
// buffer or the guest's request code to the host ioctl.
inline int read_interface(int fd, uint32_t op, InterfaceRequest& req) {
  if (!interface_query(op)) return ENOTTY;
  if (!req.name[0] || !memchr(req.name, 0, sizeof req.name)) return EINVAL;
  struct ifreq native{};
  const char* name = !strcmp(req.name, "lo0") ? "lo" : req.name;
  memcpy(native.ifr_name, name, strlen(name) + 1);
  if (::ioctl(fd, op == kMtu ? SIOCGIFMTU : SIOCGIFFLAGS, &native) < 0) return errno;
  if (op == kFlags) {
    const uint16_t flags = darwin_flags(native.ifr_flags);
    memcpy(req.data, &flags, sizeof flags);
  } else {
    int32_t value;
    if (op == kMtu) value = native.ifr_mtu;
    else if (op == kFunctionalType) value = functional_type(name, native.ifr_flags);
    else value = -1; // IFNET_LQM_THRESH_UNKNOWN. No radio metric from SIOCGIFFLAGS.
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
};
// Shared by the desktop processes under the socket registry lock. Never
// inherit DNS from a stale heartbeat, a new address or a different interface.
struct Resolver {
  PathState state;
  uint64_t stamp;
  uint32_t generation, bytes;
  void update(const PathState& next, uint32_t size, uint64_t now) {
    if (!next.index || !next.source || size>sizeof state.data) {
      state={};
      stamp=bytes=0;
      return;
    }
    if (!stamp || size!=bytes || memcmp(&state,&next,12+size)) {
      if (!++generation) ++generation;
      state=next;
      bytes=size;
    }
    stamp=now;
  }
  PathInfo for_route(uint32_t index, uint32_t source, uint64_t now) const {
    if (!stamp || now<stamp || now-stamp>=15000000000ull ||
        index!=state.index || source!=state.source) return {};
    return {bytes ? generation : 0,state.internet==1};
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
  const Interface route{8, 8, 1, index};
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
} // namespace idroid::maclink
