// SPDX-License-Identifier: GPL-3.0-or-later
#include "icon_rep.h"
#include <assert.h>
#include <stdio.h>

static void put32(uint8_t *p, uint32_t n) {
    for (unsigned i = 0; i < 4; ++i) p[i] = n >> (24 - 8 * i);
}

static size_t append(uint8_t *file, size_t pos, uint32_t width, uint32_t height) {
    uint8_t *chunk = file + pos;
    memcpy(chunk, "ic07", 4);
    put32(chunk + 4, 41);
    memcpy(chunk + 8, "\x89PNG\r\n\x1a\n\0\0\0\rIHDR", 16);
    put32(chunk + 24, width);
    put32(chunk + 28, height);
    put32(file + 4, pos + 41);
    return pos + 41;
}

int main(void) {
    assert(mine_icon_bucket(0) == 16 && mine_icon_bucket(64) == 64);
    assert(mine_icon_bucket(64.5) == 128 && mine_icon_bucket(192) == 256);
    assert(mine_icon_bucket(2048) == 512);
    uint8_t file[512] = "icns";
    MineIconRep reps[8];
    size_t n = append(file, 8, 256, 256);
    n = append(file, n, 32, 32);
    n = append(file, n, 128, 128);
    n = append(file, n, 128, 128);
    n = append(file, n, 0, 0);
    n = append(file, n, 64, 256);
    n = append(file, n, UINT32_MAX, UINT32_MAX);
    assert(mine_icon_reps(file, n, 64, reps, 8) == 4);
    assert(reps[0].pixels == 128 && reps[1].pixels == 128 && reps[0].offset < reps[1].offset);
    assert(reps[2].pixels == 256 && reps[3].pixels == 32);
    for (int i = 0; i < 4; ++i)
        assert(reps[i].length == 33 && reps[i].offset + reps[i].length <= n);
    assert(mine_icon_reps(file, n, 32, reps, 1) == 1 && reps[0].pixels == 32);
    assert(mine_icon_reps(file, n, 512, reps, 1) == 1 && reps[0].pixels == 256);
    for (size_t i = 0; i < n; ++i) assert(!mine_icon_reps(file, i, 32, reps, 8));
    put32(file + 4, 8 + 41);
    assert(mine_icon_reps(file, n, 32, reps, 8) == 1 && reps[0].pixels == 256);
    put32(file + 4, n);
    put32(file + 12, UINT32_MAX);
    assert(!mine_icon_reps(file, n, 32, reps, 8));
    put32(file + 12, 0);
    assert(!mine_icon_reps(file, n, 32, reps, 8));
    put32(file + 12, 41);
    file[0] = 'x';
    assert(!mine_icon_reps(file, n, 32, reps, 8));
    puts("Icon raster order, retry, scale, size bounds, truncation and malformed headers passed");
}
