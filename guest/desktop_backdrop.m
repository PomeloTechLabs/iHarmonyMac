// SPDX-License-Identifier: GPL-3.0-or-later
// AppKit desktop background for the standalone Finder test session.
#import <AppKit/AppKit.h>
#import <QuartzCore/QuartzCore.h>
#include <unistd.h>
#include <time.h>
#include "icon_rep.h"
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <libproc.h>
#include <crt_externs.h>
#include <spawn.h>
#include <sys/wait.h>
#include <errno.h>
#include "mac_dock.h"
#include "desktop_processes.h"
#include "dock_window.h"

@interface MineBackdrop : NSView
@end

@implementation MineBackdrop
- (BOOL)isOpaque { return YES; }
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSRect bounds = self.bounds;
    NSGradient *sky = [[NSGradient alloc] initWithColors:@[
        [NSColor colorWithSRGBRed:.08 green:.12 blue:.42 alpha:1],
        [NSColor colorWithSRGBRed:.16 green:.45 blue:.92 alpha:1],
        [NSColor colorWithSRGBRed:.23 green:.83 blue:1 alpha:1]]];
    [sky drawInRect:bounds angle:127];
    // A static native background while the system HEIC provider is unavailable.
    const CGFloat w = NSWidth(bounds), h = NSHeight(bounds);
    for (int i = 0; i < 3; i++) {
        NSBezierPath *wave = [NSBezierPath bezierPath];
        [wave moveToPoint:NSMakePoint(0, h * (.53 - .14*i))];
        [wave curveToPoint:NSMakePoint(w, h * (.84 - .24*i))
             controlPoint1:NSMakePoint(w * .45, h * (.03 + .12*i))
             controlPoint2:NSMakePoint(w * .69, h * (.90 - .24*i))];
        [wave lineToPoint:NSMakePoint(w, 0)];
        [wave lineToPoint:NSZeroPoint];
        [wave closePath];
        NSGradient *sea = [[NSGradient alloc] initWithColors:@[
            [NSColor colorWithSRGBRed:.07 green:.10 blue:.34 alpha:1],
            [NSColor colorWithSRGBRed:.12 green:.34 blue:.89 alpha:1],
            [NSColor colorWithSRGBRed:.43 green:.91 blue:1 alpha:1]]];
        [sea drawInBezierPath:wave angle:i == 1 ? 52 : 134];
    }
}
@end

// Use the Mac's own ICNS representations on the preview volume.
static NSArray *file_version(NSString *path) {
    struct stat info;
    if (stat(path.fileSystemRepresentation, &info) || !S_ISREG(info.st_mode)) return nil;
    return @[@(info.st_dev), @(info.st_ino), @(info.st_size),
             @(info.st_mtimespec.tv_sec), @(info.st_mtimespec.tv_nsec)];
}

static NSDictionary *cached_plist(NSString *path) {
    static NSCache *cache;
    if (!cache) {
        cache = [NSCache new];
        cache.countLimit = 128;
    }
    NSArray *stamp = file_version(path);
    if (!stamp) return nil;
    NSArray *entry = [cache objectForKey:path];
    if ([stamp isEqual:entry.firstObject]) return entry.lastObject;
    NSDictionary *prefs = [NSDictionary dictionaryWithContentsOfFile:path];
    if (prefs) [cache setObject:@[stamp, prefs] forKey:path];
    return prefs;
}

static NSDictionary *preferences(NSString *name) {
    return cached_plist([NSHomeDirectory() stringByAppendingPathComponent:
        [NSString stringWithFormat:@"Library/Preferences/com.apple.%@.plist", name]]);
}

static BOOL icon_missing(NSImage *native);
static unsigned iconHits, iconDecodes, iconFallbacks;

static NSImage *icon_at(NSString *path, unsigned pixels) {
    static NSCache *icons;
    if (!icons) {
        icons = [NSCache new];
        icons.countLimit = 128;
        icons.totalCostLimit = 12 * 1024 * 1024;
    }
    NSArray *stamp = file_version(path);
    if (!stamp) return nil;
    NSArray *key = @[path, stamp, @(pixels), NSApp.effectiveAppearance.name ?: @""];
    NSImage *icon = [icons objectForKey:key];
    if (icon) {
        ++iconHits;
        return icon;
    }
    NSData *file = [NSData dataWithContentsOfFile:path];
    if (!file.length) return nil;
    MineIconRep candidates[16];
    size_t count = mine_icon_reps(file.bytes, file.length, pixels, candidates, 16);
    NSBitmapImageRep *rep = nil;
    for (size_t i = 0; i < count; ++i) {
        MineIconRep png = candidates[i];
        NSData *data = [file subdataWithRange:NSMakeRange(png.offset, png.length)];
        NSBitmapImageRep *bitmap = [NSBitmapImageRep imageRepWithData:data];
        if (bitmap.pixelsWide != png.pixels || bitmap.pixelsHigh != png.pixels) continue;
        NSImage *candidate = [[NSImage alloc] initWithSize:NSMakeSize(png.pixels, png.pixels)];
        [candidate addRepresentation:bitmap];
        if (icon_missing(candidate)) continue;
        rep = bitmap;
        icon = candidate;
        break;
    }
    if (!icon) {
        // A file with only blank PNGs must not poison the cache. Let
        // app_icon try a named asset or an alternate provider instead.
        if (count) return nil;
        icon = [[NSImage alloc] initWithData:file];
        if (icon_missing(icon)) return nil;
    }
    // A full-bleed application artwork needs the same inset as a composed
    // Dock icon. Leave transparent, irregular and volume artwork untouched.
    if (rep && [path containsString:@".app/Contents/"]) {
        NSInteger x = rep.pixelsWide - 1, y = rep.pixelsHigh - 1;
        if (x > 0 && x == y && (!rep.hasAlpha ||
            ([rep colorAtX:0 y:0].alphaComponent > .98 && [rep colorAtX:x y:0].alphaComponent > .98 &&
             [rep colorAtX:0 y:y].alphaComponent > .98 && [rep colorAtX:x y:y].alphaComponent > .98))) {
            NSImage *source = icon;
            icon = [NSImage imageWithSize:NSMakeSize(128,128) flipped:NO drawingHandler:^BOOL(NSRect bounds) {
                NSRect inner = NSInsetRect(bounds, 11, 11);
                [[NSBezierPath bezierPathWithRoundedRect:inner xRadius:24 yRadius:24] addClip];
                [source drawInRect:inner];
                return YES;
            }];
        }
    }
    ++iconDecodes;
    NSUInteger edge = rep ? (NSUInteger)rep.pixelsWide : 512;
    [icons setObject:icon forKey:key cost:edge * edge * 4];
    return icon;
}

static NSImage *app_icon(NSURL *url, unsigned pixels) {
    NSString *app = url.path.stringByStandardizingPath;
    if (!url.isFileURL || ![app.pathExtension isEqual:@"app"] ||
        (![app hasPrefix:@"/System/Applications/"] && ![app hasPrefix:@"/Applications/"] &&
         ![app hasPrefix:[NSHomeDirectory() stringByAppendingString:@"/Applications/"]] &&
         ![app hasPrefix:@"/System/Library/CoreServices/"] &&
         ![app hasPrefix:@"/System/Cryptexes/App/System/Applications/"] &&
         ![app hasPrefix:@"/System/Volumes/Preboot/Cryptexes/App/System/Applications/"])) return nil;
    NSString *contents = [app stringByAppendingPathComponent:@"Contents"];
    NSDictionary *info = cached_plist([contents stringByAppendingPathComponent:@"Info.plist"]);
    for (NSString *key in @[@"CFBundleIconFile", @"CFBundleIconName"]) {
        NSString *name = info[key];
        if (![name isKindOfClass:NSString.class] || !name.length || ![name isEqual:name.lastPathComponent]) continue;
        NSString *filename = name.pathExtension.length ? name : [name stringByAppendingPathExtension:@"icns"];
        NSImage *image = icon_at([[contents stringByAppendingPathComponent:@"Resources"] stringByAppendingPathComponent:filename], pixels);
        if (image) return image;
        if ([key isEqual:@"CFBundleIconName"]) {
            image = [[NSBundle bundleWithURL:url] imageForResource:name];
            if (!icon_missing(image)) return image;
        }
    }
    return nil;
}

static BOOL icon_missing(NSImage *native) {
    if (!native) return YES;
    enum { sample = 16 };
    NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
        pixelsWide:sample pixelsHigh:sample bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:sample * 4 bitsPerPixel:32];
    NSGraphicsContext *context = [NSGraphicsContext graphicsContextWithBitmapImageRep:bitmap];
    if (!context || !bitmap.bitmapData) return NO;
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = context;
    [native drawInRect:NSMakeRect(0, 0, sample, sample) fromRect:NSZeroRect
        operation:NSCompositingOperationCopy fraction:1];
    [NSGraphicsContext restoreGraphicsState];
    for (NSInteger y = 4; y < sample - 4; ++y) {
        for (NSInteger x = 4; x < sample - 4; ++x) {
            const unsigned char *pixel = bitmap.bitmapData + y * bitmap.bytesPerRow + x * 4;
            if (pixel[3] >= 24) return NO;
        }
    }
    return YES;
}

static BOOL icon_placeholder(NSImage *native, BOOL rejectMask) {
    if (!native) return YES;
    enum { sample = 16 };
    NSBitmapImageRep *bitmap = [[NSBitmapImageRep alloc] initWithBitmapDataPlanes:NULL
        pixelsWide:sample pixelsHigh:sample bitsPerSample:8 samplesPerPixel:4 hasAlpha:YES isPlanar:NO
        colorSpaceName:NSDeviceRGBColorSpace bytesPerRow:sample * 4 bitsPerPixel:32];
    NSGraphicsContext *context = [NSGraphicsContext graphicsContextWithBitmapImageRep:bitmap];
    if (!context || !bitmap.bitmapData) return NO;
    [NSGraphicsContext saveGraphicsState];
    NSGraphicsContext.currentContext = context;
    [native drawInRect:NSMakeRect(0, 0, sample, sample) fromRect:NSZeroRect
        operation:NSCompositingOperationCopy fraction:1];
    [NSGraphicsContext restoreGraphicsState];
    int opaque = 0, maxChroma = 0, minLum = 255, maxLum = 0;
    unsigned tones = 0;
    for (NSInteger y = 4; y < sample - 4; ++y) {
        for (NSInteger x = 4; x < sample - 4; ++x) {
            const unsigned char *p = bitmap.bitmapData + y * bitmap.bytesPerRow + x * 4;
            if (p[3] < 24) continue;
            opaque++;
            int hi = MAX(p[0], MAX(p[1], p[2]));
            int lo = MIN(p[0], MIN(p[1], p[2]));
            int chroma = hi - lo;
            int lum = (p[0] + p[1] + p[2]) / 3;
            tones |= 1u << (lum / 8);
            if (chroma > maxChroma) maxChroma = chroma;
            if (lum < minLum) minLum = lum;
            if (lum > maxLum) maxLum = lum;
        }
    }
    if (!opaque) return YES;
    return maxChroma < 12 && ((maxLum - minLum) < 32 ||
                             (rejectMask && __builtin_popcount(tones) <= 6));
}

static NSString *const nativeApps = @"/System/Applications/Apps.app";

static NSImage *preview_app_icon(NSURL *url, unsigned pixels) {
    NSImage *icon = app_icon(url, pixels);
    if (!icon) {
        ++iconFallbacks;
        icon = [NSWorkspace.sharedWorkspace iconForFile:url.path];
        // Some volumes ship a transparent ICNS and IconServices returns
        // only a flat mask. Never replace usable monochrome bundle artwork.
        BOOL books = [url.path isEqual:@"/System/Applications/Books.app"];
        if (icon_placeholder(icon, books)) {
            NSImage *glyph = [NSImage imageWithSystemSymbolName:books ? @"book.fill" : @"app"
                                       accessibilityDescription:nil];
            glyph = [glyph imageWithSymbolConfiguration:
                [NSImageSymbolConfiguration configurationWithPaletteColors:@[NSColor.whiteColor]]];
            NSColor *color = books ? NSColor.systemOrangeColor : NSColor.systemGrayColor;
            icon = [NSImage imageWithSize:NSMakeSize(128,128) flipped:NO drawingHandler:^BOOL(NSRect bounds) {
                [color setFill];
                [[NSBezierPath bezierPathWithRoundedRect:NSInsetRect(bounds,11,11) xRadius:24 yRadius:24] fill];
                NSRect inner = NSInsetRect(bounds,29,36);
                [glyph drawInRect:inner];
                return YES;
            }];
        }
    }
    return [icon copy];
}

@interface MineAppsButton : NSButton
@property (copy) NSURL *applicationURL;
@property (copy) NSString *iconAppearance;
@property unsigned iconPixels;
@end

@implementation MineAppsButton
- (BOOL)acceptsFirstMouse:(NSEvent *)event { (void)event; return YES; }
@end

@interface MineAppsGrid : NSView
@end
@implementation MineAppsGrid
- (BOOL)isFlipped { return YES; }
@end

