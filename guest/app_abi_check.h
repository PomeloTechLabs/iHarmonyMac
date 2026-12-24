// SPDX-License-Identifier: GPL-3.0-or-later
// Only in the optional QA build. Exercise the unmodified SDK linkage of a
// main program and a dylib through the regular app path, with no overrides.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <spawn.h>
#include <sys/wait.h>
#include "abi_fixture.inc"

#ifdef MINE_CHECK_WORKSPACE
static int compare_app_paths(NSString *path);
#endif

static int write_fixture(const char *name, const unsigned char *bytes, size_t size, mode_t mode) {
    int fd = open(name, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, mode);
    if (fd < 0) return -1;
    ssize_t count = write(fd, bytes, size);
    if (close(fd) || count != (ssize_t)size) {
        unlink(name);
        return -1;
    }
    return 0;
}

static int check_roundtrip(const char *folder, const char *arch,
                           const unsigned char *program, size_t program_size,
                           const unsigned char *library, size_t library_size) {
    char file[256], lib[272];
    if (snprintf(file, sizeof file, "%s/roundtrip_%s", folder, arch) >= (int)sizeof file ||
        snprintf(lib, sizeof lib, "%s.dylib", file) >= (int)sizeof lib) return 1;
    if (write_fixture(lib, library, library_size, 0755)) return 1;
    if (write_fixture(file, program, program_size, 0755)) {
        unlink(lib);
        return 1;
    }
    int errors = 0;
    const char *modes[] = {"function", "virtual", "objc", "foundation", "operation", "cancel",
                           "gcd", "pthread"};
    size_t count = sizeof modes / sizeof *modes;
    if (!strncmp(arch, "notice_", 7)) {
        modes[0] = "observer";
        count = 1;
    }
    for (size_t i = 0; i < count; ++i) {
        char *args[] = {file, (char *)modes[i], NULL};
        char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
        pid_t pid;
        int status = -1;
        int rc = posix_spawn(&pid, file, NULL, NULL, args, env);
        if (!rc) {
            pid_t waited;
            do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
            if (waited != pid) rc = errno;
        }
        printf("abi roundtrip %s %s spawn=%d status=%d\n", arch, modes[i], rc, status);
        errors += rc || status;
    }
    if (unlink(file)) ++errors;
    if (unlink(lib)) ++errors;
    return errors;
}

