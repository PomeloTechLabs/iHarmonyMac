// SPDX-License-Identifier: MIT
// Read-only agreement check for directory-backed macOS volumes.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <sys/attr.h>
#include <sys/mount.h>
#include <sys/sysctl.h>
#include <uuid/uuid.h>
#include <string.h>
#include <stdio.h>
#include <unistd.h>

static int check(const char *path, int root, uuid_t id) {
    struct statfs fs;
    struct attrlist attr = { .bitmapcount = ATTR_BIT_MAP_COUNT,
                             .volattr = ATTR_VOL_INFO | ATTR_VOL_UUID };
    struct { uint32_t size; uuid_t uuid; } out = {0};
    if (statfs(path, &fs) || getattrlist(path, &attr, &out, sizeof out, 0) ||
        out.size != sizeof out || uuid_is_null(out.uuid)) {
        printf("volume identity %s missing attributes\n", path);
        return 1;
    }
    uuid_copy(id, out.uuid);
    const char *dev = fs.f_mntfromname;
    io_service_t service = strncmp(dev, "/dev/", 5) ? IO_OBJECT_NULL :
        IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, dev + 5));
    int media = service && IOObjectConformsTo(service, "IOMedia");
    int volume = media && IOObjectConformsTo(service, "AppleAPFSVolume");
    CFTypeRef value = service ? IORegistryEntryCreateCFProperty(service, CFSTR("UUID"), NULL, 0) : NULL;
    char text[37] = {0};
    uuid_t other;
    int same = value && CFGetTypeID(value) == CFStringGetTypeID() &&
        CFStringGetCString(value, text, sizeof text, kCFStringEncodingASCII) &&
        !uuid_parse(text, other) && !uuid_compare(id, other);
    if (value) CFRelease(value);
    if (service) IOObjectRelease(service);
    int boot = 1;
    if (root) {
        size_t n = 0;
        boot = !sysctlbyname("kern.bootuuid", NULL, &n, NULL, 0) && n == sizeof text &&
               !sysctlbyname("kern.bootuuid", text, &n, NULL, 0) &&
               !uuid_parse(text, other) && !uuid_compare(id, other);
    }
    printf("volume identity %s fs %s from %s media %d volume %d same %d boot %d\n",
           path, fs.f_fstypename, dev, media, volume, same, boot);
    if (root) return strcmp(fs.f_fstypename, "bindfs") || service || !boot ||
                     !(fs.f_flags & MNT_RDONLY);
    return !volume || !same || (fs.f_flags & MNT_RDONLY);
}

int main(void) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    uuid_t system = {0}, data = {0}, link = {0};
    int failed = check("/", 1, system);
    failed |= check("/System/Volumes/Data", 0, data);
    failed |= check("/Library", 0, link);
    return failed || !uuid_compare(system, data) || uuid_compare(link, data);
}