// An unbundled desktop agent defaults to its development language. Ask
// each app for the user's own localization before using the filename.
static NSString *app_title(NSBundle *bundle, NSURL *url, NSArray<NSString *> *languages) {
    NSArray *names = @[@"CFBundleDisplayName", @"CFBundleName"];
    for (NSString *key in names) {
        NSString *title = [bundle localizedStringForKey:key value:nil table:@"InfoPlist"
                                          localizations:languages];
        if (title.length && ![title isEqual:key]) return title;
    }
    for (NSString *key in names) {
        id title = [bundle objectForInfoDictionaryKey:key];
        if ([title isKindOfClass:NSString.class] && [title length]) return title;
    }
    return url.lastPathComponent.stringByDeletingPathExtension;
}

@interface MineAppsPreview : NSObject <NSWindowDelegate>
@property (strong) NSWindow *window;
@property (copy) NSArray<NSURL *> *applications;
@property NSUInteger columns;
@property CGFloat rowHeight;
@property CGFloat iconSize;
@property BOOL layingOut;
@property BOOL changingSpace;
- (void)toggle:(id)sender;
- (void)launch:(NSButton *)sender;
- (void)launchDockApp:(MineAppsButton *)sender;
- (void)openApplication:(NSURL *)url;
@end

@implementation MineAppsPreview
- (void)refreshIcons {
    if (self.layingOut || !self.applications.count || !self.rowHeight) return;
    NSScrollView *scroll = (NSScrollView *)self.window.contentView;
    // Use the clip bounds even before the window is ordered on screen.
    NSRect visible = scroll.contentView.bounds;
    CGFloat scale = self.window.backingScaleFactor;
    unsigned pixels = mine_icon_bucket(self.iconSize * scale);
    NSString *appearance = NSApp.effectiveAppearance.name ?: @"";
    unsigned loaded = 0, hits = iconHits, decodes = iconDecodes, fallback = iconFallbacks;
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    for (MineAppsButton *button in scroll.documentView.subviews) {
        if (!NSIntersectsRect(visible, button.frame)) continue;
        if (button.iconPixels != pixels || ![button.iconAppearance isEqual:appearance]) {
            button.image = preview_app_icon(button.applicationURL, pixels);
            button.iconPixels = pixels;
            button.iconAppearance = appearance;
            ++loaded;
        }
        if (button.image.size.width != self.iconSize) {
            button.image.size = NSMakeSize(self.iconSize, self.iconSize);
            button.needsDisplay = YES;
        }
    }
    if (loaded) {
        printf("preview Apps icons loaded=%u bucket=%u hits=%u decoded=%u fallback=%u ms=%.1f\n",
               loaded, pixels, iconHits-hits, iconDecodes-decodes, iconFallbacks-fallback,
               (clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start)/1e6);
        fflush(stdout);
    }
}

- (void)clipDidScroll:(NSNotification *)note {
    (void)note;
    [self refreshIcons];
}

- (void)windowDidChangeBackingProperties:(NSNotification *)note {
    if (note.object == self.window) [self refreshIcons];
}

- (void)layoutGrid {
    NSScrollView *scroll = (NSScrollView *)self.window.contentView;
    NSView *document = scroll.documentView;
    NSSize size = scroll.contentSize;
    if (!document || size.width < 1 || size.height < 1) return;
    MineAppsLayout layout = mine_apps_layout(size.width, size.height, self.applications.count);
    CGFloat y = MAX(0, NSMinY(scroll.contentView.bounds));
    // Preserve the first visible app when a resize changes the column count.
    if (self.rowHeight > 0 && self.columns != layout.columns) {
        NSUInteger first = (NSUInteger)floor(y / self.rowHeight) * self.columns;
        y = (first / layout.columns) * layout.row;
    }
    self.columns = layout.columns;
    self.iconSize = round(layout.icon);
    self.layingOut = YES;
    self.rowHeight = layout.row;
    document.frame = NSMakeRect(0, 0, size.width, layout.height);
    if (!self.applications.count) {
        document.subviews.firstObject.frame = NSMakeRect(16, 16, size.width-32, 24);
        self.layingOut = NO;
        return;
    }
    for (NSButton *button in document.subviews) {
        NSUInteger i = (NSUInteger)button.tag;
        CGFloat x = (i % layout.columns) * layout.cell;
        CGFloat next = x + layout.cell;
        button.frame = NSMakeRect(round(x)+4, round(layout.top + (i / layout.columns) * layout.row),
                                  round(next) - round(x) - 8, floor(layout.row) - 6);
        button.font = [NSFont systemFontOfSize:self.iconSize >= 72 ? 16 : 13];
    }
    [scroll.contentView scrollToPoint:NSMakePoint(0, MIN(y, layout.height-size.height))];
    [scroll reflectScrolledClipView:scroll.contentView];
    self.layingOut = NO;
    [self refreshIcons];
}

- (void)windowDidResize:(NSNotification *)note {
    if (note.object == self.window) [self layoutGrid];
}

- (void)windowWillEnterFullScreen:(NSNotification *)note {
    if (note.object == self.window) self.changingSpace = YES;
}
- (void)windowWillExitFullScreen:(NSNotification *)note {
    if (note.object == self.window) self.changingSpace = YES;
}
- (void)windowDidEnterFullScreen:(NSNotification *)note {
    if (note.object == self.window) self.changingSpace = NO;
}
- (void)windowDidExitFullScreen:(NSNotification *)note {
    if (note.object == self.window) self.changingSpace = NO;
}
- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    if (window == self.window) self.changingSpace = NO;
}
- (void)windowDidFailToExitFullScreen:(NSWindow *)window {
    if (window == self.window) self.changingSpace = NO;
}
- (void)windowWillClose:(NSNotification *)note {
    if (note.object != self.window) return;
    self.changingSpace = NO;
    [NSNotificationCenter.defaultCenter removeObserver:self name:NSViewBoundsDidChangeNotification
        object:((NSScrollView *)self.window.contentView).contentView];
    self.window = nil;
    self.applications = nil;
}

- (void)toggle:(id)sender {
    (void)sender;
    if (self.window.visible) {
        [self.window close];
        self.window = nil;
        return;
    }
    if (self.window) {
        [self.window close];
        self.window = nil;
    }

    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    NSMutableDictionary<NSString *, NSURL *> *bundles = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSURL *, NSString *> *titles = [NSMutableDictionary dictionary];
    NSFileManager *files = NSFileManager.defaultManager;
    NSArray<NSString *> *languages = NSLocale.preferredLanguages;
    for (NSString *root in @[@"/Applications", @"/System/Applications",
                             @"/System/Applications/Utilities",
                             [NSHomeDirectory() stringByAppendingPathComponent:@"Applications"]]) {
        NSError *error;
        NSArray<NSURL *> *entries = [files contentsOfDirectoryAtURL:[NSURL fileURLWithPath:root isDirectory:YES]
            includingPropertiesForKeys:nil options:NSDirectoryEnumerationSkipsHiddenFiles error:&error];
        if (!entries && error.code != NSFileReadNoSuchFileError)
            NSLog(@"Mine Apps preview: directory %@: %@", root, error.localizedDescription);
        for (NSURL *url in entries) {
            if ([url.pathExtension caseInsensitiveCompare:@"app"] != NSOrderedSame || [url.path isEqual:nativeApps]) continue;
            NSBundle *bundle = [NSBundle bundleWithURL:url];
            if (!bundle.executableURL || ![bundle.infoDictionary[@"CFBundlePackageType"] isEqual:@"APPL"] ||
                [bundle.infoDictionary[@"LSBackgroundOnly"] boolValue] || [bundle.infoDictionary[@"LSUIElement"] boolValue]) continue;
            NSString *key = bundle.bundleIdentifier ?: url.path;
            if (bundles[key]) continue;
            bundles[key] = url;
            titles[url] = app_title(bundle, url, languages);
        }
    }
    self.applications = [bundles.allValues sortedArrayUsingComparator:^NSComparisonResult(NSURL *left, NSURL *right) {
        NSComparisonResult title = [titles[left] localizedStandardCompare:titles[right]];
        return title == NSOrderedSame ? [left.path compare:right.path] : title;
    }];

    NSRect available = NSScreen.mainScreen.visibleFrame;
    CGFloat width = MIN(660, NSWidth(available) - 32), height = MIN(480, NSHeight(available) - 52);
    NSScrollView *scroll = [[NSScrollView alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    scroll.hasVerticalScroller = YES;
    MineAppsGrid *document = [[MineAppsGrid alloc] initWithFrame:NSMakeRect(0, 0, width, height)];
    for (NSUInteger i = 0; i < self.applications.count; i++) {
        NSURL *url = self.applications[i];
        MineAppsButton *button = [[MineAppsButton alloc] initWithFrame:NSZeroRect];
        button.title = titles[url];
        button.toolTip = titles[url];
        button.applicationURL = url;
        button.imagePosition = NSImageAbove;
        button.imageScaling = NSImageScaleProportionallyDown;
        button.bordered = NO;
        button.lineBreakMode = NSLineBreakByTruncatingTail;
        button.tag = (NSInteger)i;
        button.target = self;
        button.action = @selector(launch:);
        [document addSubview:button];
    }
    BOOL chinese = [languages.firstObject hasPrefix:@"zh"];
    if (!self.applications.count) {
        NSTextField *empty = [NSTextField labelWithString:chinese ? @"未找到应用程序" : @"No applications found"];
        [document addSubview:empty];
    }
    scroll.documentView = document;
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, width, height)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable | NSWindowStyleMaskResizable
        backing:NSBackingStoreBuffered defer:NO];
    self.window.releasedWhenClosed = NO;
    self.window.collectionBehavior = NSWindowCollectionBehaviorFullScreenPrimary;
    self.window.contentMinSize = NSMakeSize(MIN(340,width), MIN(220,height));
    self.window.title = chinese ? @"应用程序" : @"Apps";
    self.window.contentView = scroll;
    self.window.delegate = self;
    self.columns = 0;
    self.rowHeight = 0;
    scroll.contentView.postsBoundsChangedNotifications = YES;
    [NSNotificationCenter.defaultCenter addObserver:self selector:@selector(clipDidScroll:)
        name:NSViewBoundsDidChangeNotification object:scroll.contentView];
    [self layoutGrid];
    [self.window center];
    [NSApp activateIgnoringOtherApps:YES];
    [self.window makeKeyAndOrderFront:nil];
    printf("preview Apps opened %lu entries prepare_ms=%.1f\n", (unsigned long)self.applications.count,
           (clock_gettime_nsec_np(CLOCK_UPTIME_RAW)-start)/1e6);
    fflush(stdout);
}

- (void)launch:(NSButton *)sender {
    NSWindow *grid = self.window;
    if (!grid || sender.window != grid || sender.tag < 0 ||
        (NSUInteger)sender.tag >= self.applications.count) return;
    // Keep the selection alive when windowWillClose releases the list.
    // LaunchServices may wait for a stalled app for 30 seconds. Leave the
    // full-screen Space before submitting the request, not in its reply.
    NSURL *url = self.applications[(NSUInteger)sender.tag];
    [grid close];
    [self openApplication:url];
}

- (void)launchDockApp:(MineAppsButton *)sender {
    [self openApplication:sender.applicationURL];
}

- (void)openApplication:(NSURL *)url {
    NSWorkspaceOpenConfiguration *configuration = [NSWorkspaceOpenConfiguration configuration];
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:configuration
        completionHandler:^(NSRunningApplication *app, NSError *error) {
            (void)app;
            if (!error) return;
            dispatch_async(dispatch_get_main_queue(), ^{
                NSAlert *alert = [NSAlert alertWithError:error];
                if (self.window.visible) [alert beginSheetModalForWindow:self.window completionHandler:nil];
                else {
                    [NSApp activateIgnoringOtherApps:YES];
                    [alert runModal];
                }
            });
        }];
}
@end

// Finder accepts the label, but misses clicks on an unselected empty icon.
// Use an icon-sized nonactivating panel only over the missing image.
@interface MineVolumePanel : NSPanel
@property (copy) NSString *path;
@property NSTimeInterval previousDown;
@end

@implementation MineVolumePanel
- (void)sendEvent:(NSEvent *)event {
    if (event.type != NSEventTypeLeftMouseDown) {
        [super sendEvent:event];
        return;
    }
    // Absolute virtual HID reports can have clickCount == 0 for both taps.
    // Keep the fallback per icon so a tap on each volume cannot form a pair.
    NSTimeInterval now = NSProcessInfo.processInfo.systemUptime;
    NSTimeInterval interval = NSEvent.doubleClickInterval;
    if (interval <= 0) interval = .5;
    BOOL pair = event.clickCount == 2 || (event.clickCount == 0 && self.previousDown > 0 &&
                                         now - self.previousDown <= interval);
    self.previousDown = !pair && event.clickCount == 0 ? now : 0;
    if (!pair) return;
    NSWorkspace *workspace = NSWorkspace.sharedWorkspace;
    BOOL opened = [workspace selectFile:nil inFileViewerRootedAtPath:self.path];
    if (!opened && ![self.path isEqual:@"/System/Volumes/Data"]) {
        opened = [workspace openURL:[NSURL fileURLWithPath:self.path isDirectory:YES]];
    } else if (!opened) {
        // The Data mount is hidden in LaunchServices. Ask Finder to reveal
        // its existing Users directory in the mount instead of launching it.
        NSString *child = [self.path stringByAppendingPathComponent:@"Users"];
        opened = [workspace selectFile:child inFileViewerRootedAtPath:self.path];
        if (!opened) {
            [workspace activateFileViewerSelectingURLs:@[[NSURL fileURLWithPath:child isDirectory:YES]]];
        }
    }
    static int notes;
    if (notes++ < 8) {
        printf("volume %s open %d\n", self.path.UTF8String, opened);
        fflush(stdout);
    }
}
@end

