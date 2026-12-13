// Directory-backed Data volume regression for getattrlistbulk.
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/attr.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static struct attrlist attrs = {
    .bitmapcount = ATTR_BIT_MAP_COUNT,
    .commonattr = ATTR_CMN_RETURNED_ATTRS | ATTR_CMN_NAME | ATTR_CMN_FILEID
};

static int enumerate(int fd, uint64_t ids[3]) {
    unsigned char buf[56] __attribute__((aligned(8)));
    if (lseek(fd, 0, SEEK_SET) < 0) return 0;
    unsigned seen = 0;
    for (int i = 0; i < 3; ++i) {
        if (getattrlistbulk(fd, &attrs, buf, sizeof buf, 0) != 1) return 0;
        uint32_t size;
        attrreference_t name;
        uint64_t ino;
        memcpy(&size, buf, 4);
        memcpy(&name, buf + 24, sizeof name);
        memcpy(&ino, buf + 32, 8);
        if (size < 42 || size > sizeof buf || name.attr_length != 2 ||
            name.attr_dataoffset < 16 || (unsigned)name.attr_dataoffset > size - 26) return 0;
        unsigned index = buf[24 + name.attr_dataoffset] - 'a';
        if (index > 2 || ids[index] != ino) return 0;
        seen |= 1u << index;
    }
    return seen == 7 && getattrlistbulk(fd, &attrs, buf, sizeof buf, 0) == 0;
}

int main(void) {
    char path[512] = "/private/var/tmp/mine-directory-probe";
    char moved[520], file[550];
    uint64_t ids[3];
    int levels = 0, files = 0, fd = -1, ok = 0;
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (mkdir(path, 0700)) { perror("probe mkdir"); return 1; }
    for (; levels < 12; ++levels) {
        strcpy(moved, path);
        strcat(moved, "/nested");
        if (mkdir(moved, 0700)) goto cleanup;
        strcpy(path, moved);
    }
    fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) goto cleanup;
    while (files < 3) {
        snprintf(file, sizeof file, "%s/%c", path, 'a' + files);
        int child = open(file, O_CREAT | O_EXCL | O_RDWR, 0600);
        if (child < 0) goto cleanup;
        struct stat st;
        ++files;
        int rc = fstat(child, &st);
        close(child);
        if (rc) goto cleanup;
        ids[files - 1] = st.st_ino;
    }
    if (!enumerate(fd, ids)) goto cleanup;
    snprintf(moved, sizeof moved, "%s-new", path);
    if (rename(path, moved)) goto cleanup;
    strcpy(path, moved);
    if (!enumerate(fd, ids)) goto cleanup;
    uint64_t start = clock_gettime_nsec_np(CLOCK_MONOTONIC);
    for (int i = 0; i < 512; ++i)
        if (!enumerate(fd, ids)) goto cleanup;
    uint64_t elapsed = clock_gettime_nsec_np(CLOCK_MONOTONIC) - start;
    unsigned char tiny[8] __attribute__((aligned(8)));
    if (lseek(fd, 0, SEEK_SET) < 0) goto cleanup;
    int small = getattrlistbulk(fd, &attrs, tiny, sizeof tiny, 0) == -1 && errno == ERANGE;
    printf("directory probe rename 1 batches 512 ms %llu small-buffer %d\n", elapsed / 1000000, small);
    ok = small && enumerate(fd, ids);
cleanup:
    if (fd >= 0) close(fd);
    while (files > 0) {
        snprintf(file, sizeof file, "%s/%c", path, 'a' + --files);
        if (unlink(file)) ok = 0;
    }
    for (;;) {
        if (rmdir(path)) ok = 0;
        if (levels-- == 0) break;
        *strrchr(path, '/') = 0;
    }
    printf("directory probe result %d\n", ok);
    return !ok;
}