static int check_sdk_app(void) {
    if (getuid() != 501 || geteuid() != 501 ||
        ![NSHomeDirectory() isEqualToString:@"/Users/mine-test"]) return 1;
    static const char parent[] = "/Users/mine-test/Applications";
    static const char *dirs[] = {
        "/Users/mine-test/Applications/MineAbiCheck.app",
        "/Users/mine-test/Applications/MineAbiCheck.app/Contents",
        "/Users/mine-test/Applications/MineAbiCheck.app/Contents/MacOS"
    };
    static char main_file[] = "/Users/mine-test/Applications/MineAbiCheck.app/Contents/MacOS/check";
    static const char lib_file[] = "/Users/mine-test/Applications/MineAbiCheck.app/Contents/MacOS/check.dylib";
    static const char info_file[] = "/Users/mine-test/Applications/MineAbiCheck.app/Contents/Info.plist";
    static const unsigned char info[] =
        "<plist version=\"1.0\"><dict><key>CFBundleIdentifier</key><string>dev.mine.abi-check</string>"
        "<key>CFBundlePackageType</key><string>APPL</string>"
#ifdef MINE_CHECK_WORKSPACE
        "<key>CFBundleName</key><string>MineAbiCheck</string>"
        "<key>CFBundleVersion</key><string>1.0</string>"
        "<key>CFBundleInfoDictionaryVersion</key><string>6.0</string>"
        "<key>CFBundleExecutable</key><string>MineAbiCheck</string></dict></plist>";
    static char window_file[] = "/Users/mine-test/Applications/MineAbiCheck.app/Contents/MacOS/MineAbiCheck";
    BOOL has_window = NO;
#else
        "<key>CFBundleExecutable</key><string>check</string></dict></plist>";
#endif
    int created = 0, errors = 1;
    BOOL has_main = NO, has_lib = NO, has_info = NO;
    // Use conventional application layout for newly created QA files. Never
    // change permissions on any existing user directory or application.
    BOOL made_parent = mkdir(parent, 0755) == 0;
    struct stat st;
    if (!made_parent && (errno != EEXIST || lstat(parent, &st) || !S_ISDIR(st.st_mode))) return 1;
    for (; created < 3; ++created)
        if (mkdir(dirs[created], 0755)) goto done;
    if (write_fixture(lib_file, library_bytes, sizeof library_bytes, 0755)) goto done;
    has_lib = YES;
    if (write_fixture(main_file, program_bytes, sizeof program_bytes, 0755)) goto done;
    has_main = YES;
#ifdef MINE_CHECK_WORKSPACE
    if (write_fixture(window_file, appkit_bytes, sizeof appkit_bytes, 0755)) goto done;
    has_window = YES;
#endif
    if (write_fixture(info_file, info, sizeof info - 1, 0644)) goto done;
    has_info = YES;
    errors = 0;
    errors += check_roundtrip(dirs[2], "arm64", roundtrip_arm64_bytes, sizeof roundtrip_arm64_bytes,
                              roundtrip_arm64_lib_bytes, sizeof roundtrip_arm64_lib_bytes);
    errors += check_roundtrip(dirs[2], "arm64e", roundtrip_arm64e_bytes, sizeof roundtrip_arm64e_bytes,
                              roundtrip_arm64e_lib_bytes, sizeof roundtrip_arm64e_lib_bytes);
    errors += check_roundtrip(dirs[2], "notice_arm64", roundtrip_notice_arm64_bytes, sizeof roundtrip_notice_arm64_bytes,
                              roundtrip_notice_arm64_lib_bytes, sizeof roundtrip_notice_arm64_lib_bytes);
    errors += check_roundtrip(dirs[2], "notice_arm64e", roundtrip_notice_arm64e_bytes, sizeof roundtrip_notice_arm64e_bytes,
                              roundtrip_notice_arm64e_lib_bytes, sizeof roundtrip_notice_arm64e_lib_bytes);
    alarm(90);
    for (int step = 0; step < 2; ++step) {
#ifdef MINE_CHECK_LIBRARY_FIRST
        const int lib = 1 - step;
#else
        const int lib = step;
#endif
        const char *modes[] = {"threads", "sync", "async", "barrier", "apply", "deferred", "source", "source_f",
#ifdef MINE_CHECK_CONNECTION
                               "connection",
#endif
        };
        for (size_t i = 0; i < sizeof modes / sizeof modes[0]; ++i) {
#ifdef MINE_CHECK_WORKSPACE
            if (!checkNetwork && !strcmp(modes[i], "connection")) continue;
#endif
            char *args[] = {main_file, lib ? "library" : (char *)modes[i], lib ? (char *)modes[i] : NULL, NULL};
            char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
            pid_t pid;
            int status = -1;
            int rc = posix_spawn(&pid, main_file, NULL, NULL, args, env);
            if (!rc) {
                pid_t waited;
                do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
                if (waited != pid) rc = errno;
            }
            printf("abi app %s %s spawn=%d status=%d\n", lib ? "library" : "main", modes[i], rc, status);
            errors += rc || status;
        }
    }
#ifdef MINE_CHECK_WORKSPACE
    // Keep the queue tests free of AppKit dependencies. The same minimal
    // AppKit binary is used for direct launch and both Workspace URLs.
    if (checkDesktop) {
        alarm(70);
        char *args[] = {window_file, NULL};
        char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
        pid_t pid = 0;
        int status = -1;
        int rc = posix_spawn(&pid, window_file, NULL, NULL, args, env);
        if (!rc) {
            pid_t waited;
            do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
            if (waited != pid) rc = errno;
        }
        printf("appkit direct pid=%d spawn=%d status=%d\n", pid, rc, status);
        errors += rc || status;
        errors += compare_app_paths([NSString stringWithUTF8String:dirs[0]]);
    }
#endif
done:
#ifdef MINE_CHECK_WORKSPACE
    if (has_window && unlink(window_file)) ++errors;
#endif
    if (has_main && unlink(main_file)) ++errors;
    if (has_lib && unlink(lib_file)) ++errors;
    if (has_info && unlink(info_file)) ++errors;
    while (created) if (rmdir(dirs[--created])) ++errors;
    if (made_parent && rmdir(parent)) ++errors;
    return errors;
}
