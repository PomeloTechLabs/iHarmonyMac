// SPDX-License-Identifier: GPL-3.0-or-later
// Start WebKit once in the standalone Aqua session. Keep it independent
// of the desktop and its input loop. No URL, Safari profile or disk store.
#import <AppKit/AppKit.h>
#import <WebKit/WebKit.h>
#include <unistd.h>
#include "desktop_processes.h"

// Dock publishes its screen-sized compositor surface before Finder has
// fonts or icons. Wait for the backdrop's visible icon strip (not its
// wallpaper or the Apps hit target). Skip prewarming on custom layouts.
static BOOL icons_ready(void) {
    NSArray *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionOnScreenOnly,
                                                                     kCGNullWindowID));
    const NSInteger layer = CGWindowLevelForKey(kCGDockWindowLevelKey) + 1;
    for (NSDictionary *entry in windows) {
        if ([entry[(id)kCGWindowLayer] integerValue] != layer) continue;
        int pid = [entry[(id)kCGWindowOwnerPID] intValue];
        char path[PROC_PIDPATHINFO_MAXSIZE] = {};
        if (pid > 0 && proc_pidpath(pid, path, sizeof path) > 0 &&
            !strcmp(path, "/Library/mine-desktop-backdrop")) return YES;
    }
    return NO;
}

@interface MineWebStart : NSObject <WKNavigationDelegate>
@property int state;
@end

@implementation MineWebStart
- (void)webView:(WKWebView *)view didFinishNavigation:(WKNavigation *)navigation {
    self.state = 1;
}
- (void)webView:(WKWebView *)view didFailNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    self.state = -1;
}
- (void)webView:(WKWebView *)view didFailProvisionalNavigation:(WKNavigation *)navigation withError:(NSError *)error {
    self.state = -1;
}
- (void)webViewWebContentProcessDidTerminate:(WKWebView *)view {
    self.state = -2;
}
@end

int main(void) {
    if (getuid() != 501) return 0;
    @autoreleasepool {
        // Do not start the optional WebKit processes during account setup.
        // Give up on prewarming if the shell is still waiting for resources.
        for (unsigned i = 0; ; ++i) @autoreleasepool {
            sleep(i ? 1 : 5);
            MineDesktopProcesses p = mine_desktop_processes();
            if (!p.updating && p.finder && p.dock && icons_ready()) break;
            if (i == 25) return 0;
        }
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 18 * NSEC_PER_SEC),
                       dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ _exit(2); });
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        WKWebViewConfiguration *config = [WKWebViewConfiguration new];
        config.websiteDataStore = [WKWebsiteDataStore nonPersistentDataStore];
        WKWebView *view = [[WKWebView alloc] initWithFrame:NSMakeRect(0, 0, 320, 180) configuration:config];
        MineWebStart *start = [MineWebStart new];
        view.navigationDelegate = start;
        [view loadHTMLString:@"<!doctype html><p>Ready</p>" baseURL:nil];
        NSDate *deadline = [NSDate dateWithTimeIntervalSinceNow:12];
        while (!start.state && deadline.timeIntervalSinceNow > 0) @autoreleasepool {
            [NSRunLoop.mainRunLoop runUntilDate:[NSDate dateWithTimeIntervalSinceNow:.1]];
        }
        [view stopLoading];
        return start.state == 1 ? 0 : 1;
    }
}
