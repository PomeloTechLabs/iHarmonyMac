// SPDX-License-Identifier: MIT
// Read-only libc traversal on an imported volume. Include missing entries and
// consistency failures in the result so a faster incomplete walk cannot pass.
#include <fts.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <string.h>

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    char root[] = "/System/Library/Frameworks/Security.framework";
    char *roots[] = {root, NULL};
    uint64_t counts[3] = {0};
    for (int i = 0; i < 3; ++i) {
        uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
        FTS *walk = fts_open(roots, FTS_PHYSICAL | FTS_XDEV, NULL);
        if (!walk) return 1;
        unsigned files = 0, dirs = 0, links = 0, errors = 0;
        for (;;) {
            errno = 0;
            FTSENT *entry = fts_read(walk);
            if (!entry) { if (errno) ++errors; break; }
            switch (entry->fts_info) {
                case FTS_F: ++files; break;
                case FTS_D: ++dirs; break;
                case FTS_SL: ++links; break;
                case FTS_NS: case FTS_ERR: case FTS_DNR: ++errors; break;
            }
        }
        if (fts_close(walk)) return 2;
        uint64_t dt = clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
        printf("fts walk %d files %u dirs %u links %u errors %u us %llu\n",
               i, files, dirs, links, errors, (unsigned long long)(dt / 1000));
        if (errors || !dirs || !files || !links) return 3;
        if (i && (files != counts[0] || dirs != counts[1] || links != counts[2])) return 4;
        counts[0] = files; counts[1] = dirs; counts[2] = links;
    }
    return 0;
}
