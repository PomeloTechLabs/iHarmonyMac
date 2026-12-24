// SPDX-License-Identifier: GPL-3.0-or-later
// Compare NSBundle and LaunchServices. Launch only with explicit opt-in.
#ifdef MINE_BUNDLE_FILES
#import <Foundation/Foundation.h>
#import <CoreServices/CoreServices.h>
#include <time.h>
#else
#import <AppKit/AppKit.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <netdb.h>
#endif
#include <stdio.h>
#include <sys/stat.h>
#include <string.h>
#include <unistd.h>
#ifdef MINE_CHECK_WORKSPACE
#ifdef MINE_CHECK_APP_AQUA
static BOOL runAquaChecks;
#endif
// Split the QA workload without changing the installed host, service
// configuration, or the application and library exercised by both runs.
#if defined(MINE_DESKTOP_ONLY)
enum { checkDesktop = 1, checkNetwork = 0 };
#elif defined(MINE_NETWORK_ONLY)
enum { checkDesktop = 0, checkNetwork = 1 };
#else
enum { checkDesktop = 1, checkNetwork = 1 };
#endif
#endif
#ifdef MINE_CHECK_APP_ABI
#include "app_abi_check.h"
#include "port_send_check.h"
#endif
#ifdef MINE_CHECK_APP_OPEN
#ifdef MINE_CHECK_WORKSPACE
#import <AppKit/AppKit.h>
#import <Network/Network.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <netdb.h>
#else
#include <spawn.h>
#include <errno.h>
#include <sys/wait.h>
// QA only. Ask LaunchServices to open the registered app normally without
// bringing it to the foreground. No fallback to direct execution.
static void check_open(const char *identifier) {
    char *args[] = {"/usr/bin/open", "-g", "-b", (char *)identifier, NULL};
    char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
    posix_spawn_file_actions_t actions;
    int rc = posix_spawn_file_actions_init(&actions);
    if (rc) return;
    rc = posix_spawn_file_actions_adddup2(&actions, STDOUT_FILENO, STDERR_FILENO);
    pid_t pid;
    if (!rc) rc = posix_spawn(&pid, args[0], &actions, NULL, args, env);
    posix_spawn_file_actions_destroy(&actions);
    int status = -1;
    if (!rc) {
        pid_t child;
        do { child = waitpid(pid, &status, 0); } while (child < 0 && errno == EINTR);
        if (child != pid) rc = errno;
    }
    printf("qa open %s spawn=%d status=%d\n", identifier, rc, status);
}
#endif
#endif

static const char *text(NSString *s) { return s ? s.UTF8String : "-"; }

// NSURL reads link metadata, while NSBundle follows links. Only use a
// directory URL that still names the expected bundle on the same volume.
static BOOL bundle_directory(NSString *path, const struct stat *expected) {
    struct stat info;
    return path.length && !lstat(path.fileSystemRepresentation, &info) &&
        S_ISDIR(info.st_mode) && info.st_dev == expected->st_dev &&
        info.st_ino == expected->st_ino;
}

#if defined(MINE_CHECK_WORKSPACE) || !defined(MINE_BUNDLE_FILES)
static void print_error(NSError *error) {
    for (int level = 0; error && level < 6; ++level) {
        NSDictionary *info = error.userInfo;
        printf("error %s %ld reason=%s message=%s\n", text(error.domain), (long)error.code,
               text(error.localizedFailureReason), text(error.localizedDescription));
        printf("function=%s line=%s detail=%s keys=%s\n", text([info[@"_LSFunction"] description]),
               text([info[@"_LSLine"] description]), text([info[@"_LSErrorMessage"] description]),
               text([info.allKeys componentsJoinedByString:@","]));
        error = info[NSUnderlyingErrorKey];
    }
}

static int request_open(NSURL *url) {
    __block NSInteger result = -1;
    NSWorkspaceOpenConfiguration *conf = NSWorkspaceOpenConfiguration.configuration;
#ifdef MINE_CHECK_APP_OPEN
    conf.activates = NO;
    conf.promptsUserIfNeeded = NO;
    CFBundleRef cf = CFBundleCreate(kCFAllocatorDefault, (__bridge CFURLRef)url);
    NSURL *binary = cf ? CFBridgingRelease(CFBundleCopyExecutableURL(cf)) : nil;
    NSBundle *bundle = [NSBundle bundleWithURL:url];
    NSURL *other = bundle.executableURL;
    struct stat a, b;
    BOOL same = binary.fileSystemRepresentation && other.fileSystemRepresentation &&
        !stat(binary.fileSystemRepresentation, &a) && !stat(other.fileSystemRepresentation, &b) &&
        a.st_dev == b.st_dev && a.st_ino == b.st_ino;
    printf("workspace binary id=%s plist=%s cf=%s same=%d executable=%d\n",
           text(bundle.bundleIdentifier), text(bundle.infoDictionary[@"CFBundleExecutable"]),
           text(binary.path), same, same && S_ISREG(a.st_mode) && !access(binary.fileSystemRepresentation, X_OK));
    if (cf) CFRelease(cf);
    const double start = NSProcessInfo.processInfo.systemUptime;
#endif
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:conf
        completionHandler:^(NSRunningApplication *app, NSError *error) {
#ifdef MINE_CHECK_APP_OPEN
            printf("workspace elapsed_ms=%.1f\n", (NSProcessInfo.processInfo.systemUptime - start) * 1000);
#endif
            printf("launch pid=%d id=%s\n", app.processIdentifier, text(app.bundleIdentifier));
            print_error(error);
            @synchronized(conf) { result = app.processIdentifier > 0 && !error ? 0 : 1; }
        }];
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:15];
    while (limit.timeIntervalSinceNow > 0) {
        @synchronized(conf) { if (result >= 0) return (int)result; }
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    }
    puts("launch timed out");
    return 2;
}
#endif