static NSWindow *image_window(NSRect frame, NSInteger level, NSString *volumePath) {
    NSPanel *window = [(volumePath ? [MineVolumePanel alloc] : [NSPanel alloc])
        initWithContentRect:frame styleMask:NSWindowStyleMaskNonactivatingPanel backing:NSBackingStoreBuffered defer:NO];
    if (volumePath) ((MineVolumePanel *)window).path = volumePath;
    window.hidesOnDeactivate = NO;
    window.animationBehavior = NSWindowAnimationBehaviorNone;
    window.movable = NO;
    window.opaque = NO;
    window.backgroundColor = NSColor.clearColor;
    window.hasShadow = NO;
    window.ignoresMouseEvents = !volumePath;
    window.collectionBehavior = NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle |
                                NSWindowCollectionBehaviorCanJoinAllSpaces;
    window.level = level;
    return window;
}

static void add_icon(NSWindow *window, NSImage *image, NSRect frame) {
    if (!image) return;
    NSImageView *view = [[NSImageView alloc] initWithFrame:frame];
    view.image = image;
    view.imageScaling = NSImageScaleProportionallyUpOrDown;
    [window.contentView addSubview:view];
}

// Dock can provide a live Terminal thumbnail and an empty Finder slot in
// the very same strip. Give both a window outline without capturing any
// screen contents or hiding a preview that appears later.
@interface MineMiniatureOutline : NSView
@end
@implementation MineMiniatureOutline
- (void)drawRect:(NSRect)dirty {
    (void)dirty;
    NSRect r = NSInsetRect(self.bounds, .75, .75);
    CGFloat radius = MIN(3, NSHeight(r) * .10);
    NSBezierPath *rim = [NSBezierPath bezierPathWithRoundedRect:r xRadius:radius yRadius:radius];
    [[NSColor colorWithWhite:0 alpha:.32] setStroke];
    rim.lineWidth = 1.5;
    [rim stroke];
    [[NSColor colorWithWhite:1 alpha:.84] setStroke];
    rim.lineWidth = .85;
    [rim stroke];
    [rim addClip];
    CGFloat bar = MIN(6, round(NSHeight(r) * .19));
    [[NSColor colorWithWhite:1 alpha:.12] setFill];
    NSRectFillUsingOperation(r, NSCompositingOperationSourceOver);
    [[NSColor colorWithWhite:1 alpha:.60] setFill];
    NSRectFillUsingOperation(NSMakeRect(NSMinX(r), NSMaxY(r)-bar, NSWidth(r), bar),
                             NSCompositingOperationSourceOver);
    if (bar >= 4) {
        [[NSColor colorWithWhite:.12 alpha:.62] setFill];
        CGFloat dot = round(bar/3);
        for (int i=0; i<3; ++i)
            [[NSBezierPath bezierPathWithOvalInRect:NSMakeRect(3+i*(dot+1),
                NSMaxY(r)-(bar+dot)/2, dot, dot)] fill];
    }
}
@end

// Finder may restore a window before the menu bar has a foreground owner.
// Only request activation during initial login and never over another app.
static void start_finder_menu(NSArray *windows) {
    // A restored window can be visible for seconds before it can accept
    // activation. Only hand off to the frontmost Finder window at login.
    // Never take focus back once a normal application is active.
    static uint64_t started, next;
    static unsigned requests;
    static BOOL finished;
    if (finished) return;
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1000000;
    if (!started) { started = now; next = now + 500; }
    if (now < started || now - started > 35000 || requests >= 4) { finished = YES; return; }
    if (now < next || NSEvent.pressedMouseButtons) return;
    next = now + 1000;
    for (NSDictionary *win in windows) {
        if (![win[(id)kCGWindowIsOnscreen] boolValue]) continue;
        if ([win[(id)kCGWindowLayer] intValue] != 0) continue;
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)win[(id)kCGWindowBounds], &bounds)
            || CGRectGetWidth(bounds) < 80 || CGRectGetHeight(bounds) < 60) continue;
        int pid = [win[(id)kCGWindowOwnerPID] intValue];
        char name[256] = {};
        proc_name(pid, name, sizeof name);
        if (strcmp(name, "Finder") && ![win[(id)kCGWindowOwnerName] isEqual:@"Finder"]) {
            if ([NSRunningApplication runningApplicationWithProcessIdentifier:pid].activationPolicy ==
                NSApplicationActivationPolicyRegular) finished = YES;
            return;
        }
        NSRunningApplication *finder = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        if (finder.active) { finished = YES; return; }
        NSRunningApplication *front = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (front && front.processIdentifier != pid && front.activationPolicy == NSApplicationActivationPolicyRegular) {
            finished = YES;
            return;
        }
        if (finder && !finder.finishedLaunching) return;
        ++requests;
        BOOL activated = NO;
        if (finder) {
            [NSApp yieldActivationToApplication:finder];
            activated = [finder activateFromApplication:NSRunningApplication.currentApplication options:0];
            if (!activated) activated = [finder activateWithOptions:0];
        }
        if (!activated && requests >= 2) {
            activated = [NSWorkspace.sharedWorkspace selectFile:nil inFileViewerRootedAtPath:@"/"];
            finished = YES;
        }
        printf("desktop Finder pid %d activate %d\n", pid, activated);
        fflush(stdout);
        break;
    }
}

// A launching application can have a Dock slot before either a window or
// a runningApplications entry appears. Only consider a main executable in
// an installed app, never the temporary proxy or an embedded helper.
static NSURL *launching_application(pid_t pid, NSSet *pinned) {
    char path[PROC_PIDPATHINFO_MAXSIZE] = {};
    if (proc_pidpath(pid, path, sizeof path) <= 0) return nil;
    NSString *exe = [NSString stringWithUTF8String:path];
    if ([exe hasPrefix:@"/System/Volumes/Data/"])
        exe = [exe substringFromIndex:@"/System/Volumes/Data".length];
    if (![exe hasPrefix:@"/Applications/"] && ![exe hasPrefix:@"/System/Applications/"] &&
        ![exe hasPrefix:[NSHomeDirectory() stringByAppendingString:@"/Applications/"]] &&
        ![exe hasPrefix:@"/System/Cryptexes/App/System/Applications/"]) return nil;
    NSString *contents = exe.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
    NSString *app = contents.stringByDeletingLastPathComponent;
    if (![app.pathExtension isEqual:@"app"] || [app containsString:@".app/"] ||
        [pinned containsObject:app.lastPathComponent] ||
        ![exe.stringByDeletingLastPathComponent isEqual:[app stringByAppendingPathComponent:@"Contents/MacOS"]])
        return nil;
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
        [contents stringByAppendingPathComponent:@"Info.plist"]];
    if (![info[@"CFBundlePackageType"] isEqual:@"APPL"] ||
        ![info[@"CFBundleExecutable"] isEqual:exe.lastPathComponent] ||
        [info[@"LSUIElement"] boolValue] || [info[@"LSBackgroundOnly"] boolValue]) return nil;
    return [NSURL fileURLWithPath:app isDirectory:YES];
}

// Keep legacy tile GUIDs. Dynamic apps and Finder have no persistent GUID.
// Only a running owner can supply an app URL. Store neither path nor title.
static id miniature_owner(NSDictionary *guids, NSURL *app) {
    if (!app.isFileURL || ![app.pathExtension isEqual:@"app"]) return nil;
    NSNumber *guid = guids[app.lastPathComponent];
    if (guid) return guid;
    struct stat st;
    if (stat(app.fileSystemRepresentation, &st) || !S_ISDIR(st.st_mode) || !st.st_ino) return nil;
    MineDockApp identity = {(uint64_t)st.st_dev, st.st_ino, (uint64_t)st.st_birthtimespec.tv_sec,
                            (uint64_t)st.st_birthtimespec.tv_nsec};
    return [NSData dataWithBytes:&identity length:sizeof identity];
}

static NSArray *miniature_key(id guid, CGRect rect) {
    if (!guid) return nil;
    return @[guid, @(CGRectGetMinX(rect)), @(CGRectGetMinY(rect)),
             @(CGRectGetWidth(rect)), @(CGRectGetHeight(rect))];
}

// LaunchServices may not have published the process yet. Use the
// executable path that also validates the document owner below. No path is
// loaded from the cache, and the lookup only runs for a matching frame.
static NSArray *pending_miniature(NSArray *pending, NSDictionary *guids, NSURL *owner,
                                  pid_t pid, CGRect rect) {
    for (NSArray *key in pending) {
        if ([key[1] doubleValue] != CGRectGetMinX(rect) || [key[2] doubleValue] != CGRectGetMinY(rect) ||
            [key[3] doubleValue] != CGRectGetWidth(rect) || [key[4] doubleValue] != CGRectGetHeight(rect)) continue;
        if (!owner) {
            char path[PROC_PIDPATHINFO_MAXSIZE] = {};
            if (proc_pidpath(pid, path, sizeof path) <= 0) return nil;
            NSString *exe = [NSString stringWithUTF8String:path];
            NSString *app = exe.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent
                               .stringByDeletingLastPathComponent;
            if (!app.length) return nil;
            owner = [NSURL fileURLWithPath:app isDirectory:YES];
        }
        if ([miniature_owner(guids, owner) isEqual:key[0]]) return key;
    }
    return nil;
}

// In a running user session, Workspace may designate the windowless
// login service after a foreground exit. Never treat a visible login panel,
// a different app, or an unknown owner as an empty menu.
static BOOL windowless(NSRunningApplication *app, NSArray *windows) {
    if (app.processIdentifier <= 1 || !windows.count) return NO;
    for (NSDictionary *win in windows) {
        if ([win[(id)kCGWindowOwnerPID] intValue] == app.processIdentifier &&
            [win[(id)kCGWindowIsOnscreen] boolValue]) return NO;
    }
    return YES;
}

static BOOL vacant_menu(NSRunningApplication *app, NSArray *windows) {
    return [app.bundleIdentifier isEqual:@"com.apple.loginwindow"] && windowless(app,windows);
}

// On an empty desktop the foreground owner may also be the system's
// accessibility or input agent. Never displace a panel, including a nonzero
// layer, or extend this exception to other LSUIElement applications.
static BOOL desktop_agent(NSRunningApplication *app, NSArray *windows) {
    if (app.processIdentifier==getpid()) return !NSApp.keyWindow && !NSApp.mainWindow;
    if (vacant_menu(app,windows)) return YES;
    const char *expected;
    if ([app.bundleIdentifier isEqual:@"com.apple.AccessibilityUIServer"])
        expected="/System/Library/CoreServices/AccessibilityUIServer.app/Contents/MacOS/AccessibilityUIServer";
    else if ([app.bundleIdentifier isEqual:@"com.apple.TextInputMenuAgent"])
        expected="/System/Library/CoreServices/TextInputMenuAgent.app/Contents/MacOS/TextInputMenuAgent";
    else return NO;
    if (!windowless(app,windows)) return NO;
    char path[PROC_PIDPATHINFO_MAXSIZE]={0};
    return proc_pidpath(app.processIdentifier,path,sizeof path)>0 && !strcmp(path,expected);
}

// Finder may already own the desktop while both NSRunningApplication
// lookups return nil. Require evidence of its own visible desktop surface
// before asking Workspace for activation by URL.
static BOOL finder_desktop(NSArray *list, pid_t pid) {
    if (pid<=1) return NO;
    for (NSDictionary *win in list) {
        if ([win[(id)kCGWindowOwnerPID] intValue]==pid &&
            [win[(id)kCGWindowLayer] integerValue]<0 &&
            [win[(id)kCGWindowIsOnscreen] boolValue]) return YES;
    }
    return NO;
}

// An explicit activate event replaces the normal reopen event, which
// would ask Finder to open a folder. Verify the result independently in
// the next workspace observation. A submitted request can still fail.
static void finder_activate(pid_t pid) {
    NSURL *url=[NSURL fileURLWithPath:@"/System/Library/CoreServices/Finder.app" isDirectory:YES];
    NSWorkspaceOpenConfiguration *config=NSWorkspaceOpenConfiguration.configuration;
    config.promptsUserIfNeeded=NO;
    config.addsToRecentItems=NO;
    config.createsNewApplicationInstance=NO;
    config.allowsRunningApplicationSubstitution=NO;
    config.appleEvent=[NSAppleEventDescriptor appleEventWithEventClass:kAEMiscStandards
        eventID:kAEActivate targetDescriptor:[NSAppleEventDescriptor descriptorWithProcessIdentifier:pid]
        returnID:kAutoGenerateReturnID transactionID:kAnyTransactionID];
    if (!config.appleEvent) return;
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url configuration:config
        completionHandler:^(NSRunningApplication *app, NSError *error) {
            printf("desktop menu workspace match=%d error=%ld\n",app.processIdentifier==pid,(long)error.code);
            fflush(stdout);
        }];
}

