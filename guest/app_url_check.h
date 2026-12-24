// SPDX-License-Identifier: GPL-3.0-or-later
// QA only. Transfer ordinary, non-security-scoped URLs to a fresh SDK
// process. Never pass the source path as a fallback to the receiver.
#pragma once

static BOOL url_matches_identity(NSURL *url, NSDictionary *row, BOOL dir) {
    struct stat st;
    if (!url.isFileURL || !url.fileSystemRepresentation ||
        stat(url.fileSystemRepresentation, &st)) return NO;
    return st.st_dev == [row[@"dev"] intValue] && st.st_ino == [row[@"ino"] unsignedLongLongValue] &&
           (dir ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode));
}

static int receive_app_urls(const char *input) {
    alarm(12);
    NSData *data = [[NSData alloc] initWithBase64EncodedString:[NSString stringWithUTF8String:input] options:0];
    NSArray *rows = data ? [NSPropertyListSerialization propertyListWithData:data options:0
                                                              format:NULL error:NULL] : nil;
    if (![rows isKindOfClass:NSArray.class] || rows.count != 3) return 2;
    BOOL valid = YES;
    for (NSUInteger i = 0; i < rows.count; ++i) {
        NSDictionary *row = rows[i];
        if (![row isKindOfClass:NSDictionary.class] ||
            ![row[@"ref"] isKindOfClass:NSString.class] ||
            ![row[@"bookmark"] isKindOfClass:NSData.class]) return 2;
        NSURL *ref = [NSURL URLWithString:row[@"ref"]];
        BOOL byID = ref.isFileReferenceURL && url_matches_identity(ref.filePathURL, row, i == 0);
        BOOL stale = NO;
        NSError *error = nil;
        NSURL *resolved = [NSURL URLByResolvingBookmarkData:row[@"bookmark"]
              options:NSURLBookmarkResolutionWithoutUI | NSURLBookmarkResolutionWithoutMounting
              relativeToURL:nil bookmarkDataIsStale:&stale error:&error];
        BOOL byBookmark = url_matches_identity(resolved, row, i == 0);
        printf("app url item=%lu ref=%d bookmark=%d stale=%d error=%s/%ld\n",
               (unsigned long)i, byID, byBookmark, stale, text(error.domain), (long)error.code);
        valid &= byID && byBookmark;
    }
    return !valid;
}

static int check_app_urls(NSURL *url) {
    NSBundle *app = [NSBundle bundleWithURL:url];
    if (!app.executableURL) return 1;
    NSMutableArray *rows = [NSMutableArray array];
    for (NSURL *entry in @[url, [url URLByAppendingPathComponent:@"Contents/Info.plist"], app.executableURL]) {
        struct stat st;
        if (!entry.fileSystemRepresentation || stat(entry.fileSystemRepresentation, &st)) return 1;
        NSString *ref = entry.fileReferenceURL.absoluteString;
        NSError *error = nil;
        NSData *bookmark = [entry bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil
                                            relativeToURL:nil error:&error];
        if (!ref.length || !bookmark.length) {
            printf("app url encode id=%s item=%lu ref=%d error=%s/%ld\n", text(app.bundleIdentifier),
                   (unsigned long)rows.count, ref.length > 0, text(error.domain), (long)error.code);
            return 1;
        }
        [rows addObject:@{@"dev": @(st.st_dev), @"ino": @(st.st_ino), @"ref": ref, @"bookmark": bookmark}];
    }
    NSData *data = [NSPropertyListSerialization dataWithPropertyList:rows format:NSPropertyListBinaryFormat_v1_0
                                                             options:0 error:NULL];
    NSString *input = [data base64EncodedStringWithOptions:0];
    if (!input.length || input.length > 32768) return 1;
    char *args[] = {"/Library/MineTLV/bundlefiles", "--check-url-transfer", (char *)input.UTF8String, NULL};
    char *env[] = {"HOME=/Users/mine-test", "PATH=/usr/bin:/bin", NULL};
    pid_t child, waited;
    int status = -1;
    int rc = posix_spawn(&child, args[0], NULL, NULL, args, env);
    if (!rc) {
        do { waited = waitpid(child, &status, 0); } while (waited < 0 && errno == EINTR);
        if (waited != child) rc = errno;
    }
    printf("app url transfer id=%s spawn=%d status=%d\n", text(app.bundleIdentifier), rc, status);
    return rc != 0 || status != 0;
}
