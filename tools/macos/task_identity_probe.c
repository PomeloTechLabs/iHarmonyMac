// SPDX-License-Identifier: MIT
// Compare the public task and code APIs using a fork/exec of this same
// test binary. Never persist or print tokens, paths or signing identifiers.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <Security/SecTask.h>
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static int publish(int fd) {
    audit_token_t token;
    mach_msg_type_number_t n = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &n) ||
        n != TASK_AUDIT_TOKEN_COUNT) return 1;
    return write(fd, &token, sizeof token) != sizeof token;
}

static OSStatus guest(CFStringRef key, CFTypeRef value, SecCodeRef *code) {
    CFDictionaryRef query = CFDictionaryCreate(NULL, (const void **)&key, &value, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    OSStatus status = SecCodeCopyGuestWithAttributes(NULL, query, 0, code);
    CFRelease(query);
    return status;
}

static int inspect(pid_t pid, const audit_token_t *old, const audit_token_t *now) {
    if (old->val[5] != (uint32_t)pid || now->val[5] != (uint32_t)pid ||
        now->val[7] == old->val[7]) return 4;
    SecTaskRef task = SecTaskCreateWithAuditToken(NULL, *now);
    SecTaskRef stale = SecTaskCreateWithAuditToken(NULL, *old);
    CFStringRef liveID = task ? SecTaskCopySigningIdentifier(task, NULL) : NULL;
    CFStringRef staleID = stale ? SecTaskCopySigningIdentifier(stale, NULL) : NULL;
    printf("task probe current %d stale rejected %d\n", liveID != NULL, stale && !staleID);
    CFDataRef audit = CFDataCreate(NULL, (const UInt8 *)now, sizeof *now);
    CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &pid);
    SecCodeRef by_pid = NULL, by_audit = NULL;
    OSStatus pid_rc = guest(kSecGuestAttributePid, number, &by_pid);
    OSStatus audit_rc = guest(kSecGuestAttributeAudit, audit, &by_audit);
    printf("task probe PID %d audit %d\n", (int)pid_rc, (int)audit_rc);
    int same = 0;
    SecCodeRef codes[2] = {by_pid, by_audit};
    for (int i = 0; i < 2; ++i) {
        SecStaticCodeRef code = NULL;
        CFDictionaryRef info = NULL;
        if (codes[i] && !SecCodeCopyStaticCode(codes[i], 0, &code) &&
            !SecCodeCopySigningInformation(code, kSecCSSigningInformation, &info)) {
            CFStringRef diskID = CFDictionaryGetValue(info, kSecCodeInfoIdentifier);
            if (liveID && diskID && CFEqual(liveID, diskID)) ++same;
        }
        if (info) CFRelease(info);
        if (code) CFRelease(code);
        if (codes[i]) CFRelease(codes[i]);
    }
    printf("task probe matches %d/2\n", same);
    int result = !(same == 2 && stale && !staleID && !pid_rc && !audit_rc);
    if (liveID) CFRelease(liveID);
    if (staleID) CFRelease(staleID);
    if (task) CFRelease(task);
    if (stale) CFRelease(stale);
    CFRelease(number);
    CFRelease(audit);
    return result;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (argc == 3) {
        char done;
        return publish(atoi(argv[1])) || read(atoi(argv[2]), &done, 1) != 1;
    }
    const char *path = "/Library/mine-desktop-abi";
    int data[2], release[2], status;
    if (chmod(path, 0755) || pipe(data) || pipe(release)) return 2;
    alarm(25);
    pid_t pid = fork();
    if (pid < 0) return 3;
    if (pid == 0) {
        close(data[0]);
        close(release[1]);
        if (publish(data[1])) _exit(5);
        char w[16], r[16];
        snprintf(w, sizeof w, "%d", data[1]);
        snprintf(r, sizeof r, "%d", release[0]);
        execl(path, "mine-desktop-abi", w, r, NULL);
        _exit(6);
    }
    close(data[1]);
    close(release[0]);
    audit_token_t before, after;
    if (read(data[0], &before, sizeof before) != sizeof before ||
        read(data[0], &after, sizeof after) != sizeof after) return 7;
    int result = inspect(pid, &before, &after);
    if (write(release[1], "x", 1) != 1 || waitpid(pid, &status, 0) != pid || status) return 8;
    return result;
}