// A login without restored windows and an exit onto an empty desktop
// both leave no document to reactivate. Only the existing Finder can
// own that menu. Never use selectFile: here (it would open a new window).
static void desktop_menu(NSArray *list, NSRunningApplication *front, int top, BOOL dockReady,
                         NSSet *spaceOwners) {
    static MineDesktopHandoff state;
    static NSRunningApplication *lastFinder;
    const uint64_t ms=clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000;
    const int pid=front.processIdentifier;
    BOOL isFinder=[front.bundleIdentifier isEqual:@"com.apple.finder"];
    int active=(pid==top || isFinder) && front.activationPolicy==NSApplicationActivationPolicyRegular
               ? pid : 0;
    // Reuse the foreground object supplied by Workspace. Reopening
    // Finder by URL after an exit may switch to another full-screen Space.
    if (isFinder && active>1) lastFinder=front;
    BOOL probe=!top && !active && dockReady && !NSEvent.pressedMouseButtons && !NSApp.modalWindow &&
               (!state.logged_in || state.owner) && state.requests<2;
    BOOL empty=probe && desktop_agent(front,list);
    const BOOL exited=empty && state.owner>1 && kill(state.owner,0)==-1 && errno==ESRCH;
    // The bundle query can omit the running Finder. Resolve the unique
    // executable in this user's session, then verify again before acting.
    // No process scan on the usual path or while a minimized owner lives.
    static uint64_t retry;
    static pid_t candidate;
    NSRunningApplication *finder=nil;
    if (!empty || (state.owner && !exited)) {
        retry=0;
        candidate=0;
    } else {
        if (!retry || ms>=retry) {
            MineAquaPids ids={0};
            mine_desktop_snapshot(getuid(),&ids);
            candidate=ids.finder;
            retry=ms+1500;
        }
        if (candidate>1) {
            if (lastFinder.processIdentifier!=candidate || lastFinder.terminated) lastFinder=nil;
            finder=lastFinder ?: [NSRunningApplication runningApplicationWithProcessIdentifier:candidate];
        }
    }
    const BOOL surface=finder_desktop(list,candidate);
    const BOOL allowWorkspace=!state.logged_in || ![spaceOwners containsObject:@(candidate)];
    const BOOL safe=finder ? finder.processIdentifier==candidate && !finder.active && !finder.hidden &&
                    !finder.terminated && finder.activationPolicy==NSApplicationActivationPolicyRegular :
                    surface && allowWorkspace;
    static unsigned notes, prior;
    if (probe && notes<12) {
        const BOOL login=[front.bundleIdentifier isEqual:@"com.apple.loginwindow"];
        const BOOL access=[front.bundleIdentifier isEqual:@"com.apple.AccessibilityUIServer"];
        const BOOL input=[front.bundleIdentifier isEqual:@"com.apple.TextInputMenuAgent"];
        const BOOL clear=windowless(front,list);
        unsigned flags=1u|(login<<1)|(access<<2)|(clear<<3)|(empty<<4)|(!!finder<<5)|
                       (exited<<6)|(safe<<7)|((pid==getpid())<<8)|(input<<9)|((candidate>1)<<10)|(surface<<11);
        if (flags!=prior) {
            prior=flags;
            ++notes;
            printf("desktop menu check login=%d access=%d input=%d self=%d clear=%d eligible=%d unique=%d found=%d surface=%d exited=%d safe=%d\n",
                   login,access,input,pid==getpid(),clear,empty,candidate>1,!!finder,surface,exited,safe);
            fflush(stdout);
        }
    }
    if (!mine_desktop_handoff(&state,ms,active,pid,candidate,exited,safe)) return;
    MineAquaPids ids={0};
    MineDesktopProcesses jobs=mine_desktop_snapshot(getuid(),&ids);
    NSRunningApplication *current=NSWorkspace.sharedWorkspace.frontmostApplication;
    if (!jobs.dock || !jobs.finder || !jobs.menu || jobs.updating ||
        ids.finder!=candidate || current.processIdentifier!=pid ||
        !desktop_agent(current,list) || NSEvent.pressedMouseButtons || NSApp.modalWindow) {
        printf("desktop menu defer dock=%d finder=%d match=%d menu=%d updating=%d current=%d\n",
               jobs.dock,jobs.finder,ids.finder==candidate,jobs.menu,jobs.updating,
               current.processIdentifier==pid);
        fflush(stdout);
        return;
    }
    BOOL accepted=NO;
    if (finder) {
        [NSApp yieldActivationToApplication:finder];
        accepted=[finder activateFromApplication:NSRunningApplication.currentApplication options:0];
        if (!accepted) accepted=[finder activateWithOptions:0];
    } else {
        state.requests=2; // Workspace requests can remain pending after the next scan.
        printf("desktop menu workspace owner=%d front=%d finder=%d\n",state.owner,pid,candidate);
        fflush(stdout);
        finder_activate(candidate);
        return;
    }
    printf("desktop menu desktop owner=%d front=%d finder=%d attempt=%u accepted=%d\n",
           state.owner,pid,ids.finder,state.requests,accepted);
    fflush(stdout);
}

typedef struct {
    uint32_t native;
    NSInteger overlay;
    CGFloat tile;
    NSUInteger stacks;
} DockGeometry;

static MineTileAction check_tile(DockGeometry geometry, NSRect display, NSUInteger pinned,
                                 NSUInteger running, NSUInteger prior, int pid, uint32_t window) {
    static MineDockEdge edge;
    MineDockStrip a = mine_dock_strip(NSWidth(display),geometry.tile,pinned,running,geometry.stacks,prior);
    MineDockStrip b = mine_dock_strip(NSWidth(display),geometry.tile,pinned,running,geometry.stacks,prior+1);
    uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000;
    if (mine_sample_edge(&edge,now,geometry.native,pid,window,a.width,b.width)) {
        unsigned mask = 0;
        CGFloat offsets[] = {a.width/2 - 20, (a.width+b.width)/4, b.width/2 + 20};
        CGFloat y = NSMinY(display) + 14 + a.size/2;
        for (unsigned i=0; i<6; i++) {
            CGFloat x = NSMidX(display) + (i%2 ? 1 : -1) * offsets[i/2];
            NSInteger hit = [NSWindow windowNumberAtPoint:NSMakePoint(x,y)
                         belowWindowWithWindowNumber:geometry.overlay];
            if (hit == geometry.native) mask |= 1u << i;
        }
        mine_observe_edge(&edge, mask);
        static unsigned notes;
        if (++notes <= 40) {
            printf("dock edge dock=%u wid=%u sample=%u mask=%u widths=%.0f/%.0f matched=%u\n",
                   geometry.native,window,edge.samples,mask,a.width,b.width,edge.matches);
            fflush(stdout);
        }
    }
    return mine_tile_action(&edge,now);
}

