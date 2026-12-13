// SPDX-License-Identifier: MIT
// Verify statfs, write access and exclusive creation against the same mount.
// No existing file is opened for writing. Remove only our own scratch inode.
#include <errno.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

static int check_policy(const char *name, const char *path, int readonly) {
    int (*by_path)(const char *) = dlsym(RTLD_DEFAULT, "rootless_check_trusted");
    int (*by_fd)(int) = dlsym(RTLD_DEFAULT, "rootless_check_trusted_fd");
    int fd = open(path, O_RDONLY);
    struct statfs volume;
    if (!by_path || !by_fd || fd < 0 || fstatfs(fd, &volume)) {
        printf("volume probe %s unavailable path %d fd %d opened %d\n",
               name, !!by_path, !!by_fd, fd >= 0);
        if (fd >= 0) close(fd);
        return 1;
    }
    int access_error = access(path, W_OK) ? errno : 0;
    int ro = !!(volume.f_flags & MNT_RDONLY);
    int p = by_path(path);
    int f = by_fd(fd);
    close(fd);
    printf("volume probe %s ro %d write %d path %d fd %d\n", name, ro, access_error, p, f);
    return ro != readonly || access_error != (readonly ? EROFS : 0) ||
           (p == 0) != readonly || (f == 0) != readonly;
}

static int probe(const char *dir, int readonly) {
    struct statfs volume;
    if (statfs(dir, &volume)) return 1;
    int parent = open(dir, O_RDONLY | O_DIRECTORY);
    if (parent < 0) return 2;
    char name[64];
    snprintf(name, sizeof name, ".mine-volume-probe-%d", getpid());
    int access_error = access(dir, W_OK) ? errno : 0;
    int fd = openat(parent, name, O_WRONLY | O_CREAT | O_EXCL, 0600);
    int create_error = fd < 0 ? errno : 0;
    int clean = 1;
    if (fd >= 0) {
        clean = close(fd) == 0;
        if (unlinkat(parent, name, 0)) clean = 0;
    }
    if (close(parent)) clean = 0;
    int ro = !!(volume.f_flags & MNT_RDONLY);
    printf("volume probe %s readonly %d access %d create %d clean %d\n",
           dir, ro, access_error, create_error, clean);
    return !(clean && ro == readonly && access_error == (readonly ? EROFS : 0)
             && create_error == (readonly ? EROFS : 0));
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    int result = probe("/System/Library", 1);
    result |= probe("/Library", 0);
    result |= probe("/System/Volumes/Data/Library", 0);
    result |= check_policy("system", "/usr/libexec/dirhelper", 1);
    result |= check_policy("data", "/Library/mine-desktop-abi", 0);
    result |= check_policy("physical", "/System/Volumes/Data/Library/mine-desktop-abi", 0);
    return result;
}