#ifdef MINE_BUNDLE_FILES
#ifdef MINE_CHECK_WORKSPACE
#include "connection_probe.h"
#ifdef MINE_CHECK_APP_ABI
#include "app_url_check.h"
// A registry result can name a mounted volume while Finder uses an alias.
// Compare directory, executable and identifier before asking the workspace
// to handle another URL. A timeout may still deliver a late launch.
static BOOL same_item(NSURL *a, NSURL *b, BOOL directory) {
    struct stat x, y;
    if (!a.isFileURL || !b.isFileURL || !a.fileSystemRepresentation || !b.fileSystemRepresentation ||
        stat(a.fileSystemRepresentation, &x) || stat(b.fileSystemRepresentation, &y)) return NO;
    return x.st_dev == y.st_dev && x.st_ino == y.st_ino &&
           (directory ? S_ISDIR(x.st_mode) : S_ISREG(x.st_mode));
}

static int compare_workspace_urls(NSURL *registeredURL, NSString *identifier, NSString *path) {
    NSURL *alias = [NSURL fileURLWithPath:path isDirectory:YES];
    NSURL *reference = registeredURL.fileReferenceURL;
    NSURL *resolved = reference.filePathURL;
    NSBundle *bundle = [NSBundle bundleWithURL:registeredURL];
    NSURL *binary = bundle.executableURL;
    int result = 1;
    for (NSString *kind in @[@"registered", @"public", @"reference"]) {
        BOOL fileID = [kind isEqualToString:@"reference"];
        NSURL *target = fileID ? reference : [kind isEqualToString:@"public"] ? alias : registeredURL;
        NSURL *actual = fileID ? resolved : target;
        NSBundle *other = actual ? [NSBundle bundleWithURL:actual] : nil;
        BOOL valid = (!fileID || reference.isFileReferenceURL) &&
                     same_item(registeredURL, actual, YES) &&
                     [other.bundleIdentifier isEqualToString:identifier] &&
                     same_item(binary, other.executableURL, NO) && !access(binary.fileSystemRepresentation, X_OK);
        printf("workspace candidate id=%s form=%s valid=%d reference=%d\n",
               text(identifier), text(kind), valid, target.isFileReferenceURL);
        if (!valid) continue;
        if ([kind isEqualToString:@"public"] && [registeredURL.path isEqualToString:alias.path]) continue;
        if (result != 1) continue;
        result = request_open(target);
        printf("workspace attempt id=%s form=%s status=%d\n", text(identifier), text(kind), result);
    }
    return result;
}
#endif
#endif
#endif