// Follow transitions for normal application windows. A restored application
// may also start up with its document already minimized.
// Closing a window removes its number. Hiding an app hides all its windows
// without adding any Dock tiles. Keep the order in which windows shrink.
static NSArray *window_tiles(NSArray *list, NSMutableArray *unpinned, NSArray *tiles, BOOL dockReady,
                             DockGeometry geometry, uint64_t *windowKeys) {
    static NSMutableDictionary<NSNumber *, NSURL *> *owners;
    static NSMutableDictionary<NSNumber *, NSNumber *> *visible;
    static NSMutableDictionary<NSNumber *, NSNumber *> *everShown;
    static NSDictionary<NSNumber *, NSValue *> *restoreCandidates;
    static NSSet<NSNumber *> *missing;
    static NSDictionary<NSNumber *, NSNumber *> *toolbarPanels;
    static NSDictionary<NSNumber *, NSNumber *> *inactiveTabs;
    static NSDictionary<NSNumber *, NSNumber *> *orderedOut;
    static NSDictionary<NSNumber *, NSNumber *> *restoredMinis;
    static NSMutableArray<NSNumber *> *minis;
    static NSNumber *newest;
    static uint64_t addedAt;
    const NSUInteger before = minis.count;
    unsigned added = 0;
    static NSMutableArray<NSNumber *> *order;
    static NSArray *lastTiles;
    static NSSet *pinned;
    static NSDictionary<NSString *, NSNumber *> *tileIDs;
    static NSString *cachePath;
    static NSMutableArray *pendingMinis;
    static NSArray *lastSaved;
    static BOOL seeded;
    NSRect screenFrame = NSScreen.screens.firstObject.frame;
    CGFloat menu = NSMaxY(screenFrame) - NSMaxY(NSScreen.screens.firstObject.visibleFrame);
    if (!owners) {
        owners = [NSMutableDictionary dictionary];
        visible = [NSMutableDictionary dictionary];
        everShown = [NSMutableDictionary dictionary];
        minis = [NSMutableArray array];
        order = [NSMutableArray array];
        // v1 included inferred cold-start windows indistinguishable from
        // real minimize transitions. Keep it intact for rollback.
        cachePath = [NSHomeDirectory() stringByAppendingPathComponent:
            @"Library/Caches/dev.mine.desktop.minimized-v2.plist"];
        struct stat st;
        pendingMinis = [NSMutableArray array];
        if (!lstat(cachePath.fileSystemRepresentation, &st) && S_ISREG(st.st_mode) &&
            st.st_size > 0 && st.st_size <= 32768) {
            NSArray *saved = [NSArray arrayWithContentsOfFile:cachePath];
            for (id key in saved) {
                if (![key isKindOfClass:NSArray.class] || [key count] != 5) continue;
                id identity = [key firstObject];
                BOOL valid = [identity isKindOfClass:NSNumber.class] ||
                    ([identity isKindOfClass:NSData.class] && [identity length] == sizeof(MineDockApp));
                for (unsigned i = 1; i < 5; i++) if (![key[i] isKindOfClass:NSNumber.class]) valid = NO;
                if (valid && pendingMinis.count < 32 &&
                    !mine_fullscreen_space([key[1] doubleValue], [key[2] doubleValue],
                                           [key[3] doubleValue], [key[4] doubleValue],
                                           NSWidth(screenFrame), NSHeight(screenFrame)))
                    [pendingMinis addObject:key];
            }
        }
        lastSaved = [pendingMinis copy];
    }
    if (![lastTiles isEqual:tiles]) {
        NSMutableSet *names = [NSMutableSet setWithObject:@"Finder.app"];
        NSMutableDictionary *guids = [NSMutableDictionary dictionary];
        for (NSDictionary *tile in tiles) {
            NSString *url = tile[@"tile-data"][@"file-data"][@"_CFURLString"];
            if (![url isKindOfClass:NSString.class]) continue;
            NSString *name = [NSURL URLWithString:url].lastPathComponent;
            if (name.length) [names addObject:name];
            NSNumber *guid = tile[@"GUID"];
            if (name.length && [guid isKindOfClass:NSNumber.class] && guid.unsignedLongLongValue)
                guids[name] = guid;
        }
        pinned = names;
        tileIDs = guids;
        lastTiles = [tiles copy];
    }
    NSMutableSet *live = [NSMutableSet set], *ids = [NSMutableSet set];
    NSMutableSet *onscreen = [NSMutableSet set];
    NSMutableSet *spaceOwners = [NSMutableSet set];
    NSMutableDictionary *nextCandidates = [NSMutableDictionary dictionary];
    NSMutableDictionary *miniKeys = [NSMutableDictionary dictionary];
    NSMutableSet *absent = [NSMutableSet setWithArray:everShown.allKeys];
    NSMutableDictionary *nextPanels = [NSMutableDictionary dictionary];
    NSMutableDictionary *nextInactive = [NSMutableDictionary dictionary];
    NSMutableDictionary *nextRestored = [NSMutableDictionary dictionary];
    NSNumber *restoredPeer = nil;
    unsigned peerCount = 0;
    NSMutableDictionary *nextOrderedOut = orderedOut.count ? [NSMutableDictionary dictionary] : nil;
    NSMutableDictionary *shownFrames = [NSMutableDictionary dictionary];
    NSMutableDictionary *parents = [NSMutableDictionary dictionary];
    // LaunchServices gives regular apps a Dock slot before their first
    // window. Include those slots even while an application is starting.
    for (NSRunningApplication *app in NSWorkspace.sharedWorkspace.runningApplications) {
        if (app.activationPolicy != NSApplicationActivationPolicyRegular || app.terminated ||
            app.processIdentifier <= 0 || app.processIdentifier == getpid()) continue;
        NSNumber *pid = @(app.processIdentifier);
        if (owners[pid]) continue;
        NSURL *url = app.bundleURL;
        if (!url.isFileURL || ![url.pathExtension isEqual:@"app"] ||
            [pinned containsObject:url.lastPathComponent] ||
            [url.path containsString:@".app/Contents/"]) continue;
        owners[pid] = url;
        [order addObject:pid];
    }
    pid_t launched[512];
    size_t length = sizeof launched;
    // Piggyback the foreground PID on the existing desktop snapshot. Older
    // kernels only support the read-only request. Never report window data.
    static BOOL readOnly;
    NSRunningApplication *foreground = NSWorkspace.sharedWorkspace.frontmostApplication;
    pid_t front = foreground.processIdentifier;
    int query = readOnly ? -1 : sysctlbyname("mine.desktop.apps", launched, &length, &front, sizeof front);
    if (readOnly || (query && (errno == EPERM || errno == EINVAL))) {
        readOnly = YES;
        length = sizeof launched;
        query = sysctlbyname("mine.desktop.apps", launched, &length, NULL, 0);
    }
    if (!query &&
        length <= sizeof launched && !(length % sizeof(pid_t))) {
        for (size_t i = 0; i < length / sizeof(pid_t); ++i) {
            NSNumber *pid = @(launched[i]);
            if (launched[i] <= 1 || launched[i] == getpid() || owners[pid]) continue;
            NSURL *app = launching_application(launched[i], pinned);
            if (!app) continue;
            owners[pid] = app;
            [order addObject:pid];
            printf("dock launch pending pid %d\n", launched[i]);
        }
    }
    static MineMenuHandoff handoff;
    pid_t top = 0, behind = 0;
    uint32_t topWindow = 0, backWindow = 0;
    for (NSDictionary *win in list) {
        NSNumber *pid = win[(id)kCGWindowOwnerPID];
        NSNumber *wid = win[(id)kCGWindowNumber];
        // The minimize animation can leave layer zero temporarily.
        // Check identity on all layers before classifying documents.
        if (wid && pid && everShown[wid]) {
            [absent removeObject:wid];
            if (mine_forget_window(everShown[wid].intValue, pid.intValue, false))
                [everShown removeObjectForKey:wid];
        }
        if (!pid || [win[(id)kCGWindowLayer] integerValue]) continue;
        CGRect frame;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)win[(id)kCGWindowBounds], &frame)) continue;
        if (mine_fullscreen_space(CGRectGetMinX(frame), CGRectGetMinY(frame),
                                  CGRectGetWidth(frame), CGRectGetHeight(frame),
                                  NSWidth(screenFrame), NSHeight(screenFrame)))
            [spaceOwners addObject:pid];
        // A hidden window cannot be the parent of a new suggestion panel.
        if (![win[(id)kCGWindowIsOnscreen] boolValue] || CGRectGetWidth(frame) < 80 ||
            CGRectGetHeight(frame) < 60 || [win[(id)kCGWindowAlpha] doubleValue] <= 0) continue;
        [onscreen addObject:pid];
        // The CoreGraphics list is front to back. Only remember an
        // already visible document on this display, not a saved Dock tile.
        if (wid && pid.intValue > 1 && pid.intValue != getpid() &&
            CGRectIntersectsRect(frame, CGRectMake(0,0,NSWidth(screenFrame),NSHeight(screenFrame)))) {
            if (!top) { top = pid.intValue; topWindow = wid.unsignedIntValue; }
            else if (!behind && pid.intValue != top) {
                behind = pid.intValue;
                backWindow = wid.unsignedIntValue;
            }
        }
        // Snapshot before changing visible/minis. The order of windows in
        // the second pass must not decide whether a tab just became active.
        if (wid) {
            NSArray *key = @[pid, [NSValue valueWithRect:frame]];
            BOOL wasVisible = [visible[wid] isEqual:pid] && ![minis containsObject:wid];
            if (!shownFrames[key] || wasVisible) shownFrames[key] = @(!wasVisible);
        }
        NSValue *largest = parents[pid];
        if (!largest || CGRectGetWidth(frame) * CGRectGetHeight(frame) >
                        NSWidth(largest.rectValue) * NSHeight(largest.rectValue))
            parents[pid] = [NSValue valueWithRect:frame];
    }
    // Workspace can lose the menu when the last foreground window's
    // process exits. A stale or absent foreground observation alone is
    // insufficient. Confirm the exit and the same uncovered window on
    // multiple scans. Never reopen a document or force an activation.
    // LaunchServices may omit finishedLaunching even for a window that
    // was just active. Retain at most the two latest visible foreground
    // owners, bound to the exact document each showed on screen.
    static NSRunningApplication *lastApp, *priorApp;
    static uint32_t lastWindow, priorWindow;
    if (foreground && top > 1 && top == front && topWindow &&
        foreground.activationPolicy == NSApplicationActivationPolicyRegular) {
        if (lastApp.processIdentifier != front) {
            priorApp = lastApp;
            priorWindow = lastWindow;
        }
        lastApp = foreground;
        lastWindow = topWindow;
    }
    desktop_menu(list,foreground,top,dockReady,spaceOwners);
    const pid_t previous = handoff.owner;
    BOOL exited = previous > 1 && top == handoff.next && top != previous &&
                  kill(previous, 0) == -1 && errno == ESRCH;
    const BOOL vacant = previous > 1 && top == handoff.next && vacant_menu(foreground, list);
    // A fullscreen window on another Space may remain in the list. It
    // cannot invalidate a handoff between two unrelated windowed apps.
    BOOL blocked = !dockReady || !top || [spaceOwners containsObject:@(top)] ||
                   (top == front && [spaceOwners containsObject:@(behind)]) ||
                   (top != front && NSEvent.pressedMouseButtons) ||
                   (top == front && (!foreground || foreground.terminated ||
                       foreground.activationPolicy != NSApplicationActivationPolicyRegular));
    static int lastFront, lastTop, lastOwner;
    static unsigned menuNotes;
    if ((lastFront != front || lastTop != top || lastOwner != previous) && menuNotes < 32) {
        ++menuNotes;
        lastFront = front; lastTop = top; lastOwner = previous;
        printf("desktop menu front=%d top=%d win=%u behind=%d back=%u previous=%d next=%d exited=%d blocked=%d vacant=%d\n",
               front,top,topWindow,behind,backWindow,previous,handoff.next,exited,blocked,vacant);
        fflush(stdout);
    }
    if (mine_menu_handoff(&handoff, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000,
                          vacant ? 0 : front, top, topWindow, behind, backWindow, exited, blocked)) {
        BOOL known = priorApp && priorApp.processIdentifier == top && priorWindow == topWindow;
        NSRunningApplication *app = known ? priorApp :
            [NSRunningApplication runningApplicationWithProcessIdentifier:top];
        NSRunningApplication *current = NSWorkspace.sharedWorkspace.frontmostApplication;
        if (app && !app.active && (known || app.finishedLaunching) && !app.terminated && !app.hidden &&
            app.activationPolicy == NSApplicationActivationPolicyRegular &&
            (!current || current.processIdentifier == previous ||
             (vacant && current.processIdentifier == front && vacant_menu(current,list))) &&
            !NSEvent.pressedMouseButtons) {
            [NSApp yieldActivationToApplication:app];
            BOOL accepted = [app activateFromApplication:NSRunningApplication.currentApplication options:0];
            if (!accepted) accepted = [app activateWithOptions:0];
            printf("desktop menu exit pid=%d next=%d known=%d accepted=%d\n", previous, top, known, accepted);
            fflush(stdout);
        } else if (menuNotes++ < 32) {
            printf("desktop menu skip current=%d next=%d known=%d found=%d active=%d ready=%d hidden=%d terminated=%d policy=%ld\n",
                   current.processIdentifier,top,known,!!app,app.active,app.finishedLaunching,app.hidden,
                   app.terminated,(long)app.activationPolicy);
            fflush(stdout);
        }
    }
    for (NSNumber *wid in absent) {
        if (mine_forget_window(everShown[wid].intValue, 0, [missing containsObject:wid]))
            [everShown removeObjectForKey:wid];
    }
    missing = absent;
    for (NSDictionary *win in list) {
        NSNumber *wid = win[(id)kCGWindowNumber], *pid = win[(id)kCGWindowOwnerPID];
        if (!wid || pid.intValue <= 0 || pid.intValue == getpid()) continue;
        BOOL shown = [win[(id)kCGWindowIsOnscreen] boolValue];
        NSInteger layer=[win[(id)kCGWindowLayer] integerValue];
        if (layer && !mine_document_layer(layer==NSModalPanelWindowLevel,shown,
                      front==pid.intValue && foreground.activationPolicy==NSApplicationActivationPolicyRegular,
                      [everShown[wid] isEqual:pid], [minis containsObject:wid])) continue;
        // A previous session may have left more than one matching frame
        // hint. Once the live Dock rejects a tile, never offer another
        // hint to that same hidden window. Other windows can still match.
        if (!shown && [orderedOut[wid] isEqual:pid]) {
            nextOrderedOut[wid] = pid;
            continue;
        }
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)win[(id)kCGWindowBounds], &bounds)
            || CGRectGetWidth(bounds) < 80 || CGRectGetHeight(bounds) < 60) continue;
        // Switching from a full-screen document to another Space is not a
        // minimize. Omit it from ids so the normal sweep also drops stale
        // miniatures. Keep everShown and the application's running slot.
        if (!shown && mine_fullscreen_space(CGRectGetMinX(bounds), CGRectGetMinY(bounds),
                                             CGRectGetWidth(bounds), CGRectGetHeight(bounds),
                                             NSWidth(screenFrame), NSHeight(screenFrame))) continue;
        BOOL space = [spaceOwners containsObject:pid];
        BOOL toolbar = mine_space_toolbar(NSMinX(bounds), NSMinY(bounds), NSWidth(bounds),
                                          NSHeight(bounds), NSWidth(screenFrame), menu);
        if (mine_space_excluded(space, toolbar, YES, NO)) {
            // Drop only the matching old owner+frame hint. Do not let a
            // toolbar enter everShown while its document is on screen.
            if (pendingMinis.count) {
                NSArray *old = pending_miniature(pendingMinis, tileIDs, owners[pid], pid.intValue, bounds);
                if (old) [pendingMinis removeObject:old];
            }
            continue;
        }
        // A toolbar's suggestion panel is a normal-level window. It
        // retains its old screen coordinates after dismissal. Remember
        // the owner and number while hidden even if the document moves.
        // Reclassify on a new owner, disappearance, or visible resize.
        NSRect parent = [parents[pid] rectValue];
        BOOL attached = NSContainsRect(parent, bounds) && NSWidth(bounds) < NSWidth(parent) * .85 &&
            NSMinY(bounds) - NSMinY(parent) < 96 &&
            fabs(NSMidX(bounds) - NSMidX(parent)) <= 16;
        BOOL document = [visible[wid] isEqual:pid] || [everShown[wid] isEqual:pid];
        if (mine_toolbar_panel(document, [toolbarPanels[wid] isEqual:pid], shown, attached, seeded)) {
            nextPanels[wid] = pid;
            continue;
        }
        if (visible[wid] && ![visible[wid] isEqual:pid]) {
            [visible removeObjectForKey:wid];
            [minis removeObject:wid];
        }
        // A saved match is consumed by one document only. If it opens
        // visibly, discard that hint even if it is minimized again later.
        BOOL wasShown = [everShown[wid] isEqual:pid];
        NSArray *savedKey = !wasShown && pendingMinis.count
            ? pending_miniature(pendingMinis, tileIDs, owners[pid], pid.intValue, bounds) : nil;
        if (!shown) {
            NSNumber *peer = shownFrames[@[pid, [NSValue valueWithRect:bounds]]];
            if (mine_inactive_tab([inactiveTabs[wid] isEqual:pid], [minis containsObject:wid],
                                  savedKey != nil, peer != nil, peer.boolValue, wasShown)) {
                nextInactive[wid] = pid;
                continue;
            }
        }
        if (shown || !visible[wid]) {
            if (!shown && !wasShown) {
                if (mine_space_excluded(space, NO, wasShown, savedKey != nil)) continue;
                static unsigned restoreNotes;
                if (pendingMinis.count && restoreNotes < 16) {
                    ++restoreNotes;
                    printf("dock restore wid=%d pid=%d matched=%d alpha=%.2f b=%.0f,%.0f,%.0f,%.0f\n",
                           wid.intValue, pid.intValue, savedKey != nil, [win[(id)kCGWindowAlpha] doubleValue],
                           CGRectGetMinX(bounds), CGRectGetMinY(bounds), CGRectGetWidth(bounds), CGRectGetHeight(bounds));
                    fflush(stdout);
                }
                if (!savedKey || [win[(id)kCGWindowAlpha] doubleValue] <= 0 ||
                    CGRectGetMinX(bounds) <= 0 || CGRectGetMinY(bounds) <= 0 ||
                    !CGRectIntersectsRect(bounds, NSScreen.mainScreen.frame)) continue;
                MineDockCandidate candidate = {0};
                [restoreCandidates[wid] getValue:&candidate size:sizeof candidate];
                BOOL hidden = [NSRunningApplication runningApplicationWithProcessIdentifier:pid.intValue].hidden;
                if (!mine_restore_candidate(&candidate, savedKey != nil, hidden, pid.intValue,
                                            clock_gettime_nsec_np(CLOCK_UPTIME_RAW))) {
                    if (candidate.pid)
                        nextCandidates[wid] = [NSValue value:&candidate withObjCType:@encode(MineDockCandidate)];
                    continue;
                }
            }
            if (!owners[pid]) {
                char path[PROC_PIDPATHINFO_MAXSIZE] = {};
                if (proc_pidpath(pid.intValue, path, sizeof path) <= 0) continue;
                NSString *exe = [NSString stringWithUTF8String:path];
                if (![exe.stringByDeletingLastPathComponent.lastPathComponent isEqual:@"MacOS"]) continue;
                NSString *app = exe.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent.stringByDeletingLastPathComponent;
                if (![app.pathExtension isEqual:@"app"]) continue;
                if (!mine_miniature_owner(shown, wasShown, [pinned containsObject:app.lastPathComponent], savedKey != nil)) continue;
                NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:
                    [app stringByAppendingPathComponent:@"Contents/Info.plist"]];
                if ([info[@"LSUIElement"] boolValue] || [info[@"LSBackgroundOnly"] boolValue]) continue;
                owners[pid] = [NSURL fileURLWithPath:app isDirectory:YES];
                [order addObject:pid];
            } else if (!mine_miniature_owner(shown, wasShown, [pinned containsObject:owners[pid].lastPathComponent], savedKey != nil)) {
                continue;
            }
            visible[wid] = pid;
            everShown[wid] = pid;
            if (savedKey) [pendingMinis removeObjectAtIndex:[pendingMinis indexOfObject:savedKey]];
        }
        if (shown) {
            [minis removeObject:wid];
        } else if ([visible[wid] isEqual:pid]) {
            if (![minis containsObject:wid] && [onscreen containsObject:pid]) {
                // Virtual HID releases can precede the first offscreen
                // snapshot by multiple ticks. Use the transition itself.
                NSPoint cursor = NSEvent.mouseLocation;
                if (mine_closed_panel(document, NSContainsRect(parent, bounds),
                                      cursor.x - CGRectGetMinX(bounds),
                                      NSMaxY(NSScreen.screens.firstObject.frame) - cursor.y - CGRectGetMinY(bounds))) {
                    // Drop the saved visibility too. A later scan must not
                    // seed a new tile until this window reappears.
                    [everShown removeObjectForKey:wid];
                    static unsigned closeNotes;
                    if (++closeNotes <= 16) {
                        printf("dock panel closed wid=%d pid=%d\n", wid.intValue, pid.intValue);
                        fflush(stdout);
                    }
                    continue;
                }
            }
            if (![minis containsObject:wid] && ([onscreen containsObject:pid] ||
                ![NSRunningApplication runningApplicationWithProcessIdentifier:pid.intValue].hidden)) {
                [minis addObject:wid];
                newest = wid;
                ++added;
                static unsigned miniNotes;
                if (++miniNotes <= 32) {
                    char name[128] = {};
                    proc_name(pid.intValue, name, sizeof name);
                    printf("dock mini add wid=%d pid=%d(%s) seeded=%d restored=%d b=%.0f,%.0f,%.0f,%.0f\n",
                           wid.intValue, pid.intValue, name, seeded, savedKey != nil,
                           CGRectGetMinX(bounds), CGRectGetMinY(bounds),
                           CGRectGetWidth(bounds), CGRectGetHeight(bounds));
                }
            }
        } else continue;
        if (!shown && [minis containsObject:wid] && miniKeys.count < 32) {
            if (savedKey || [restoredMinis[wid] isEqual:pid]) {
                nextRestored[wid] = pid;
                if (shownFrames[@[pid, [NSValue valueWithRect:bounds]]]) {
                    restoredPeer = wid;
                    ++peerCount;
                }
            }
            NSArray *key = miniature_key(miniature_owner(tileIDs, owners[pid]), bounds);
            if (key) miniKeys[wid] = key;
        }
        [live addObject:pid];
        [ids addObject:wid];
    }
    if (!seeded && dockReady && onscreen.count > 0) seeded = YES;
    restoreCandidates = nextCandidates;
    toolbarPanels = nextPanels;
    inactiveTabs = nextInactive;
    for (NSNumber *wid in visible.allKeys) {
        if (![ids containsObject:wid]) {
            [visible removeObjectForKey:wid];
            [minis removeObject:wid];
        }
    }
    for (NSNumber *pid in [order copy]) {
        if (![live containsObject:pid] && kill(pid.intValue, 0) == -1 && errno == ESRCH) {
            [owners removeObjectForKey:pid];
            [order removeObject:pid];
            for (NSNumber *wid in everShown.allKeys) {
                if ([everShown[wid] isEqual:pid]) [everShown removeObjectForKey:wid];
            }
            continue;
        }
        NSURL *app = owners[pid];
        NSString *name = app.lastPathComponent;
        if (![pinned containsObject:name] && ![unpinned containsObject:app]) [unpinned addObject:app];
    }
    // Test a single new transition, or a previous login's frame hint
    // when a sibling appears in that exact frame. An ordinary minimized
    // document is never evicted because another window was restored.
    const uint64_t now = clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000;
    if (added) addedAt = now;
    if (added > 1 || minis.count != before+added || ![minis.lastObject isEqual:newest] ||
        now < addedAt || now-addedAt > 3500) newest = nil;
    NSNumber *candidate = mine_recheck_restored(peerCount,added,before,minis.count)
        ? restoredPeer : newest;
    MineTileAction action = check_tile(geometry,screenFrame,tiles.count,unpinned.count,
                                       candidate ? minis.count-1 : 0,
                                       candidate ? visible[candidate].intValue : 0,candidate.unsignedIntValue);
    if (action == MineNoTile) {
        // Same rule as a closed panel. An app may keep its window number
        // indefinitely. Require another onscreen observation before reuse.
        if (!nextOrderedOut) nextOrderedOut = [NSMutableDictionary dictionary];
        nextOrderedOut[candidate] = visible[candidate];
        [everShown removeObjectForKey:candidate];
        [visible removeObjectForKey:candidate];
        [nextRestored removeObjectForKey:candidate];
        [minis removeObject:candidate];
        newest = nil;
    }
    restoredMinis = nextRestored;
    orderedOut = nextOrderedOut;
    NSMutableArray *currentMinis = [NSMutableArray array];
    NSMutableArray *badges = [NSMutableArray array];
    for (NSNumber *wid in minis) {
        if (action == MineHoldTile && [wid isEqual:candidate]) continue;
        if (miniKeys[wid]) [currentMinis addObject:miniKeys[wid]];
        if (badges.count<MineDockSlotLimit)
            windowKeys[badges.count]=((uint64_t)visible[wid].unsignedIntValue<<32)|wid.unsignedIntValue;
        // Keep geometry with its owner through gap insertion, restoration
        // and reorder, including adjacent windows of the same application.
        NSArray *key = miniKeys[wid];
        [badges addObject:@[owners[visible[wid]], key ? key[3] : @0, key ? key[4] : @0]];
    }
    // Save transitions only. A missing cache simply disables late restoration.
    if (action != MineHoldTile && dockReady && tiles &&
        (lastSaved.count || currentMinis.count || pendingMinis.count)) {
        for (NSArray *key in pendingMinis) {
            if (currentMinis.count >= 32) break;
            if ([key.firstObject isKindOfClass:NSData.class] ||
                [tileIDs.allValues containsObject:key.firstObject]) [currentMinis addObject:key];
        }
        if (![currentMinis isEqual:lastSaved]) {
            lastSaved = [currentMinis copy];
            [lastSaved writeToFile:cachePath atomically:YES];
        }
    }
    return badges;
}

