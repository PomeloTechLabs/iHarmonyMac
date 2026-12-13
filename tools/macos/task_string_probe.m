// SPDX-License-Identifier: MIT
// Build as mine-desktop-abi with the linker's default ad hoc identifier.
#import <Foundation/Foundation.h>
#import <Security/SecTask.h>
#include <mach/mach.h>
#include <dlfcn.h>
#include <unistd.h>

extern int csops_audittoken(pid_t, unsigned int, void *, size_t, audit_token_t *);

// The framework may use different string representations at length boundaries.
static int string_boundaries(void) {
    NSString *literals[] = {@"net.mine.test", @"net.mine.test1", @"net.mine.test12",
                            @"net.mine.test123", @"net.mine.test1234"};
    char bytes[] = "net.mine.test1234";
    int passed = 0;
    for (int i = 4; i >= 0; --i) {
        bytes[13 + i] = 0;
        CFStringRef copy = CFStringCreateWithCString(NULL, bytes, kCFStringEncodingUTF8);
        if (copy && [literals[i] isEqualToString:(NSString *)copy] &&
            ![literals[(i + 1) % 5] isEqualToString:(NSString *)copy]) ++passed;
        if (copy) CFRelease(copy);
    }
    return passed;
}

static int inspect(const char *thread, audit_token_t token) {
    @autoreleasepool {
        SecTaskRef task = SecTaskCreateWithAuditToken(NULL, token);
        if (!task) return 1;
        CFStringRef name = SecTaskCopySigningIdentifier(task, NULL);
        uint32_t (*getStatus)(SecTaskRef) = dlsym(RTLD_DEFAULT, "SecTaskGetCodeSignStatus");
        uint32_t status = getStatus ? getStatus(task) : 0;
        CFRelease(task);
        uint32_t raw = 0;
        int same = getStatus && !csops_audittoken(getpid(), 0, &raw, sizeof(raw), &token) && status == raw;
        NSString *expected = @"mine-desktop-abi";
        int cf = name && CFEqual(name, (CFStringRef)expected);
        int equal = [expected isEqual:(NSString *)name];
        int string = [expected isEqualToString:(NSString *)name];
        int reverse = [(NSString *)name isEqualToString:expected];
        int negative = ![@"mine-desktop-abj" isEqualToString:(NSString *)name];
        printf("task probe %s present %d status agrees %d CF %d equal %d string %d reverse %d negative %d\n",
               thread, !!name, same, cf, equal, string, reverse, negative);
        if (name) CFRelease(name);
        int boundaries = string_boundaries();
        printf("task probe %s string lengths %d/5\n", thread, boundaries);
        return !(same && cf && equal && string && reverse && negative && boundaries == 5);
    }
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) ||
        count != TASK_AUDIT_TOKEN_COUNT) return 2;
    int mainResult = inspect("main", token);
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    __block int worker = 1;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{
        worker = inspect("worker", token);
        dispatch_semaphore_signal(done);
    });
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC))) return 3;
    return mainResult || worker;
}
