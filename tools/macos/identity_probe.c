// Read-only Security.framework checks. Only emit result codes and comparison flags.
#include <CoreFoundation/CoreFoundation.h>
#include <Security/Security.h>
#include <libproc.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <errno.h>
#include <stdint.h>

#define SECURITY_BASE "/System/Library/Frameworks/Security.framework/Versions/A/"
static const char authd[] = SECURITY_BASE "XPCServices/authd.xpc/Contents/MacOS/authd";
extern int csops(pid_t, unsigned int, void *, size_t);

// Compare what SecTask's two-read identifier interface sees with what
// Security.framework read independently from the on-disk CodeDirectory.
static void compare_identifier(pid_t pid, CFDictionaryRef info) {
    uint8_t bytes[512] = {0};
    uint32_t size;
    CFStringRef expected = CFDictionaryGetValue(info, kSecCodeInfoIdentifier);
    int sized = csops(pid, 11, bytes, 8) == -1 && errno == ERANGE;
    memcpy(&size, bytes + 4, sizeof size);
    size = __builtin_bswap32(size);
    int valid = sized && size > 9 && size <= sizeof bytes &&
                !csops(pid, 11, bytes, size) && !bytes[size - 1];
    CFStringRef received = valid ? CFStringCreateWithCString(NULL, (const char *)bytes + 8,
                                                            kCFStringEncodingUTF8) : NULL;
    printf("peer identifier pid %d complete %d matches disk %d\n", pid, valid,
           expected && received && CFEqual(expected, received));
    if (received) CFRelease(received);
}

static void report(const char *test, OSStatus status, CFErrorRef error) {
    char domain[100] = {0};
    if (error) CFStringGetCString(CFErrorGetDomain(error), domain, sizeof domain, kCFStringEncodingUTF8);
    printf("%s status %d domain %s code %ld\n", test, (int)status, domain,
           error ? (long)CFErrorGetCode(error) : 0L);
    if (error) CFRelease(error);
}

static void measure(pid_t pid) {
    SecStaticCodeRef disk = NULL;
    SecCodeRef proc = NULL;
    OSStatus status;
    if (pid) {
        CFNumberRef number = CFNumberCreate(NULL, kCFNumberSInt32Type, &pid);
        const void *key = kSecGuestAttributePid, *value = number;
        CFDictionaryRef query = CFDictionaryCreate(NULL, &key, &value, 1,
            &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        status = SecCodeCopyGuestWithAttributes(NULL, query, 0, &proc);
        CFRelease(query);
        CFRelease(number);
        printf("dynamic guest pid %d status %d\n", pid, (int)status);
        if (status) return;
        status = SecCodeCopyStaticCode(proc, 0, &disk);
    } else {
        CFURLRef url = CFURLCreateFromFileSystemRepresentation(NULL,
            (const UInt8 *)authd, sizeof authd - 1, false);
        status = SecStaticCodeCreateWithPath(url, 0, &disk);
        CFRelease(url);
    }
    printf("pid %d static object status %d\n", pid, (int)status);
    if (!status) {
        CFDictionaryRef info = NULL;
        status = SecCodeCopySigningInformation(disk, kSecCSSigningInformation, &info);
        CFDataRef hash = info ? CFDictionaryGetValue(info, kSecCodeInfoUnique) : NULL;
        printf("pid %d signing info status %d cdhash bytes %ld\n", pid, (int)status,
               hash ? (long)CFDataGetLength(hash) : 0L);
        if (pid && info) compare_identifier(pid, info);
        if (info) CFRelease(info);
    }
    CFErrorRef err = NULL;
    if (proc) {
        status = SecCodeCheckValidityWithErrors(proc, 0, NULL, &err);
        report("dynamic validity", status, err);
    } else if (disk) {
        status = SecStaticCodeCheckValidityWithErrors(disk, 0, NULL, &err);
        report("static validity", status, err);
    }
    SecRequirementRef apple = NULL;
    status = SecRequirementCreateWithString(CFSTR("anchor apple"), 0, &apple);
    if (!status && apple) {
        err = NULL;
        if (proc) {
            status = SecCodeCheckValidityWithErrors(proc, 0, apple, &err);
            report("dynamic apple anchor", status, err);
        } else if (disk) {
            status = SecStaticCodeCheckValidityWithErrors(disk, 0, apple, &err);
            report("static apple anchor", status, err);
        }
        CFRelease(apple);
    } else printf("anchor requirement status %d\n", (int)status);
    if (proc) CFRelease(proc);
    if (disk) CFRelease(disk);
}

static void check_startup(const char *const *apple) {
    int key[2] = {CTL_KERN, KERN_HOSTID}, host = 0;
    size_t length = sizeof host;
    int rc = sysctl(key, 2, &host, &length, NULL, 0);
    printf("hostid query %d bytes %zu\n", rc, length);
    unsigned char hash[20];
    if (csops(getpid(), 5, hash, sizeof hash)) {
        puts("self cdhash missing");
        return;
    }
    char entry[64] = "executable_cdhash=";
    size_t at = strlen(entry);
    for (size_t i = 0; i < sizeof hash; ++i)
        at += snprintf(entry + at, sizeof entry - at, "%02x", hash[i]);
    int matches = 0;
    for (; apple && *apple; ++apple) matches += !strcmp(*apple, entry);
    printf("self startup cdhash matches %d\n", matches);
}

int main(int argc, char **argv, char **envp, const char **apple) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    printf("identity observer started\n");
    check_startup(apple);
    for (int tick = 0; tick < 600; ++tick) {
        pid_t pids[1024];
        int n = proc_listallpids(pids, sizeof pids);
        for (int i = 0; i < n && i < 1024; ++i) {
            char path[PROC_PIDPATHINFO_MAXSIZE] = {0};
            if (pids[i] <= 0) continue;
            proc_pidpath(pids[i], path, sizeof path);
            if (strcmp(path, authd)) continue;
            printf("authd pid %d elapsed %d\n", pids[i], tick);
            pid_t a = fork();
            if (!a) { measure(pids[i]); _exit(0); }
            pid_t b = fork();
            if (!b) { measure(0); _exit(0); }
            int code = 0;
            if (a > 0 && waitpid(a, &code, 0) == a) printf("dynamic child %d\n", code);
            if (b > 0 && waitpid(b, &code, 0) == b) printf("static child %d\n", code);
            return 0;
        }
        sleep(1);
    }
    puts("authd not observed");
    return 1;
}