static void report_dock(uint32_t state) {
    static unsigned sent;
    if (sent & (1u << state)) return;
    if (!sysctlbyname(MINE_DOCK_STATUS, NULL, NULL, &state, sizeof state))
        sent |= 1u << state;
}

// launchd owns the Dock. A slow app, missing LaunchServices registration
// or empty window list is insufficient evidence to restart a live process.
static void check_login_dock(BOOL window, BOOL automaticHide, pid_t owner) {
    static MineDockStartup startup;
    static pid_t request;
    if (request > 0) {
        int status;
        pid_t r = waitpid(request, &status, WNOHANG);
        if (r == 0 || (r < 0 && errno == EINTR)) return;
        report_dock(r > 0 && WIFEXITED(status) && !WEXITSTATUS(status) ? MineDockAccepted : MineDockFailed);
        request = 0;
    }
    if (startup.finished || !mine_probe_dock(&startup, clock_gettime_nsec_np(CLOCK_UPTIME_RAW)/1000000,
                                             window, automaticHide) || owner > 0) return;
    MineDesktopProcesses p = mine_desktop_processes();
    if (!mine_request_dock(&startup, p.complete, p.finder, p.dock)) return;
    // No -k. If the system started Dock after the snapshot, leave it alone.
    char *args[] = {"/bin/launchctl", "kickstart", "gui/501/com.apple.Dock.agent", NULL};
    pid_t child = 0;
    int error = posix_spawn(&child, args[0], NULL, NULL, args, *_NSGetEnviron());
    if (!error) {
        request = child;
        report_dock(MineDockRequested);
    } else {
        if (error == EAGAIN || error == ENOMEM) mine_dock_spawn_busy(&startup);
        report_dock(MineDockFailed);
    }
}

// WindowServer animates the native strip asynchronously. Keep the fixed
// artwork and Apps hit target together. Never move right-side miniatures
// onto the applications while the running-window list catches up.
static NSWindow *dock, *appsWindow, *extraTiles;
typedef struct {
    NSInteger native, overlay;
    CGFloat origin, width, y, expected, last, step;
} DockTracking;
static DockTracking tracking;
static MineDockSlide slide;
static MineDockGap nativeGap;
static MineDockSlots physicalSlots;
static NSTimer *motionTimer;
static uint64_t motionEnd, lastMotion;
static void track_motion(uint64_t duration);

static bool dock_hit(void *context, double x) {
    DockTracking *t = context;
    return [NSWindow windowNumberAtPoint:NSMakePoint(t->origin+x,t->y)
              belowWindowWithWindowNumber:t->overlay] == t->native;
}

static void follow_dock(void) {
    DockTracking *t = &tracking;
    if (!t->native || (!slide.start && !dock.isVisible)) return;
    // A minimize animation may finish before the next window-list pass.
    // Start sampling on press, without recording coordinates or events.
    static BOOL held;
    BOOL pressed = slide.start ? held : (NSEvent.pressedMouseButtons & 1) != 0;
    if (pressed!=held) {
        held=pressed;
        track_motion(480000000);
    }
    uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    CGFloat x = mine_dock_position(&slide,start,t->width,t->expected,t->last,t->step,
                                   dock_hit,t,motionTimer!=nil);
    uint64_t sampled = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    if (slide.start && slide.start==start) {
        // A synchronous initial sample can itself have straddled frames.
        slide.start=start+(sampled-start)/2;
    }
    static unsigned stationary, slow;
    if (x == t->last) {
        if (stationary < 100) ++stationary;
        if (sampled-start>40000000 && slow++<8)
            printf("dock probe ms=%llu cost=%llu\n",(unsigned long long)(sampled/1000000),
                   (unsigned long long)((sampled-start)/1000000));
        return;
    }
    lastMotion=sampled;
    CGFloat previous=t->last;
    t->last=x;
    if (extraTiles.isVisible && x!=t->expected) [extraTiles orderOut:nil];
    [dock setFrameOrigin:NSMakePoint(t->origin+x,NSMinY(dock.frame))];
    if (extraTiles && x==t->expected) [extraTiles orderFrontRegardless];
    track_motion(220000000);
    static unsigned notes;
    if (++notes <= 128) {
        uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
        printf("dock follow expected=%.0f from=%.0f to=%.0f ms=%llu probeUs=%llu moveUs=%llu held=%u\n",
               t->expected,previous,x,(unsigned long long)(sampled/1000000),
               (unsigned long long)((sampled-start)/1000),(unsigned long long)((end-sampled)/1000),stationary);
        fflush(stdout);
    }
    stationary=0;
}

static void track_motion(uint64_t duration) {
    // Follow a moving edge without repeating the expensive window list or
    // rebuilding any views. Return to the existing idle tick after settling.
    uint64_t until = clock_gettime_nsec_np(CLOCK_UPTIME_RAW) + duration;
    if (until>motionEnd) motionEnd=until;
    if (!motionTimer) {
        motionTimer = [NSTimer scheduledTimerWithTimeInterval:1.0/60 repeats:YES block:^(NSTimer *timer) {
            if (tracking.native && clock_gettime_nsec_np(CLOCK_UPTIME_RAW) < motionEnd) {
                follow_dock();
            } else {
                [timer invalidate];
                motionTimer = nil;
            }
        }];
    }
}

static void clear_dock(void) {
    [motionTimer invalidate];
    motionTimer = nil;
    motionEnd = 0;
    lastMotion = 0;
    slide = (MineDockSlide){0};
    nativeGap = (MineDockGap){0};
    physicalSlots = (MineDockSlots){0};
    tracking = (DockTracking){0};
    if (appsWindow.parentWindow) [appsWindow.parentWindow removeChildWindow:appsWindow];
    [dock orderOut:nil];
    [appsWindow orderOut:nil];
    [extraTiles orderOut:nil];
    dock = appsWindow = extraTiles = nil;
}

// These system tiles were complete in a native-only comparison, including
// their foreground layers. NSWorkspace's file icon is not evidence that
// the Dock has rendered it. Keep the fallback for unverified system tiles.
static BOOL native_tile(NSString *path) {
    return [path isEqual:@"/System/Applications/TextEdit.app"] ||
           [path isEqual:@"/System/Applications/Calculator.app"] ||
           [path isEqual:@"/System/Applications/Utilities/Activity Monitor.app"] ||
           [path isEqual:@"/System/Applications/Maps.app"] ||
           [path isEqual:@"/System/Applications/TV.app"];
}

// The native strip establishes capacity, never ownership. A sheet or
// fast launch can miss the visible-document pass. Preserve the native
// click target and thumbnail, and mark only the unidentified slot.
static NSArray *reconcile_badges(NSArray *badges, const uint64_t *keys, DockGeometry g,
                                  double width, NSUInteger pinned, NSUInteger running) {
    MineDockStrip base=mine_dock_strip(width,g.tile,pinned,running,g.stacks,badges.count);
    if (!g.native || g.native!=tracking.native || tracking.width!=width ||
        base.step!=g.tile+4 || base.step!=tracking.step || badges.count>MineDockSlotLimit) {
        nativeGap=(MineDockGap){0};
        physicalSlots=(MineDockSlots){0};
        return badges;
    }
    double expected=round((width-base.width)/2);
    uint64_t now=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    BOOL idle=!slide.start && (!lastMotion || (now>=lastMotion && now-lastMotion>=350000000));
    unsigned extra=mine_dock_gap(&nativeGap,now/1000000,idle ? g.native : 0,
                                  width,expected,tracking.last,base.step,dock_hit,&tracking);
    if (!extra) {
        // Preserve the insertion order through a transition or a pending
        // edge check. A settled match clears any old unidentified slots.
        if (idle && expected==tracking.last)
            mine_dock_slots(&physicalSlots,keys,(unsigned)badges.count,0);
        return badges;
    }
    MineDockStrip actual=mine_dock_strip(width,g.tile,pinned,running,g.stacks,badges.count+extra);
    if (actual.step!=base.step || round((width-actual.width)/2)!=tracking.last ||
        !mine_dock_slots(&physicalSlots,keys,(unsigned)badges.count,extra)) return badges;
    NSMutableArray *ordered=[NSMutableArray arrayWithCapacity:physicalSlots.count];
    NSUInteger index=0;
    for (unsigned i=0;i<physicalSlots.count;++i)
        [ordered addObject:physicalSlots.keys[i] ? badges[index++] : NSNull.null];
    return ordered;
}