#if defined(MINE_CHECK_WORKSPACE) || !defined(MINE_BUNDLE_FILES)
static void observe_store(void) {
    SCDynamicStoreRef store = SCDynamicStoreCreate(NULL, CFSTR("dev.mine.qa.link"), NULL, NULL);
    if (!store) { puts("network store unavailable"); return; }
    NSDictionary *global = CFBridgingRelease(SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/IPv4")));
    NSDictionary *dns = CFBridgingRelease(SCDynamicStoreCopyValue(store, CFSTR("State:/Network/Global/DNS")));
    NSString *service = global[@"PrimaryService"];
    NSDictionary *active = nil;
    if ([service isKindOfClass:NSString.class] && service.length) {
        NSString *key = [NSString stringWithFormat:@"State:/Network/Service/%@/DNS", service];
        active = CFBridgingRelease(SCDynamicStoreCopyValue(store, (__bridge CFStringRef)key));
    }
    printf("network store primary=%s global_dns=%lu service_dns=%lu\n", text(global[@"PrimaryInterface"]),
           (unsigned long)[dns[@"ServerAddresses"] count], (unsigned long)[active[@"ServerAddresses"] count]);
    CFRelease(store);
}
// The completion block alone cannot separate a slow TLS handshake from a
// stalled response. Observe the transaction without handling authentication.
static double interval_ms(NSDate *start, NSDate *end) {
    return start && end ? [end timeIntervalSinceDate:start] * 1000.0 : -1.0;
}
@interface MineTransferMetrics : NSObject <NSURLSessionTaskDelegate>
@end
@implementation MineTransferMetrics
- (void)URLSession:(NSURLSession *)session task:(NSURLSessionTask *)task
    didFinishCollectingMetrics:(NSURLSessionTaskMetrics *)metrics {
    (void)session;
    // A retry may produce more than one transaction. Avoid dumping URLs,
    // request headers, peer addresses or certificate data.
    unsigned index = 0;
    for (NSURLSessionTaskTransactionMetrics *m in metrics.transactionMetrics) {
        printf("urlsession timing %s tx=%u protocol=%s reused=%d dns_ms=%.2f"
               " connect_ms=%.2f tls_ms=%.2f wait_ms=%.2f response_ms=%.2f"
               " headers=%lld total_ms=%.2f\n",
               text(task.originalRequest.URL.host), ++index, text(m.networkProtocolName),
               m.isReusedConnection, interval_ms(m.domainLookupStartDate, m.domainLookupEndDate),
               interval_ms(m.connectStartDate, m.connectEndDate),
               interval_ms(m.secureConnectionStartDate, m.secureConnectionEndDate),
               interval_ms(m.requestEndDate, m.responseStartDate),
               interval_ms(m.responseStartDate, m.responseEndDate),
               (long long)m.countOfResponseHeaderBytesReceived, metrics.taskInterval.duration * 1000.0);
    }
}
@end
// Compare an ordinary foreground URLSession with the independent curl test.
// No user cookies, credentials, cache or response data are retained.
static int check_url_session(void) {
    observe_store();
    struct addrinfo hints = {0}, *hosts = NULL;
    hints.ai_socktype = SOCK_STREAM;
    int rc = getaddrinfo("www.apple.com", "443", &hints, &hosts);
    unsigned addresses = 0;
    for (struct addrinfo *p = hosts; p; p = p->ai_next) ++addresses;
    printf("urlsession resolver rc=%d addresses=%u\n", rc, addresses);
    if (hosts) freeaddrinfo(hosts);
    NSURLSessionConfiguration *config = NSURLSessionConfiguration.ephemeralSessionConfiguration;
    config.URLCredentialStorage = nil;
    config.HTTPCookieStorage = nil;
    config.URLCache = nil;
    config.timeoutIntervalForRequest = 10;
    config.timeoutIntervalForResource = 16;
    NSURLSession *session = [NSURLSession sessionWithConfiguration:config
                                                         delegate:[MineTransferMetrics new]
                                                    delegateQueue:nil];
    dispatch_group_t pending = dispatch_group_create();
    NSMutableArray<NSURLSessionTask *> *tasks = [NSMutableArray array];
    __block BOOL queueReady = NO;
    [session.delegateQueue addOperationWithBlock:^{
        @synchronized(session) { queueReady = YES; }
    }];
    __block int failures = 0;
    for (NSString *site in @[@"https://www.apple.com/", @"https://formulae.brew.sh/",
                             @"https://example.com/"]) {
        NSURL *url = [NSURL URLWithString:site];
        NSMutableURLRequest *request = [NSMutableURLRequest requestWithURL:url];
        request.HTTPMethod = @"HEAD";
        dispatch_group_enter(pending);
        printf("urlsession request %s\n", text(url.host));
        NSURLSessionTask *task = [session dataTaskWithRequest:request completionHandler:
            ^(NSData *data, NSURLResponse *response, NSError *error) {
                (void)data;
                NSInteger status = [response isKindOfClass:NSHTTPURLResponse.class] ?
                    ((NSHTTPURLResponse *)response).statusCode : 0;
                NSError *underlying = error.userInfo[NSUnderlyingErrorKey];
                @synchronized(session) {
                    printf("urlsession result %s http=%ld error=%s/%ld underlying=%s/%ld\n",
                           text(url.host), (long)status, text(error.domain), (long)error.code,
                           text(underlying.domain), (long)underlying.code);
                    if (error) {
                        NSNumber *reason = error.userInfo[NSURLErrorNetworkUnavailableReasonKey];
                        NSNumber *domain = underlying.userInfo[@"_kCFStreamErrorDomainKey"];
                        NSNumber *code = underlying.userInfo[@"_kCFStreamErrorCodeKey"];
                        printf("urlsession stream %s domain=%s code=%s peer=%d\n",
                               text(url.host), text(domain.stringValue), text(code.stringValue),
                               underlying.userInfo[@"NSErrorPeerAddressKey"] != nil);
                        printf("urlsession failure %s unavailable=%s keys=%s underlyingKeys=%s\n",
                               text(url.host), text(reason.stringValue),
                               text([error.userInfo.allKeys componentsJoinedByString:@","]),
                               text([underlying.userInfo.allKeys componentsJoinedByString:@","]));
                    }
                    failures += error != nil || status != 200;
                }
                dispatch_group_leave(pending);
            }];
        [tasks addObject:task];
        [task resume];
    }
    // Keep the main run loop available for Foundation and XPC completions.
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:22];
    while (dispatch_group_wait(pending, DISPATCH_TIME_NOW) && limit.timeIntervalSinceNow > 0)
        [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.05]];
    long expired = dispatch_group_wait(pending, DISPATCH_TIME_NOW);
    if (expired) {
        for (NSURLSessionTask *task in tasks) {
            printf("urlsession stalled task=%lu state=%ld sent=%lld received=%lld response=%d\n",
                   (unsigned long)task.taskIdentifier, (long)task.state, task.countOfBytesSent,
                   task.countOfBytesReceived, task.response != nil);
        }
    }
    [session invalidateAndCancel];
    @synchronized(session) {
        printf("urlsession end failures=%d timeout=%d delegate=%d\n", failures, expired != 0, queueReady);
        return expired || !queueReady ? 1 : failures;
    }
}
#endif
#ifdef MINE_BUNDLE_FILES
#ifdef MINE_CHECK_APP_ABI
static void compare_file_identity(NSString *identifier, const char *kind, NSURL *url) {
    struct stat st, byID;
    if (!url.isFileURL || !url.fileSystemRepresentation || stat(url.fileSystemRepresentation, &st)) {
        printf("identity %s %s missing\n", text(identifier), kind);
        return;
    }
    NSURL *ref = url.fileReferenceURL;
    NSURL *resolved = ref.filePathURL;
    BOOL same = resolved.isFileURL && resolved.fileSystemRepresentation &&
        !stat(resolved.fileSystemRepresentation, &byID) &&
        byID.st_dev == st.st_dev && byID.st_ino == st.st_ino;
    printf("identity %s %s uid=%u gid=%u mode=%o dev=%d ino=%llu ref=%d same=%d\n",
           text(identifier), kind, st.st_uid, st.st_gid, st.st_mode & 07777,
           st.st_dev, (unsigned long long)st.st_ino, ref.isFileReferenceURL, same);
}

