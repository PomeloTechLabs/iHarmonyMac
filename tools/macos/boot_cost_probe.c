// SPDX-License-Identifier: MIT
// macos-full-abi, read-only. Compare a minimal Darwin call with metadata
// lookups on the same existing file through an fd and by absolute path.
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static volatile unsigned sink;
static uint64_t now(void) { return clock_gettime_nsec_np(CLOCK_MONOTONIC); }

int main(void) {
    const char *file = "/System/Library/Frameworks/Security.framework/Versions/A/XPCServices/authd.xpc/Contents/MacOS/authd";
    int fd = open(file, O_RDONLY);
    if (fd < 0) return 1;
    setvbuf(stdout, NULL, _IOLBF, 0);
    struct stat a, b;
    if (fstat(fd, &a) || lstat(file, &b) || a.st_ino != b.st_ino || a.st_dev != b.st_dev)
        return 2;
    enum { simple = 20000, metadata = 2000 };
    for (int run = 0; run < 4; run++) {
        uint64_t start = now();
        for (int i = 0; i < simple; ++i) sink += (unsigned)i;
        uint64_t loop = now();
        for (int i = 0; i < simple; ++i) sink += issetugid();
        uint64_t minimal = now();
        for (int i = 0; i < simple; ++i) sink += getuid();
        uint64_t uid = now();
        for (int i = 0; i < metadata; ++i) if (fstat(fd, &a)) return 3;
        uint64_t by_fd = now();
        for (int i = 0; i < metadata; ++i) if (lstat(file, &b)) return 4;
        uint64_t by_name = now();
        if (a.st_ino != b.st_ino || a.st_dev != b.st_dev) return 5;
        printf("boot cost ns run %d loop %llu issetugid %llu getuid %llu fstat %llu lstat %llu\n",
               run, (loop - start) / simple, (minimal - loop) / simple,
               (uid - minimal) / simple, (by_fd - uid) / metadata, (by_name - by_fd) / metadata);
    }
    return close(fd) != 0;
}
