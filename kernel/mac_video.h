// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stdint.h>
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

// kPresent with one scalar still means a single desktop. With 13 scalars
// a CPU-written video plane lives in shared surface RAM until the call
// returns. No guest address or borrowed pointer crosses the call boundary.
namespace mac_video {
struct Layer {
  uint32_t id = 0;
  uint32_t src[4]{}, dst[4]{};
  uint32_t width = 0, height = 0;
};

inline uint64_t pair(uint32_t a, uint32_t b) {
  return (uint64_t(a) << 32) | b;
}

inline bool rows_fit(uint64_t at, uint64_t pitch, uint64_t row, uint64_t count, uint64_t limit) {
  return row && count && pitch >= row && at <= limit && row <= limit - at &&
         count - 1 <= (limit - at - row) / pitch;
}

inline bool valid(const uint64_t* m, uint64_t ram_size) {
  const uint64_t w = m[7], h = m[8];
  const auto dw = m[10] >> 32, dh = m[10] & 0xffffffffu;
  const auto mw = m[11] >> 32, mh = m[11] & 0xffffffffu;
  const int64_t x = int32_t(m[9] >> 32), y = int32_t(m[9]);
  return m[0] && m[1] >= 0x4000 && m[1] <= ram_size && m[2] <= ram_size - m[1] &&
         w && w <= 4096 && h && h <= 2160 && dw && dh && dw <= 8192 && dh <= 8192 &&
         mw && mh && mw <= 4096 && mh <= 4096 && x < int64_t(mw) && y < int64_t(mh) &&
         x + int64_t(dw) > 0 && y + int64_t(dh) > 0 && (m[12] >> 1) &&
         rows_fit(m[3], m[5], w, h, m[2]) &&
         rows_fit(m[4], m[6], (w + 1) & ~1ull, (h + 1) / 2, m[2]);
}

// Accept only the measured 8-bit, video-range, bi-planar format. Odd
// chroma origins require a phase correction which we don't support yet.
template<class Props>
bool describe(const Props& p, const Layer& l, uint64_t offset, uint32_t desktop,
              uint64_t generation, bool fresh, uint64_t (&m)[13]) {
  const uint64_t x = l.src[0], y = l.src[1], w = l.src[2], h = l.src[3];
  if (!l.id || p.pixel_format != 0x34323076 || p.plane_count != 2 ||
      ((x | y) & 1) || x+w > p.width || y+h > p.height) return false;
  for (unsigned i=0; i<2; ++i) {
    const auto& a = p.planes[i];
    if (a.bytes_per_element != i+1 || a.element_width != 1 || a.element_height != 1 ||
        ((x+w+i) >> i) > a.width || ((y+h+i) >> i) > a.height ||
        a.offset > p.alloc_size || a.size > p.alloc_size - a.offset ||
        !rows_fit(0, a.bytes_per_row, ((x+w+i) >> i) << i, (y+h+i) >> i, a.size))
      return false;
    m[3+i] = a.offset + (y >> i) * a.bytes_per_row + x;
    m[5+i] = a.bytes_per_row;
  }
  m[0] = desktop;
  m[1] = offset;
  m[2] = p.alloc_size;
  m[7] = w;
  m[8] = h;
  m[9] = pair(l.dst[0], l.dst[1]);
  m[10] = pair(l.dst[2], l.dst[3]);
  m[11] = pair(l.width, l.height);
  m[12] = (generation << 1) | fresh;
  return valid(m, UINT64_MAX);
}

struct Source {
  const uint8_t* pixels;
  const uint64_t* m;
};

// Only for a validated, non-retained upload. Video-range black has
// Y=16 and neutral UV=128. All-zero planes instead convert to green.
// Report a count only, never colors, checksums, a frame or a URL.
inline bool sparse(const Source& s) {
  const auto* m = s.m;
  unsigned nonzero = 0;
  for (unsigned i=0; i<8; ++i) {
    const auto y = (2*i+1)*m[8]/16;
    const auto* row = s.pixels + m[3] + y*m[5];
    const auto* uv = s.pixels + m[4] + (y/2)*m[6];
    for (unsigned j=0; j<8; ++j) {
      const auto x = (2*j+1)*m[7]/16;
      if ((row[x] | uv[x & ~1ull] | uv[x | 1ull]) && ++nonzero > 4) return false;
    }
  }
  return true;
}

// Eight Y samples share four interleaved UV pairs. Keep the scalar
// coefficients, signed 32-bit intermediates and rounding for all byte values.
#if defined(__aarch64__)
inline void rgba8(uint8_t* out, const uint8_t* row, const uint8_t* uv) {
  const auto y = vreinterpretq_s16_u16(vsubl_u8(vld1_u8(row), vdup_n_u8(16)));
  const auto pairs = vld1_u8(uv);
  const auto chroma = [pairs](uint8x8_t idx) {
    return vreinterpretq_s16_u16(vsubl_u8(vtbl1_u8(pairs, idx), vdup_n_u8(128)));
  };
  const auto u = chroma(uint8x8_t{0,0,2,2,4,4,6,6});
  const auto v = chroma(uint8x8_t{1,1,3,3,5,5,7,7});
  const auto lo = vmull_n_s16(vget_low_s16(y), 298);
  const auto hi = vmull_high_n_s16(y, 298);
  const auto pack = [](int32x4_t a, int32x4_t b) {
    return vqmovn_u16(vcombine_u16(vqrshrun_n_s32(a,8), vqrshrun_n_s32(b,8)));
  };
  uint8x8x4_t pixels;
  pixels.val[0] = pack(vmlal_n_s16(lo,vget_low_s16(v),409), vmlal_high_n_s16(hi,v,409));
  pixels.val[1] = pack(vmlsl_n_s16(vmlsl_n_s16(lo,vget_low_s16(u),100),vget_low_s16(v),208),
                       vmlsl_high_n_s16(vmlsl_high_n_s16(hi,u,100),v,208));
  pixels.val[2] = pack(vmlal_n_s16(lo,vget_low_s16(u),516), vmlal_high_n_s16(hi,u,516));
  pixels.val[3] = vdup_n_u8(255);
  vst4_u8(out, pixels);
}
#endif

// Fill an opaque, tightly packed upload directly in the presenter's
// allocation. BT.601 limited range. Scaling and blending stay on the GPU.
template<bool vectorize>
inline void convert(uint8_t* out, const Source& s) {
  const auto* m = s.m;
  const auto clip = [](int n) -> uint8_t { return n < 0 ? 0 : n > 255 ? 255 : n; };
  for (uint32_t y=0; y<m[8]; ++y) {
    const auto* row = s.pixels + m[3] + y*m[5];
    const auto* uv = s.pixels + m[4] + (y/2)*m[6];
    uint32_t x=0;
#if defined(__aarch64__)
    if (vectorize) {
      for (; x+8<=m[7]; x+=8, out+=32) rgba8(out,row+x,uv+x);
    }
#endif
    for (; x<m[7]; ++x) {
      const int c = 298*(int(row[x])-16)+128;
      const int u = int(uv[x & ~1u])-128, v = int(uv[x | 1u])-128;
      *out++ = clip((c + 409*v) >> 8);
      *out++ = clip((c - 100*u - 208*v) >> 8);
      *out++ = clip((c + 516*u) >> 8);
      *out++ = 255;
    }
  }
}

inline void rgba(uint8_t* out, const uint8_t* ctx) {
  convert<true>(out, *reinterpret_cast<const Source*>(ctx));
}
}  // namespace mac_video