// Run the same SDK calls on registered applications and unresolved ones.
// Do not force an update, change a default handler, or launch a GUI process.
static void compare_registration(NSURL *url, BOOL known) {
    NSBundle *bundle = [NSBundle bundleWithURL:url];
    compare_file_identity(bundle.bundleIdentifier, "app", url);
    compare_file_identity(bundle.bundleIdentifier, "info",
                          [url URLByAppendingPathComponent:@"Contents/Info.plist"]);
    compare_file_identity(bundle.bundleIdentifier, "exe", bundle.executableURL);
    NSError *err = nil;
    NSDictionary *attrs = [url resourceValuesForKeys:
        @[NSURLVolumeIsLocalKey, NSURLVolumeIsReadOnlyKey, NSURLVolumeIsBrowsableKey,
          NSURLVolumeSupportsPersistentIDsKey, NSURLVolumeUUIDStringKey,
          NSURLIsApplicationKey, NSURLIsPackageKey, NSURLIsExecutableKey,
          NSURLIsReadableKey, NSURLTypeIdentifierKey] error:&err];
    LSItemInfoRecord item = {};
    OSStatus status = LSCopyItemInfoForURL((__bridge CFURLRef)url, kLSRequestBasicFlagsOnly, &item);
    printf("compare path=%s id=%s known=%d type=%s arch=%s ls=%d flags=%x error=%ld\n",
           text(url.path), text(bundle.bundleIdentifier), known, text(attrs[NSURLTypeIdentifierKey]),
           text([bundle.executableArchitectures componentsJoinedByString:@","]),
           (int)status, (unsigned)item.flags, (long)err.code);
    printf("compare app=%s package=%s x=%s r=%s local=%s ro=%s browse=%s persistent=%s uuid=%s\n",
           text([attrs[NSURLIsApplicationKey] description]), text([attrs[NSURLIsPackageKey] description]),
           text([attrs[NSURLIsExecutableKey] description]), text([attrs[NSURLIsReadableKey] description]),
           text([attrs[NSURLVolumeIsLocalKey] description]), text([attrs[NSURLVolumeIsReadOnlyKey] description]),
           text([attrs[NSURLVolumeIsBrowsableKey] description]),
           text([attrs[NSURLVolumeSupportsPersistentIDsKey] description]), text(attrs[NSURLVolumeUUIDStringKey]));
    if (known) printf("compare register %s status=%d\n", text(bundle.bundleIdentifier),
                      (int)LSRegisterURL((__bridge CFURLRef)url, false));
    NSURL *volume = [url resourceValuesForKeys:@[NSURLVolumeURLKey] error:nil][NSURLVolumeURLKey];
    struct stat link, target;
    if (volume && !lstat(volume.fileSystemRepresentation, &link) &&
        !stat(volume.fileSystemRepresentation, &target))
        printf("compare mount=%s link=%d dir=%d volume=%d target=%d\n", text(volume.path),
               S_ISLNK(link.st_mode), S_ISDIR(link.st_mode), link.st_dev, target.st_dev);
}
#endif
// This runs in the test user's own launchd domain with its normal lsd.
// Match by filesystem identity because LaunchServices can return a physical
// Data or Cryptex path. Never set default handlers.
static BOOL registered(NSString *identifier, const struct stat *target, const char *phase) {
    CFErrorRef err = NULL;
    NSArray *urls = CFBridgingRelease(LSCopyApplicationURLsForBundleIdentifier(
        (__bridge CFStringRef)identifier, &err));
    BOOL found = NO;
    for (NSURL *url in urls) {
        struct stat st;
        if (url.isFileURL && !stat(url.fileSystemRepresentation, &st) &&
            st.st_dev == target->st_dev && st.st_ino == target->st_ino) {
            printf("registry match %s url=%s\n", text(identifier), text(url.path));
            found = YES;
        }
    }
    printf("registry %s %s count=%lu match=%d error=%ld\n", phase, text(identifier),
           (unsigned long)urls.count, found, err ? (long)CFErrorGetCode(err) : 0L);
    if (err) CFRelease(err);
    return found;
}