static void preview_icons(NSScreen *screen) {
    static MineAppsPreview *appsPreview;
    static NSMutableArray<NSWindow *> *volumes;
    static NSArray *oldTiles;
    static NSArray *oldBadges, *oldRunning;
    static BOOL oldPreviewStrip, oldAppsFallback;
    static NSDictionary *oldFinder;
    static NSRect oldDisplay;
    static CGFloat oldScale;
    static NSString *oldAppearance;
    CGFloat scale = screen.backingScaleFactor;
    NSString *appearance = NSApp.effectiveAppearance.name ?: @"";
    BOOL changed = oldScale != scale || ![oldAppearance isEqual:appearance];
    if (changed) [appsPreview refreshIcons];
    static NSRect oldFrame;
    static CGFloat oldSize;
    static CGFloat oldStep;
    static unsigned skipped, settle;
    NSWindow *grid = appsPreview.window;
    BOOL fullscreen = (grid.styleMask & NSWindowStyleMaskFullScreen) != 0;
    if (mine_defer_apps_space(appsPreview.changingSpace, fullscreen,
                              fullscreen && grid.onActiveSpace, &settle)) {
        // Both panels can join all Spaces. Hide the painted strip and its
        // transparent Apps hit target together. Force fresh geometry when
        // the desktop returns, even if the same documents remain open.
        clear_dock();
        return;
    }
    if (mine_defer_dock_scan(dock != nil, (NSEvent.pressedMouseButtons & 1) != 0, &skipped))
        return;
    const NSRect display = screen.frame;
    if (!NSEqualRects(oldDisplay, display) || changed) {
        oldScale = scale;
        oldAppearance = appearance;
        oldDisplay = display;
        oldFinder = nil;
        clear_dock();
        for (NSWindow *volume in volumes) [volume orderOut:nil];
        volumes = nil;
    }
    NSDictionary *finder = preferences(@"finder");
    NSDictionary *positions = finder[@"FXDesktopVolumePositions"];
    if (finder && ![finder isEqual:oldFinder]) {
        for (NSWindow *volume in volumes) [volume orderOut:nil];
        volumes = [NSMutableArray array];
        oldFinder = finder;
        CGFloat size = [finder[@"DesktopViewSettings"][@"IconViewSettings"][@"iconSize"] doubleValue];
        if (size < 16 || size > 256) size = 64;
        NSString *resources = @"/System/Library/Extensions/IOStorageFamily.kext/Contents/Resources";
        if ([finder[@"ShowExternalHardDrivesOnDesktop"] boolValue] || [finder[@"ShowHardDrivesOnDesktop"] boolValue]) {
            NSMutableSet *done = [NSMutableSet set];
            for (NSString *key in [positions.allKeys sortedArrayUsingSelector:@selector(compare:)].reverseObjectEnumerator) {
                NSString *name = [key componentsSeparatedByString:@"_0x"].firstObject;
                BOOL host = [name isEqual:@"Host"];
                if (!([name isEqual:@"Macintosh HD"] || [name isEqual:@"Data"] || host) || [done containsObject:name]) continue;
                if (host && ![finder[@"ShowExternalHardDrivesOnDesktop"] boolValue]) continue;
                NSDictionary *item = positions[key];
                if ([item[@"AnchorRelativeTo"] intValue] != 1 || [item[@"ScreenID"] intValue] != 0) continue;
                CGFloat x = NSWidth(display) + [item[@"xRelative"] doubleValue];
                CGFloat y = NSHeight(display) - [item[@"yRelative"] doubleValue];
                NSRect rect = NSMakeRect(x-size/2, y-size/2, size, size);
                NSString *root = host ? @"/Volumes/Host" : [name isEqual:@"Data"] ? @"/System/Volumes/Data" : @"/";
                struct statfs fs;
                if (statfs(root.fileSystemRepresentation, &fs) || strcmp(fs.f_mntonname, root.fileSystemRepresentation)) continue;
                NSImage *icon = icon_at([resources stringByAppendingPathComponent:host ? @"External.icns" : @"Internal.icns"],
                                        mine_icon_bucket(size * scale));
                if (!icon || !NSContainsRect(display, rect)) continue;
                NSWindow *volume = image_window(rect, CGWindowLevelForKey(kCGDesktopIconWindowLevelKey) + 1, root);
                add_icon(volume, icon, volume.contentView.bounds);
                [volume orderFrontRegardless];
                [volumes addObject:volume];
                [done addObject:name];
            }
        }
    }

    NSDictionary *prefs = preferences(@"dock");
    NSArray *tiles = prefs[@"persistent-apps"];
    CGFloat size = [prefs[@"tilesize"] doubleValue];
    CGFloat step = size + 4.0;
    CGRect rect = CGRectZero;
    BOOL wholeScreen = NO;
    uint32_t dockNumber = 0;
    pid_t owner = [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.dock"].firstObject.processIdentifier;
    const NSInteger level = CGWindowLevelForKey(kCGDockWindowLevelKey);
    NSArray *list = CFBridgingRelease(CGWindowListCopyWindowInfo(kCGWindowListOptionAll, kCGNullWindowID));
    if (!list.count) return;
    static int notes;
    for (NSDictionary *entry in list) {
        if (![entry[(id)kCGWindowIsOnscreen] boolValue]) continue;
        NSInteger layer = [entry[(id)kCGWindowLayer] integerValue];
        if (layer != level || (owner && [entry[(id)kCGWindowOwnerPID] intValue] != owner)) continue;
        CGRect bounds;
        if (!CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)entry[(id)kCGWindowBounds], &bounds)) continue;
        if (notes < 2) printf("dock pid %d owner %d level %ld frame %.0f %.0f %.0f %.0f\n",
            owner, [entry[(id)kCGWindowOwnerPID] intValue], (long)layer, CGRectGetMinX(bounds),
            CGRectGetMinY(bounds), CGRectGetWidth(bounds), CGRectGetHeight(bounds));
        if (CGRectEqualToRect(bounds, CGRectMake(0, 0, NSWidth(display), NSHeight(display)))) {
            dockNumber = wholeScreen ? 0 : [entry[(id)kCGWindowNumber] unsignedIntValue];
            wholeScreen = YES;
        }
        if (CGRectGetWidth(bounds) > CGRectGetWidth(rect) &&
            CGRectGetHeight(bounds) >= size && CGRectGetHeight(bounds) < size * 3 &&
            CGRectGetMinY(bounds) >= NSHeight(display)-size*3) rect = bounds;
    }
    BOOL nativeWindow = wholeScreen || !CGRectIsEmpty(rect);
    BOOL custom = [prefs[@"autohide"] boolValue] || [prefs[@"magnification"] boolValue] ||
        (prefs[@"orientation"] && ![prefs[@"orientation"] isEqual:@"bottom"]);
    static BOOL seenNativeWindow;
    if (nativeWindow) { seenNativeWindow = YES; report_dock(MineDockWindow); }
    if (custom) report_dock(MineDockCustom);
    else if (!seenNativeWindow) report_dock(MineDockWaiting);
    check_login_dock(nativeWindow, custom || !prefs, owner);
    // The single-display preview Dock publishes a screen-sized compositor
    // window. Both running apps and minimized windows extend its centered
    // strip, shrinking smoothly once the pill reaches the display margin
    // (~44 pt each side plus 48 pt internal padding/separator).
    NSArray *others = prefs[@"persistent-others"];
    BOOL previewStrip = wholeScreen && CGRectIsEmpty(rect) && [prefs[@"show-recents"] isEqual:@NO] &&
        (!others || [others isKindOfClass:NSArray.class]);
    // Separators and custom spacers need independent geometry. A folder,
    // file or URL occupies one full native slot, including multiple stacks.
    if (previewStrip) for (id item in others) {
        NSString *type = [item isKindOfClass:NSDictionary.class] ? item[@"tile-type"] : nil;
        if (![type isEqual:@"directory-tile"] && ![type isEqual:@"file-tile"] &&
            ![type isEqual:@"url-tile"]) {
            previewStrip = NO;
            break;
        }
    }
    BOOL intoApp = [prefs[@"minimize-to-application"] boolValue];
    DockGeometry geometry = {0};
    if (previewStrip && !custom && !intoApp && tiles.count && dock &&
        NSScreen.screens.count == 1 && size >= 44 && size <= 128)
        geometry = (DockGeometry){dockNumber,dock.windowNumber,size,others.count};
    NSMutableArray *running = [NSMutableArray array];
    uint64_t windowKeys[MineDockSlotLimit]={0};
    DockGeometry sample = NSEvent.pressedMouseButtons ? (DockGeometry){0} : geometry;
    NSArray *badges = window_tiles(list, running, tiles, nativeWindow, sample, windowKeys);
    if (intoApp) badges = @[];
    badges=reconcile_badges(badges,windowKeys,geometry,NSWidth(display),tiles.count,running.count);
    start_finder_menu(list);
    if (previewStrip) {
        MineDockStrip strip = mine_dock_strip(NSWidth(display), size, tiles.count,
                                              running.count, others.count, badges.count);
        step = strip.step;
        size = strip.size;
        CGFloat width = strip.width;
        CGFloat pillHeight = size + 24.0;
        if (size >= 8.0)
            rect = CGRectMake(round((NSWidth(display) - width) / 2.0),
                              NSHeight(display) - pillHeight - 4.0, width, pillHeight);
    }
    if (notes < 2) {
        notes++;
        NSRect vis = screen.visibleFrame;
        printf("layout windows %lu tiles %lu size %.1f step %.2f vis %.0f,%.0f,%.0f,%.0f volumes %lu\n",
               (unsigned long)list.count, (unsigned long)tiles.count, size, step,
               NSMinX(vis), NSMinY(vis), NSWidth(vis), NSHeight(vis),
               (unsigned long)positions.count);
        fflush(stdout);
    }
    if (!tiles.count || size < (previewStrip ? 8 : 16) || size > 128 || CGRectIsEmpty(rect) || custom) {
        clear_dock();
        return;
    }
    BOOL appsFallback = previewStrip;
    if (previewStrip) {
        for (NSRunningApplication *app in NSWorkspace.sharedWorkspace.runningApplications) {
            NSString *path = app.bundleURL.path;
            if (app.terminated || !path) continue;
            if ([path isEqual:@"/System/Library/CoreServices/Spotlight.app"] ||
                [path isEqual:@"/System/Applications/Siri AI.app"]) {
                appsFallback = NO;
                break;
            }
        }
    }
    static uint32_t oldDock;
    BOOL sameStrip = dock && oldDock==dockNumber && [oldTiles isEqual:tiles] &&
        fabs(oldSize - size) < 0.01 && fabs(oldStep - step) < 0.01 &&
        oldPreviewStrip == previewStrip && oldAppsFallback == appsFallback;
    if (sameStrip && NSEqualRects(oldFrame, rect) &&
        [oldBadges isEqual:badges] && [oldRunning isEqual:running]) return;
    BOOL reuse = sameStrip && previewStrip;
    oldDock = dockNumber;
    oldPreviewStrip = previewStrip;
    oldAppsFallback = appsFallback;
    oldBadges = [badges copy];
    oldRunning = [running copy];
    oldTiles = tiles;
    oldFrame = rect;
    oldSize = size;
    oldStep = step;
    NSWindow *previous = reuse ? nil : dock;
    NSWindow *previousApps = reuse ? nil : appsWindow;
    NSWindow *previousExtra = extraTiles;
    extraTiles = nil;
    if (!reuse) appsWindow = nil;
    NSRect frame = NSMakeRect(NSMinX(display)+CGRectGetMinX(rect), NSMaxY(display)-CGRectGetMaxY(rect),
                              CGRectGetWidth(rect), CGRectGetHeight(rect));
    const unsigned pixels = mine_icon_bucket(round(size) * scale);
    if (previewStrip) {
        const CGFloat iconSize = round(size);
        if (!reuse) {
            NSRect fixed = frame;
            fixed.size.width = ceil(12 + (1 + tiles.count) * step);
            dock = image_window(fixed, level + 1, nil);
            NSRect appsRect = NSZeroRect;
            NSString *appsTitle = nil;
            NSURL *appsURL = nil;
            for (NSUInteger i = 0; i <= tiles.count; ++i) {
                NSString *path = !i ? @"file:///System/Library/CoreServices/Finder.app" :
                    tiles[i-1][@"tile-data"][@"file-data"][@"_CFURLString"];
                if (![path isKindOfClass:NSString.class]) continue;
                NSURL *url = [NSURL URLWithString:path];
                if (!url.isFileURL) continue;
                CGFloat cx = 10.0 + (i + 0.5) * step;
                NSRect tile = NSMakeRect(round(cx - iconSize / 2.0), 10.0, iconSize, iconSize);
                if (appsFallback && [url.path isEqual:nativeApps]) {
                    appsRect = NSMakeRect(NSMinX(frame) + NSMinX(tile), NSMinY(frame) + NSMinY(tile),
                                          NSWidth(tile), NSHeight(tile));
                    appsTitle = [NSFileManager.defaultManager displayNameAtPath:url.path];
                    appsURL = url;
                } else if (!native_tile(url.path)) {
                    add_icon(dock, preview_app_icon(url, pixels), tile);
                }
            }
            if (appsFallback && appsURL && !NSIsEmptyRect(appsRect)) {
                if (!appsPreview) appsPreview = [MineAppsPreview new];
                appsWindow = image_window(appsRect, level + 2, nil);
                appsWindow.ignoresMouseEvents = NO;
                MineAppsButton *button = [[MineAppsButton alloc] initWithFrame:appsWindow.contentView.bounds];
                button.target = appsPreview;
                button.action = @selector(toggle:);
                button.bordered = NO;
                button.title = @"";
                button.imagePosition = NSImageOnly;
                button.imageScaling = NSImageScaleProportionallyUpOrDown;
                button.image = preview_app_icon(appsURL, pixels);
                if (appsTitle.length) {
                    button.toolTip = appsTitle;
                    [button setAccessibilityLabel:appsTitle];
                }
                [appsWindow.contentView addSubview:button];
            }
        }
        // Only overlay running unpinned apps when IconServices gives a blank
        // or uniform-grey placeholder (e.g. Calculator), leaving natively
        // rendered icons (e.g. WeChat) untouched for clean launch bounce.
        for (NSUInteger j = 0; j < running.count; ++j) {
            NSURL *url = running[j];
            if (!url.isFileURL) continue;
            NSImage *nativeIcon = [NSWorkspace.sharedWorkspace iconForFile:url.path];
            if (!icon_placeholder(nativeIcon, NO)) continue;
            NSUInteger i = 1 + tiles.count + j;
            CGFloat cx = 10.0 + (i + 0.5) * step;
            NSRect tile = NSMakeRect(round(cx - iconSize / 2.0), 10.0, iconSize, iconSize);
            if (!extraTiles) extraTiles = image_window(frame, level + 1, nil);
            add_icon(extraTiles, preview_app_icon(url, pixels), tile);
        }
        for (NSUInteger i = 0; i < badges.count; ++i) {
            CGFloat cx = NSWidth(frame) - 10.0 - (badges.count - i + 0.5) * step;
            MineDockBadge layout = mine_dock_badge(iconSize, badges[i] != NSNull.null);
            CGFloat badge = layout.size;
            NSRect tile = NSMakeRect(round(cx - iconSize / 2 + layout.x), round(10 + layout.y),
                                     badge, badge);
            if (!extraTiles) extraTiles = image_window(frame, level + 1, nil);
            if (badges[i]==NSNull.null) {
                NSImage *mark=[NSImage imageWithSystemSymbolName:@"macwindow"
                                        accessibilityDescription:nil];
                mark=[mark imageWithSymbolConfiguration:[NSImageSymbolConfiguration
                    configurationWithPaletteColors:@[NSColor.whiteColor]]];
                add_icon(extraTiles,mark,NSInsetRect(tile,round(badge*.16),round(badge*.16)));
            } else {
                NSArray *item = badges[i];
                MineDockOutline box = mine_dock_outline(iconSize, [item[1] doubleValue], [item[2] doubleValue]);
                if (box.width) {
                    NSRect bounds = NSMakeRect(round(cx-box.width/2), round(10+(iconSize-box.height)/2),
                                               box.width, box.height);
                    [extraTiles.contentView addSubview:[[MineMiniatureOutline alloc] initWithFrame:bounds]];
                }
                add_icon(extraTiles,preview_app_icon(item[0],mine_icon_bucket(badge*scale)),tile);
            }
        }
    } else {
        dock = image_window(frame, level + 1, nil);
        for (NSUInteger index = 0; index <= tiles.count; index++) {
            NSString *path = index ? tiles[index-1][@"tile-data"][@"file-data"][@"_CFURLString"]
                                   : @"file:///System/Library/CoreServices/Finder.app";
            if (![path isKindOfClass:NSString.class]) continue;
            NSURL *url = [NSURL URLWithString:path];
            NSRect tile = NSMakeRect(10 + index * step, 10, size, size);
            add_icon(dock, app_icon(url, pixels), tile);
        }
        // Only an independently located strip retains the miniature badge.
        CGFloat badge = round(size * .60);
        for (NSUInteger i = 0; i < badges.count; i++) {
            CGFloat right = NSWidth(frame) - 10 - (badges.count - i) * step;
            NSArray *item = badges[i];
            if (item != (id)NSNull.null)
                add_icon(dock, app_icon(item[0], mine_icon_bucket(badge * scale)), NSMakeRect(right - badge, 9, badge, badge));
        }
    }
    static unsigned changes;
    if (++changes <= 32) printf("dock layout running %lu minimized %lu left %.0f width %.0f step %.2f size %.1f gaps %u\n",
        (unsigned long)running.count, (unsigned long)badges.count, NSMinX(frame), NSWidth(frame), step, size,
        nativeGap.extra);
    [previousExtra orderOut:nil];
    [extraTiles displayIfNeeded];
    if (!reuse) {
        [dock displayIfNeeded];
        if (previousApps.parentWindow) [previousApps.parentWindow removeChildWindow:previousApps];
        [previous orderOut:nil];
        [previousApps orderOut:nil];
        [dock orderFrontRegardless];
        // Let AppKit move the Apps target with the strip. Separate
        // setFrameOrigin calls can straddle two compositor frames.
        if (appsWindow) [dock addChildWindow:appsWindow ordered:NSWindowAbove];
    }
    CGFloat expected = NSMinX(frame)-NSMinX(display);
    CGFloat last = NSMinX(dock.frame)-NSMinX(display);
    BOOL follow = previewStrip && dockNumber && NSScreen.screens.count==1 && size>=44 &&
                  step==[prefs[@"tilesize"] doubleValue]+4.0;
    if (!reuse || !follow) slide = (MineDockSlide){0};
    tracking = (DockTracking){follow ? dockNumber : 0, dock.windowNumber,
        NSMinX(display), NSWidth(display), NSMinY(display)+14+size/2, expected,last,step};
    if (follow) {
        if (last!=expected) track_motion(320000000);
        follow_dock();
    }
    else if (last!=expected) {
        [dock setFrameOrigin:frame.origin];
    }
    if (extraTiles && (!follow || tracking.last==expected)) [extraTiles orderFrontRegardless];
    report_dock(MineDockOverlay);
    fflush(stdout);
}

