// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

namespace idroid::mactcp {
// Darwin arm64 netinet/tcp.h, TCP_CONNECTION_INFO. All padding is explicit.
struct alignas(8) ConnectionInfo {
  uint8_t state, snd_wscale, rcv_wscale, pad;
  uint32_t options, flags, rto, maxseg, snd_ssthresh, snd_cwnd;
  uint32_t snd_wnd, snd_sbbytes, rcv_wnd, rttcur, srtt, rttvar, tfo;
  uint64_t txpackets, txbytes, txretransmitbytes, rxpackets, rxbytes;
  uint64_t rxoutoforderbytes, txretransmitpackets;
};
static_assert(sizeof(ConnectionInfo)==112 && offsetof(ConnectionInfo,txpackets)==56 &&
              offsetof(ConnectionInfo,rxbytes)==88 && offsetof(ConnectionInfo,srtt)==44);

inline uint8_t darwin_state(unsigned linux_state) {
  // Linux TCP_ESTABLISHED ... TCP_NEW_SYN_RECV -> Darwin tcp_fsm.h.
  constexpr uint8_t states[]={0,4,2,3,6,9,10,0,5,8,1,7,3};
  return linux_state<sizeof states ? states[linux_state] : 0;
}

inline uint32_t window_bytes(uint32_t segments,uint32_t mss) {
  const uint64_t bytes=uint64_t(segments)*mss;
  return bytes>UINT32_MAX ? UINT32_MAX : uint32_t(bytes);
}

// Linux kernels append fields to TCP_INFO. Both the libc header and the
// actual returned length must include an extension before using it.
template<class T>
inline ConnectionInfo convert(const T& in, socklen_t n) {
  ConnectionInfo out{};
  if (n<offsetof(T,tcpi_total_retrans)+sizeof in.tcpi_total_retrans) return out;
  out.state=darwin_state(in.tcpi_state);
  // LISTEN reuses counters for backlog lengths and has no peer.
  if (out.state==1) return out;
  out.options=in.tcpi_options & 0x0f; // timestamps, SACK, window scale, ECN
  if (out.options & 4) {
    out.snd_wscale=in.tcpi_snd_wscale;
    out.rcv_wscale=in.tcpi_rcv_wscale;
  }
  if (in.tcpi_ca_state==3 || in.tcpi_ca_state==4) out.flags|=1; // Recovery/Loss
  out.rto=in.tcpi_rto/1000;
  out.maxseg=in.tcpi_snd_mss;
  out.snd_ssthresh=window_bytes(in.tcpi_snd_ssthresh,out.maxseg);
  out.snd_cwnd=window_bytes(in.tcpi_snd_cwnd,out.maxseg);
  out.srtt=in.tcpi_rtt/1000;
  out.rttvar=in.tcpi_rttvar/1000;
  out.txretransmitpackets=in.tcpi_total_retrans;
  // No equivalent for latest RTT, out-of-order byte count or TFO history.
  // In particular rcv_space is an autotuning estimate, not the receive window.
  if constexpr (requires { in.tcpi_segs_in; }) {
    if (n>=offsetof(T,tcpi_segs_in)+sizeof in.tcpi_segs_in) {
      out.txpackets=in.tcpi_segs_out;
      out.rxpackets=in.tcpi_segs_in;
      out.rxbytes=in.tcpi_bytes_received;
    }
  }
  if constexpr (requires { in.tcpi_bytes_retrans; }) {
    if (n>=offsetof(T,tcpi_bytes_retrans)+sizeof in.tcpi_bytes_retrans) {
      out.txbytes=in.tcpi_bytes_sent;
      out.txretransmitbytes=in.tcpi_bytes_retrans;
    }
  }
  if constexpr (requires { in.tcpi_reord_seen; }) {
    if (n>=offsetof(T,tcpi_reord_seen)+sizeof in.tcpi_reord_seen && in.tcpi_reord_seen)
      out.flags|=2;
  }
  if constexpr (requires { in.tcpi_snd_wnd; }) {
    if (n>=offsetof(T,tcpi_snd_wnd)+sizeof in.tcpi_snd_wnd) out.snd_wnd=in.tcpi_snd_wnd;
  }
  if constexpr (requires { in.tcpi_rcv_wnd; }) {
    if (n>=offsetof(T,tcpi_rcv_wnd)+sizeof in.tcpi_rcv_wnd) out.rcv_wnd=in.tcpi_rcv_wnd;
  }
  return out;
}

inline int query(int fd,ConnectionInfo& out) {
  tcp_info in{};
  socklen_t n=sizeof in;
  if (getsockopt(fd,IPPROTO_TCP,TCP_INFO,&in,&n)<0) return -1;
  out=convert(in,n);
#ifdef TIOCOUTQ
  // Include outstanding unacknowledged bytes. Do not consume SO_ERROR.
  int queued=0;
  if (out.state>=4 && !ioctl(fd,TIOCOUTQ,&queued) && queued>0) out.snd_sbbytes=queued;
#endif
  return 0;
}
}  // namespace idroid::mactcp