#if defined(MINE_CHECK_APP_ABI) && defined(MINE_CHECK_WORKSPACE)
static int compare_app_paths(NSString *path) {
    struct stat expected;
    if (stat(path.fileSystemRepresentation, &expected)) return 1;
    int failures = 0;
    int urlFailures = 0;
    for (NSString *name in @[path, [@"/System/Volumes/Data" stringByAppendingString:path]]) {
        struct stat st;
        NSURL *url = [NSURL fileURLWithPath:name isDirectory:YES];
        if (stat(url.fileSystemRepresentation, &st) || st.st_dev != expected.st_dev ||
            st.st_ino != expected.st_ino ||
            ![[NSBundle bundleWithURL:url].bundleIdentifier isEqualToString:@"dev.mine.abi-check"]) {
            printf("appkit identity mismatch path=%s\n", text(name));
            ++failures;
            continue;
        }
        NSURL *exe = [NSBundle bundleWithURL:url].executableURL;
        printf("appkit executable=%s accessible=%d\n", text(exe.path),
               exe && !access(exe.fileSystemRepresentation, X_OK));
        compare_registration(url, YES);
        registered(@"dev.mine.abi-check", &expected, "post-registration");
        printf("appkit request path=%s device=%d inode=%llu\n", text(name), st.st_dev,
               (unsigned long long)st.st_ino);
        int result = request_open(url);
        printf("appkit result path=%s status=%d\n", text(name), result);
        int urlError = check_app_urls(url);
        printf("appkit url errors=%d\n", urlError);
        urlFailures += urlError;
        failures += result != 0;
        if (result == 2) break;
        if (!result) sleep(2);
    }
    // Only refresh the disposable app created by this QA invocation. A
    // stale entry can otherwise outlive the previous fixture's inode.
    if (failures == 2) {
        NSURL *url = [NSURL fileURLWithPath:path isDirectory:YES];
        struct stat now;
        if (!lstat(url.fileSystemRepresentation, &now) && S_ISDIR(now.st_mode) &&
            now.st_dev == expected.st_dev && now.st_ino == expected.st_ino &&
            [[NSBundle bundleWithURL:url].bundleIdentifier isEqualToString:@"dev.mine.abi-check"]) {
            OSStatus refreshed = LSRegisterURL((__bridge CFURLRef)url, true);
            printf("appkit refresh register=%d\n", (int)refreshed);
            if (!refreshed && registered(@"dev.mine.abi-check", &expected, "refreshed")) {
                printf("appkit refresh result=%d\n", request_open(url));
            }
        }
    }
    return failures + urlFailures;
}
#endif

