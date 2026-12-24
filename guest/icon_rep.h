// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

// The file stays owned by the caller. Only copy a PNG when trying to
// decode it. Leave legacy ICNS and non-ICNS resources to AppKit.
typedef struct {
    size_t offset, length;
    uint32_t pixels;
} MineIconRep;

static inline uint32_t mine_icon_u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

static inline unsigned mine_icon_bucket(double pixels) {
    unsigned edge = 16;
    while (edge < 512 && edge < pixels) edge *= 2;
    return edge;
}

static inline int mine_icon_prefer(uint32_t a, uint32_t b, unsigned target) {
    // Smallest sufficient raster, then largest undersized one.
    if ((a >= target) != (b >= target)) return a >= target;
    return a >= target ? a < b : a > b;
}

static inline size_t mine_icon_reps(const uint8_t *bytes, size_t length, unsigned target,
                                    MineIconRep *out, size_t capacity) {
    if (!capacity || length < 8 || memcmp(bytes, "icns", 4)) return 0;
    size_t end = mine_icon_u32(bytes + 4);
    if (end < 8 || end > length) return 0;
    size_t found = 0;
    for (size_t pos = 8; end - pos >= 8;) {
        size_t n = mine_icon_u32(bytes + pos + 4);
        if (n < 8 || n > end - pos) break;
        const uint8_t *png = bytes + pos + 8;
        if (n >= 8 + 33 && !memcmp(png, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16)) {
            uint32_t pixels = mine_icon_u32(png + 16);
            if (pixels >= 16 && pixels <= 1024 && pixels == mine_icon_u32(png + 20)) {
                size_t at = 0;
                while (at < found && !mine_icon_prefer(pixels, out[at].pixels, target)) ++at;
                if (at < capacity) {
                    if (found < capacity) ++found;
                    memmove(out + at + 1, out + at, (found - at - 1) * sizeof(*out));
                    out[at] = (MineIconRep){pos + 8, n - 8, pixels};
                }
            }
        }
        pos += n;
    }
    return found;
}
