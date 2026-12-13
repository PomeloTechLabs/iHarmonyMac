// Darwin process image lookup. The only temporary path is a private hard link.
#include <errno.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

extern int csops_audittoken(pid_t, unsigned, void *, size_t, audit_token_t *);

static int current(audit_token_t *token) {
    mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;
    return task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)token, &n) == KERN_SUCCESS &&
           n == TASK_AUDIT_TOKEN_COUNT && token->val[5] == (uint32_t)getpid();
}

static int inspect(pid_t pid, audit_token_t *token) {
    unsigned char buffer[512] = {0};
    if (csops_audittoken(pid, 11, buffer, 8, token) != -1 || errno != ERANGE)
        return 0;
    uint32_t n;
    memcpy(&n, buffer + 4, sizeof n);
    n = __builtin_bswap32(n);
    return n > 9 && n <= sizeof buffer &&
           !csops_audittoken(pid, 11, buffer, n, token) &&
           strnlen((char *)buffer + 8, n - 8) == n - 9;
}

static int rejected(pid_t pid, audit_token_t *token) {
    uint32_t flags = 0;
    return csops_audittoken(pid, 0, &flags, sizeof flags, token) == -1 &&
           errno == ESRCH && flags == 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    audit_token_t own = {0};
    if (!current(&own)) { puts("image probe task_info failed"); return 1; }
    if (argc == 3) {
        char done;
        return write(atoi(argv[1]), &own, sizeof own) != sizeof own ||
               read(atoi(argv[2]), &done, 1) != 1;
    }
    const char *path = "/Library/mine-desktop-abi";
    const char *alias = "/Library/mine-desktop-abi.test-link";
    if (chmod(path, 0755)) return 6;
    alarm(25);
    int report[2], release[2];
    if (pipe(report) || pipe(release)) return 2;
    if (link(path, alias)) { printf("image probe link error %d\n", errno); return 9; }
    pid_t pid = fork();
    if (pid < 0) { unlink(alias); return 3; }
    if (!pid) {
        close(report[0]);
        close(release[1]);
        audit_token_t before;
        if (!current(&before) || write(report[1], &before, sizeof before) != sizeof before)
            _exit(4);
        char w[16], r[16];
        snprintf(w, sizeof w, "%d", report[1]);
        snprintf(r, sizeof r, "%d", release[0]);
        execl(alias, "mine-desktop-abi", w, r, NULL);
        printf("image probe exec error %d\n", errno);
        _exit(5);
    }
    close(report[1]);
    close(release[0]);
    audit_token_t before, after;
    int pair = read(report[0], &before, sizeof before) == sizeof before &&
               read(report[0], &after, sizeof after) == sizeof after &&
               before.val[5] == (uint32_t)pid && after.val[5] == (uint32_t)pid &&
               before.val[7] != after.val[7];
    int removed = !unlink(alias);
    int live = pair && removed && inspect(pid, &after);
    int stale = pair && rejected(pid, &before);
    int other = rejected(pid, &own);
    int self = inspect(0, &own);
    if (pair) write(release[1], "x", 1);
    close(release[1]);
    close(report[0]);
    int code;
    int clean = waitpid(pid, &code, 0) == pid && code == 0;
    printf("image probe exec %d unlinked %d live %d old-rejected %d other-rejected %d self %d child %d\n",
           pair, removed, live, stale, other, self, clean);
    return !(live && stale && other && self && clean);
}