static int register_preview(void) {
    if (getuid() != 501 || geteuid() != 501) return 0;
    alarm(40);
    printf("registry begin %lld\n", (long long)time(NULL));
    // Let the initial CoreTypes import complete independently of the GUI.
    sleep(8);
    int errors = 0;
    for (NSString *path in @[@"/Applications/Safari.app", @"/Applications/WeChat.app",
                            @"/System/Applications/Utilities/Terminal.app"]) {
        struct stat target;
        if (stat(path.fileSystemRepresentation, &target) || !S_ISDIR(target.st_mode)) continue;
        NSBundle *bundle = [NSBundle bundleWithPath:path];
        NSString *identifier = bundle.bundleIdentifier;
        NSString *exe = bundle.executablePath;
        if (!identifier.length || !exe || access(exe.fileSystemRepresentation, X_OK)) {
            printf("registry invalid %s\n", text(path));
            ++errors;
            continue;
        }
        if (registered(identifier, &target, "before")) {
#ifdef MINE_CHECK_APP_ABI
            compare_registration([NSURL fileURLWithPath:path.stringByResolvingSymlinksInPath isDirectory:YES], YES);
#endif
            continue;
        }
        // Prefer the public URL. Some services distinguish a mounted
        // Cryptex from its Preboot backing directory.
        NSMutableOrderedSet *paths = [NSMutableOrderedSet orderedSetWithObject:path];
        NSString *resolved = path.stringByResolvingSymlinksInPath;
        NSString *preboot = @"/System/Volumes/Preboot/Cryptexes/";
        if ([resolved hasPrefix:preboot]) {
            [paths addObject:[@"/System/Cryptexes/" stringByAppendingString:
                              [resolved substringFromIndex:preboot.length]]];
        }
        [paths addObject:resolved];
        if ([resolved hasPrefix:@"/System/Cryptexes/"]) {
            [paths addObject:[preboot stringByAppendingString:
                              [resolved substringFromIndex:@"/System/Cryptexes/".length]]];
        }
        BOOL found = NO;
        NSMutableSet<NSString *> *triedReferences = [NSMutableSet set];
        for (NSString *candidate in paths) {
            struct stat st;
            if (!bundle_directory(candidate, &target)) continue;
            NSURL *url = [NSURL fileURLWithPath:candidate isDirectory:YES];
            NSError *err = nil;
            NSDictionary *attrs = [url resourceValuesForKeys:
                @[NSURLIsApplicationKey, NSURLIsPackageKey, NSURLIsDirectoryKey, NSURLVolumeURLKey]
                error:&err];
            printf("registry url=%s app=%s package=%s directory=%s volume=%s error=%ld\n",
                   text(candidate), text([attrs[NSURLIsApplicationKey] description]),
                   text([attrs[NSURLIsPackageKey] description]), text([attrs[NSURLIsDirectoryKey] description]),
                   text([attrs[NSURLVolumeURLKey] path]), (long)err.code);
            // NSURL uses lstat for the public symlink on Data. Only pass
            // actual bundle directories to the registrar.
            if (attrs[NSURLIsDirectoryKey] && ![attrs[NSURLIsDirectoryKey] boolValue]) continue;
#ifdef MINE_CHECK_APP_ABI
            compare_registration(url, NO);
#endif
            NSURL *reference = url.fileReferenceURL;
            NSURL *roundtrip = reference.filePathURL;
            BOOL same = roundtrip.isFileURL && roundtrip.fileSystemRepresentation &&
                !stat(roundtrip.fileSystemRepresentation, &st) &&
                st.st_dev == target.st_dev && st.st_ino == target.st_ino;
            printf("registry reference=%s roundtrip=%s same=%d\n", text(reference.absoluteString),
                   text(roundtrip.path), same);
            OSStatus status = LSRegisterURL((__bridge CFURLRef)url, false);
            printf("registry add %s status=%d\n", text(identifier), (int)status);
            found = registered(identifier, &target, "after");
            if (!found && same && status == paramErr && reference.isFileReferenceURL &&
                reference.absoluteString.length && ![triedReferences containsObject:reference.absoluteString] &&
                ![reference.absoluteString isEqualToString:url.absoluteString]) {
                [triedReferences addObject:reference.absoluteString];
                OSStatus byID = LSRegisterURL((__bridge CFURLRef)reference, false);
                printf("registry file-id %s status=%d\n", text(identifier), (int)byID);
                found = registered(identifier, &target, "by-id");
            }
            if (found || status != paramErr) break;
        }
        if (!found) ++errors;
    }
    printf("registry end errors=%d\n", errors);
#ifdef MINE_CHECK_WORKSPACE
#ifdef MINE_CHECK_APP_AQUA
    if (!runAquaChecks) {
        // The GUI domain can remain on-demand while its agents are loaded.
        // Ask launchd to run our own QA job, without restarting any service.
        if (errors || ![NSHomeDirectory() isEqualToString:@"/Users/mine-test"]) return 1;
        char *args[] = {"/bin/launchctl", "kickstart", "gui/501/dev.mine.desktop.workspace-test", NULL};
        char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
        for (int i = 0; i < 5; ++i) {
            sleep(2);
            pid_t pid;
            int status = -1;
            int rc = posix_spawn(&pid, args[0], NULL, NULL, args, env);
            if (!rc) {
                pid_t waited;
                do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
                if (waited != pid) rc = errno;
            }
            printf("qa Aqua request spawn=%d status=%d\n", rc, status);
            if (!rc && !status) return 0;
        }
        return 1;
    }
    puts("qa session Aqua");
#else
    puts("qa session Background");
#endif
    printf("qa phase begin desktop=%d network=%d time=%lld\n", checkDesktop, checkNetwork,
           (long long)time(NULL));
    // Both connection checks run in child processes with their own deadlines.
    alarm(90);
#endif
#ifdef MINE_CHECK_APP_OPEN
    const BOOL registeredAll = errors == 0;
#endif
#ifdef MINE_CHECK_APP_ABI
    for (int discard = 0; discard <= 1; ++discard) {
        errors += check_send_lifetime(MACH_MSG_TYPE_COPY_SEND, discard);
        errors += check_send_lifetime(MACH_MSG_TYPE_MOVE_SEND, discard);
        errors += check_send_lifetime(MACH_MSG_TYPE_MAKE_SEND, discard);
    }
    errors += check_port_handoff();
    int checks = check_sdk_app();
    printf("abi app errors=%d\n", checks);
    errors += checks;
#endif
#ifdef MINE_CHECK_APP_OPEN
    if (registeredAll && [NSHomeDirectory() isEqualToString:@"/Users/mine-test"]) {
        // Give the GUI session time to finish registering its services.
        sleep(8);
#ifdef MINE_CHECK_WORKSPACE
        if (!checkDesktop) {
            puts("qa workspace opens skipped");
        } else {
            alarm(70);
#ifdef MINE_TERMINAL_FIRST
            NSArray *order = @[@"com.apple.Terminal", @"com.apple.calculator",
                               @"com.tencent.xinWeChat", @"com.apple.Safari"];
#else
            NSArray *order = @[@"com.apple.Safari", @"com.tencent.xinWeChat",
                               @"com.apple.calculator", @"com.apple.Terminal"];
#endif
            for (NSString *identifier in order) {
#ifdef MINE_STAGGER_OPENS
                // Separate idle time after the SDK fixture from the lifetime of
                // each GUI target. Always keep a deadline on the diagnostic.
                unsigned delay = [identifier isEqual:order.firstObject] ? 105 : 65;
                alarm(delay + 70);
                printf("workspace wait id=%s seconds=%u time=%lld\n", text(identifier), delay,
                       (long long)time(NULL));
                while (delay) delay = sleep(delay);
                printf("workspace begin id=%s time=%lld\n", text(identifier), (long long)time(NULL));
#endif
                NSURL *url = [NSWorkspace.sharedWorkspace URLForApplicationWithBundleIdentifier:identifier];
                printf("workspace id=%s url=%s\n", text(identifier), text(url.path));
                if (!url || ![[NSBundle bundleWithURL:url].bundleIdentifier isEqualToString:identifier]) {
                    ++errors;
                    continue;
                }
#ifdef MINE_CHECK_APP_ABI
                NSDictionary *apps = @{@"com.apple.Safari": @"/Applications/Safari.app",
                    @"com.tencent.xinWeChat": @"/Applications/WeChat.app",
                    @"com.apple.calculator": @"/System/Applications/Calculator.app",
                    @"com.apple.Terminal": @"/System/Applications/Utilities/Terminal.app"};
                int status = compare_workspace_urls(url, identifier, apps[identifier]);
                int urlError = check_app_urls(url);
                printf("workspace url errors=%d\n", urlError);
                errors += urlError;
#else
                int status = request_open(url);
#endif
                printf("workspace result %s status=%d\n", text(identifier), status);
                errors += status != 0;
            }
        }
        if (checkNetwork) {
            alarm(30);
            errors += check_url_session();
            alarm(20);
            errors += check_connection();
        }
        printf("qa phase end errors=%d time=%lld\n", errors, (long long)time(NULL));
#else
        check_open("com.apple.Safari");
        check_open("com.tencent.xinWeChat");
        check_open("com.apple.Terminal");
#endif
    }
#endif
    return errors != 0;
}