// Only committed input is handed to the guest. Preserve all original
// pasteboard types and leave subsequent user copies alone.
static void desktop_text(void) {
    static NSArray<NSPasteboardItem *> *saved;
    static NSInteger change;
    static NSTimeInterval restore;
    struct { unsigned serial; unichar data[4096]; } packet;
    size_t len = sizeof packet;
    if (sysctlbyname("mine.desktop.ime", &packet, &len, NULL, 0)) return;
    if (!len && (!saved || NSDate.timeIntervalSinceReferenceDate < restore)) return;
    NSPasteboard *pb = NSPasteboard.generalPasteboard;
    if (saved && pb.changeCount != change) saved = nil;
    if (len >= 6 && len <= sizeof packet && !(len & 1)) {
        NSString *text = [NSString stringWithCharacters:packet.data length:(len-4)/2];
        if (!text.length) return;
        if (!saved) {
            NSInteger before = pb.changeCount;
            NSMutableArray *items = [NSMutableArray array];
            NSUInteger remaining = 8 * 1024 * 1024;
            for (NSPasteboardItem *source in pb.pasteboardItems) {
                NSPasteboardItem *copy = [NSPasteboardItem new];
                for (NSString *type in source.types) {
                    NSData *data = [source dataForType:type];
                    if (!data || data.length > remaining || ![copy setData:data forType:type]) return;
                    remaining -= data.length;
                }
                [items addObject:copy];
            }
            if (pb.changeCount != before) return;
            saved = items;
        }
        [pb clearContents];
        BOOL ok = [pb setString:text forType:NSPasteboardTypeString];
        change = pb.changeCount;
        restore = NSDate.timeIntervalSinceReferenceDate + 0.65;
        if (ok && !sysctlbyname("mine.desktop.ime", NULL, NULL, &packet.serial, sizeof packet.serial)) return;
    }
    if (saved && pb.changeCount == change) {
        [pb clearContents];
        if (saved.count) [pb writeObjects:saved];
    }
    saved = nil;
}

// During a new user's login, AppKit may still report the login screen's
// half-size coordinate system. Do not initialize the accessory in that
// session. An Aqua agent may submit a missing Finder once through launchd.
static void wait_for_desktop(void) {
    unsigned attempts = 0, next = 0;
    for (unsigned round = 0; round < 60; ++round) {
        MineDesktopProcesses p = mine_desktop_processes();
        if (p.finder) return;
        if (attempts < 3 && round >= next && mine_request_finder(p, round / 2)) {
            // No -k. Keep launchd responsible for the job and leave a
            // concurrently running Finder alone.
            char *args[] = {"/bin/launchctl", "kickstart", "gui/501/com.apple.Finder", NULL};
            pid_t child;
            int result = posix_spawn(&child, args[0], NULL, NULL, args, *_NSGetEnviron());
            ++attempts;
            next = result == EAGAIN || result == ENOMEM ? round + 6 : 60;
            printf("desktop Finder request result=%d\n", result);
            fflush(stdout);
            if (!result) dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
                int status;
                while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
            });
        }
        usleep(500000);
    }
}

int main(void) {
    @autoreleasepool {
        if (getuid() != 501) return 0;
        wait_for_desktop();
        [NSApplication sharedApplication];
        // An accessory can present a desktop window without adding a Dock
        // tile. The prohibited policy does not support visible windows.
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSScreen *screen = NSScreen.mainScreen;
        if (!screen) return 1;
        static NSWindow *window;
        window = [[NSWindow alloc] initWithContentRect:screen.frame styleMask:NSWindowStyleMaskBorderless
                                              backing:NSBackingStoreBuffered defer:NO];
        window.hasShadow = NO;
        window.ignoresMouseEvents = YES;
        window.level = CGWindowLevelForKey(kCGDesktopIconWindowLevelKey) - 1;
        window.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces |
                                    NSWindowCollectionBehaviorStationary | NSWindowCollectionBehaviorIgnoresCycle;
        MineBackdrop *view = [[MineBackdrop alloc] initWithFrame:window.contentView.bounds];
#ifdef MINE_BACKDROP_TEST
        // Temporary process above the normal background, below Finder. Do
        // not start another icon or input handler. A bounded test only.
        window.opaque = YES;
        view.wantsLayer = YES;
#endif
        window.contentView = view;
        [window orderFrontRegardless];
        [window display];
        printf("desktop %.0fx%.0f level %ld\n", NSWidth(screen.frame), NSHeight(screen.frame), (long)window.level);
        fflush(stdout);
#ifdef MINE_BACKDROP_TEST
        NSRect pixels = [view convertRectToBacking:view.bounds];
        printf("layer=%d opaque=%d pixels=%.0fx%.0f\n", view.wantsLayer, window.opaque,
               NSWidth(pixels), NSHeight(pixels));
        fflush(stdout);
        [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *timer) {
            (void)timer;
            if (access("bench-backdrop", F_OK) != 0) [NSApp terminate:nil];
        }];
        [NSTimer scheduledTimerWithTimeInterval:240 repeats:NO block:^(NSTimer *timer) {
            (void)timer;
            [NSApp terminate:nil];
        }];
#else
        preview_icons(screen);
        NSNotificationCenter *workspace = NSWorkspace.sharedWorkspace.notificationCenter;
        for (NSString *name in @[NSWorkspaceWillLaunchApplicationNotification,
                                  NSWorkspaceDidTerminateApplicationNotification]) {
            [workspace addObserverForName:name object:nil queue:NSOperationQueue.mainQueue
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    if (tracking.native) track_motion(480000000);
                }];
        }
        [NSTimer scheduledTimerWithTimeInterval:0.04 repeats:YES block:^(NSTimer *timer) {
            (void)timer;
            desktop_text();
            if (!motionTimer) follow_dock();
        }];
        [NSTimer scheduledTimerWithTimeInterval:0.25 repeats:YES block:^(NSTimer *timer) {
            (void)timer;
            static bool deferred;
            uint64_t start = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if (mine_defer_dock_layout(start,lastMotion,&deferred)) return;
            NSScreen *current = NSScreen.mainScreen;
            if (!current) return;
            if (!NSEqualRects(window.frame, current.frame)) {
                [window setFrame:current.frame display:YES];
                [window.contentView setNeedsDisplay:YES];
            }
            preview_icons(current);
            uint64_t end = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            static unsigned slow;
            if (end-start>40000000 && slow++<12)
                printf("dock scan ms=%llu cost=%llu\n",(unsigned long long)(end/1000000),
                       (unsigned long long)((end-start)/1000000));
        }];
#endif
        [NSApp run];
    }
    return 0;
}