// Read-only: isolate bundle discovery from LaunchServices and the GUI session.
int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    if (argc < 2) return 64;
#ifdef MINE_CHECK_APP_ABI
    if (argc == 2 && !strcmp(argv[1], "--port-handoff")) return port_handoff_child();
#ifdef MINE_CHECK_WORKSPACE
    if (argc == 3 && !strcmp(argv[1], "--check-url-transfer")) {
        @autoreleasepool { return receive_app_urls(argv[2]); }
    }
#endif
#endif
#ifdef MINE_CHECK_APP_AQUA
    if (argc == 2 && !strcmp(argv[1], "--workspace-aqua")) {
        @autoreleasepool {
            if (getuid() != 501 || geteuid() != 501 ||
                ![NSHomeDirectory() isEqualToString:@"/Users/mine-test"]) return 1;
            runAquaChecks = YES;
            return register_preview();
        }
    }
#endif
    if (argc == 2 && !strcmp(argv[1], "--register-preview")) {
        @autoreleasepool { return register_preview(); }
    }
    int errors = 0;
    for (int i = 1; i < argc; ++i) {
        @autoreleasepool {
            NSString *path = [NSString stringWithUTF8String:argv[i]];
            NSBundle *bundle = [NSBundle bundleWithPath:path];
            NSString *exe = bundle.executablePath;
            NSString *name = bundle.infoDictionary[@"CFBundleExecutable"];
            BOOL posix = exe && access(exe.fileSystemRepresentation, X_OK) == 0;
            BOOL found = exe && [NSFileManager.defaultManager isExecutableFileAtPath:exe];
            printf("bundlefiles path=%s resolved=%s id=%s name=%s exe=%s posix=%d foundation=%d\n",
                   argv[i], text(path.stringByResolvingSymlinksInPath), text(bundle.bundleIdentifier),
                   text(name), text(exe), posix, found);
            if (!bundle.bundleIdentifier.length || ![name isEqual:exe.lastPathComponent] ||
                !posix || !found) ++errors;
        }
    }
    return errors != 0;
}
#else
// Never resume these tasks. Exercise both cancellation callbacks without
// a live server and watch a captured object after the session is invalidated.
static int check_session_cancel(BOOL useURL) {
    NSObject *lock = [NSObject new];
    __weak NSObject *weakToken;
    __block int calls = 0;
    __block BOOL cancelled = NO;
    @autoreleasepool {
        NSURLSession *session = [NSURLSession sessionWithConfiguration:
                                  NSURLSessionConfiguration.ephemeralSessionConfiguration];
        NSURL *url = [NSURL URLWithString:@"https://example.invalid/"];
        NSObject *token = [NSObject new];
        weakToken = token;
        // Keep block literals at the call sites, just as in the normal SDK usage.
        NSURLSessionDataTask *task;
        if (useURL) {
            task = [session dataTaskWithURL:url completionHandler:
                    ^(NSData *data, NSURLResponse *response, NSError *error) {
                @synchronized(lock) {
                    ++calls;
                    cancelled = token != nil && !data.length && !response &&
                        [error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled;
                }
            }];
        } else {
            task = [session dataTaskWithRequest:[NSURLRequest requestWithURL:url] completionHandler:
                    ^(NSData *data, NSURLResponse *response, NSError *error) {
                @synchronized(lock) {
                    ++calls;
                    cancelled = token != nil && !data.length && !response &&
                        [error.domain isEqualToString:NSURLErrorDomain] && error.code == NSURLErrorCancelled;
                }
            }];
        }
        [task cancel];
        [session finishTasksAndInvalidate];
    }
    NSDate *limit = [NSDate dateWithTimeIntervalSinceNow:5];
    while (limit.timeIntervalSinceNow > 0) {
        @autoreleasepool {
            if (!weakToken) break;
            [NSRunLoop.currentRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.02]];
        }
    }
    @synchronized(lock) {
        BOOL released = weakToken == nil;
        printf("cancel url=%d calls=%d cancelled=%d released=%d\n", useURL, calls, cancelled, released);
        return calls != 1 || !cancelled || !released;
    }
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        BOOL launch = argc > 1 && !strcmp(argv[1], "--open");
        if (argc == 2 && !strcmp(argv[1], "--cancel")) {
            alarm(20);
            int errors = check_session_cancel(NO);
            return errors + check_session_cancel(YES);
        }
        if (argc == 2 && !strcmp(argv[1], "--urlsession")) {
            alarm(35);
            return check_url_session() != 0;
        }
        if (argc < 2 || (launch && argc != 3)) return 64;
        int errors = 0;
        for (int i = launch ? 2 : 1; i < argc; ++i) {
            @autoreleasepool {
                NSString *path = [NSString stringWithUTF8String:argv[i]];
                struct stat target;
                if (!path.length || stat(path.fileSystemRepresentation, &target) ||
                    !S_ISDIR(target.st_mode)) {
                    printf("bundle invalid path=%s\n", argv[i]);
                    ++errors;
                    continue;
                }
                NSString *resolved = path.stringByResolvingSymlinksInPath;
                BOOL direct = bundle_directory(path, &target);
                NSString *directory = direct ? path : resolved;
                if (!direct && !bundle_directory(directory, &target)) {
                    printf("bundle unresolved path=%s\n", argv[i]);
                    ++errors;
                    continue;
                }
                NSBundle *b = [NSBundle bundleWithPath:path];
                NSString *binary = b.executablePath;
                NSString *identifier = b.bundleIdentifier;
                printf("bundle=%s\nresolved=%s\nid=%s name=%s\nexe=%s\n", text(path),
                       text(resolved), text(identifier),
                       text(b.infoDictionary[@"CFBundleExecutable"]), text(binary));
                BOOL posix = binary.length && !access(binary.fileSystemRepresentation, X_OK);
                BOOL executable = binary.length && [NSFileManager.defaultManager isExecutableFileAtPath:binary];
                printf("posix=%d foundation=%d arch=%s\n", posix, executable,
                       text([b.executableArchitectures componentsJoinedByString:@","]));
                NSURL *url = identifier.length ?
                    [NSWorkspace.sharedWorkspace URLForApplicationWithBundleIdentifier:identifier] : nil;
                struct stat registered;
                BOOL same = url.isFileURL && url.fileSystemRepresentation &&
                    !stat(url.fileSystemRepresentation, &registered) &&
                    registered.st_dev == target.st_dev && registered.st_ino == target.st_ino;
                printf("workspace=%s\nworkspace_match=%d directory=%s\n", text(url.path), same, text(directory));
                if (![directory isEqualToString:path]) {
                    NSURL *link = [NSURL fileURLWithPath:path isDirectory:NO];
                    NSDictionary *attrs = [link resourceValuesForKeys:
                        @[NSURLIsSymbolicLinkKey, NSURLIsDirectoryKey] error:NULL];
                    printf("alias symlink=%d directory=%d\n", [attrs[NSURLIsSymbolicLinkKey] boolValue],
                           [attrs[NSURLIsDirectoryKey] boolValue]);
                }
                NSURL *root = [NSURL fileURLWithPath:directory isDirectory:YES];
                NSError *err = nil;
                NSArray *keys = @[NSURLIsApplicationKey, NSURLIsPackageKey, NSURLIsDirectoryKey,
                                   NSURLVolumeIsLocalKey, NSURLVolumeIsReadOnlyKey, NSURLVolumeURLKey];
                NSDictionary *resources = [root resourceValuesForKeys:keys error:&err];
                if (err) print_error(err);
                for (NSString *key in keys)
                    printf("%s=%s\n", text(key), text([resources[key] description]));
                BOOL valid = !err && posix && executable &&
                    [resources[NSURLIsApplicationKey] boolValue] &&
                    [resources[NSURLIsPackageKey] boolValue] && [resources[NSURLIsDirectoryKey] boolValue];
                // Explicit --open also exercises unregistered applications.
                if (launch) return valid ? request_open(root) : 1;
                if (!valid || !same) ++errors;
            }
        }
        return errors != 0;
    }
}
#endif
