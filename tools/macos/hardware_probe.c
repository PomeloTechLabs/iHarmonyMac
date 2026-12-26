// SPDX-License-Identifier: GPL-3.0-or-later
// Standalone macOS guest diagnostic. Link CoreFoundation, IOKit and CoreAudio.
// With no arguments run all groups. Select one to isolate a blocked daemon.
// Exit 0 means the queries completed. Missing readings are -1, errors are
// Darwin errno (Wi-Fi) or OSStatus (HAL). Never print names, IDs or CF objects.
#include <CoreAudio/CoreAudio.h>
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/ps/IOPSKeys.h>
#include <IOKit/ps/IOPowerSources.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

static int number(CFTypeRef value) {
    int n;
    if (!value) return -1;
    if (CFGetTypeID(value) == CFBooleanGetTypeID()) return CFBooleanGetValue(value);
    if (CFGetTypeID(value) == CFNumberGetTypeID() &&
        CFNumberGetValue(value, kCFNumberIntType, &n) && n >= 0) return n;
    return -1;
}

static int percent(int current, int maximum) {
    if (current < 0 || maximum <= 0 || current > maximum) return -1;
    return (int)((100LL * current + maximum / 2) / maximum);
}

static int property(io_service_t service, CFStringRef key) {
    CFTypeRef value = IORegistryEntryCreateCFProperty(service, key, NULL, 0);
    int n = number(value);
    if (value) CFRelease(value);
    return n;
}

static void iokit(void) {
    io_service_t battery = IOServiceGetMatchingService(kIOMainPortDefault,
                                                      IOServiceMatching("AppleSmartBattery"));
    if (!battery) {
        puts("iokit service=0");
        return;
    }
    int current = property(battery, CFSTR("CurrentCapacity"));
    int maximum = property(battery, CFSTR("MaxCapacity"));
    printf("iokit service=1 present=%d percent=%d external=%d charging=%d full=%d\n",
           property(battery, CFSTR("BatteryInstalled")), percent(current, maximum),
           property(battery, CFSTR("ExternalConnected")), property(battery, CFSTR("IsCharging")),
           property(battery, CFSTR("FullyCharged")));
    IOObjectRelease(battery);
}

static void iops(void) {
    CFTypeRef info = IOPSCopyPowerSourcesInfo();
    CFArrayRef list = info ? IOPSCopyPowerSourcesList(info) : NULL;
    int batteries = 0, unreadable = 0;
    for (CFIndex i = 0; list && i < CFArrayGetCount(list); ++i) {
        CFDictionaryRef entry = IOPSGetPowerSourceDescription(info, CFArrayGetValueAtIndex(list, i));
        CFTypeRef type = entry ? CFDictionaryGetValue(entry, CFSTR(kIOPSTypeKey)) : NULL;
        if (!type) {
            ++unreadable;
            continue;
        }
        if (!CFEqual(type, CFSTR(kIOPSInternalBatteryType))) continue;
        ++batteries;
        int current = number(CFDictionaryGetValue(entry, CFSTR(kIOPSCurrentCapacityKey)));
        int maximum = number(CFDictionaryGetValue(entry, CFSTR(kIOPSMaxCapacityKey)));
        CFTypeRef state = CFDictionaryGetValue(entry, CFSTR(kIOPSPowerSourceStateKey));
        int ac = -1;
        if (state && CFEqual(state, CFSTR(kIOPSACPowerValue))) ac = 1;
        if (state && CFEqual(state, CFSTR(kIOPSBatteryPowerValue))) ac = 0;
        printf("iops present=%d percent=%d external=%d charging=%d\n",
               number(CFDictionaryGetValue(entry, CFSTR(kIOPSIsPresentKey))), percent(current, maximum),
               ac, number(CFDictionaryGetValue(entry, CFSTR(kIOPSIsChargingKey))));
    }
    printf("iops snapshot=%d list=%d internal=%d unreadable=%d\n",
           info != NULL, list != NULL, list ? batteries : -1, unreadable);
    if (list) CFRelease(list);
    if (info) CFRelease(info);
}

// The scalar, class, scope, element, mute value and object ID are all 32 bits.
static OSStatus read32(AudioObjectID obj, AudioObjectPropertyAddress addr, void *value) {
    UInt32 size = 4;
    OSStatus status = AudioObjectGetPropertyData(obj, &addr, 0, NULL, &size, value);
    if (!status && size != 4) return kAudioHardwareBadPropertySizeError;
    return status;
}

static OSStatus global(AudioObjectID obj, AudioObjectPropertySelector key, void *value) {
    AudioObjectPropertyAddress addr = {key, kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    return read32(obj, addr, value);
}

static void level(AudioObjectID obj, AudioObjectPropertySelector key, int device, int mute) {
    AudioObjectPropertyAddress addr = {key, device ? kAudioObjectPropertyScopeOutput
                                                 : kAudioObjectPropertyScopeGlobal,
                                       kAudioObjectPropertyElementMain};
    UInt32 flag = 0;
    Float32 scalar = 0;
    Boolean writable = false;
    OSStatus status = read32(obj, addr, mute ? (void *)&flag : (void *)&scalar);
    OSStatus check = AudioObjectIsPropertySettable(obj, &addr, &writable);
    int value = -1;
    if (!status && mute && flag <= 1) value = (int)flag;
    if (!status && !mute && scalar >= 0 && scalar <= 1) value = (int)(scalar * 100 + 0.5f);
    printf("hal %s %s=%d status=%d settable=%d\n", device ? "device" : "control",
           mute ? "mute" : "volume_percent", value, (int)status, check ? -1 : !!writable);
}

static void controls(AudioObjectID device, int owned) {
    AudioObjectPropertyAddress addr = {owned ? kAudioObjectPropertyOwnedObjects
                                             : kAudioObjectPropertyControlList,
                                       kAudioObjectPropertyScopeGlobal, kAudioObjectPropertyElementMain};
    AudioClassID filter = kAudioControlClassID;
    UInt32 filter_size = owned ? sizeof(filter) : 0;
    const void *qualifier = owned ? &filter : NULL;
    AudioObjectID ids[64];
    UInt32 size = 0;
    OSStatus status = AudioObjectGetPropertyDataSize(device, &addr, filter_size, qualifier, &size);
    if (!status && (size > sizeof(ids) || size % sizeof(ids[0]))) status = kAudioHardwareBadPropertySizeError;
    if (!status && size) {
        UInt32 capacity = size;
        status = AudioObjectGetPropertyData(device, &addr, filter_size, qualifier, &size, ids);
        if (!status && (size > capacity || size % sizeof(ids[0]))) status = kAudioHardwareBadPropertySizeError;
    }
    printf("hal %s count=%d status=%d\n", owned ? "owned_controls" : "control_list",
           status ? -1 : (int)(size / sizeof(ids[0])), (int)status);
    if (status) return;
    int volume = 0, mute = 0, unreadable = 0;
    for (size_t i = 0; i < size / sizeof(ids[0]); ++i) {
        AudioClassID cls;
        AudioObjectPropertyScope scope;
        AudioObjectPropertyElement element;
        if (global(ids[i], kAudioObjectPropertyClass, &cls) ||
            global(ids[i], kAudioControlPropertyScope, &scope) ||
            global(ids[i], kAudioControlPropertyElement, &element)) {
            ++unreadable;
            continue;
        }
        if (scope != kAudioObjectPropertyScopeOutput || element != kAudioObjectPropertyElementMain) continue;
        if (cls == kAudioVolumeControlClassID) {
            ++volume;
            level(ids[i], kAudioLevelControlPropertyScalarValue, 0, 0);
        } else if (cls == kAudioMuteControlClassID) {
            ++mute;
            level(ids[i], kAudioBooleanControlPropertyValue, 0, 1);
        }
    }
    printf("hal main_volume=%d main_mute=%d unreadable=%d\n", volume, mute, unreadable);
}

static void audio(void) {
    AudioObjectID device = kAudioObjectUnknown;
    OSStatus status = global(kAudioObjectSystemObject, kAudioHardwarePropertyDefaultOutputDevice, &device);
    printf("hal default_output=%d status=%d\n", status ? -1 : device != kAudioObjectUnknown, (int)status);
    if (status || device == kAudioObjectUnknown) return;
    level(device, kAudioDevicePropertyVolumeScalar, 1, 0);
    level(device, kAudioDevicePropertyMute, 1, 1);
    controls(device, 0);
    controls(device, 1);
}

// Mirror kernel/mac_wifi.h. Only read-only GETs on live guest interfaces.
// An unknown state (including ENOTSUP under a VPN) never implies disconnection.
struct wifi_request {
    char name[16];
    int32_t type, value;
    uint32_t length;
    uint64_t data;
};
_Static_assert(sizeof(struct wifi_request) == 40 && offsetof(struct wifi_request, data) == 32,
               "Darwin arm64 apple80211req");

static int wifi_name(const char *name) {
    if (!name || (strncmp(name, "wlan", 4) && strncmp(name, "wifi", 4))) return 0;
    size_t len = strlen(name);
    if (len < 5 || len > 7 || (name[4] == '0' && len > 5)) return 0;
    int unit = 0;
    for (size_t i = 4; i < len; ++i) {
        if (name[i] < '0' || name[i] > '9') return 0;
        unit = 10 * unit + name[i] - '0';
    }
    return unit <= 255;
}

static void wifi(void) {
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list)) {
        printf("wifi enumeration_errno=%d\n", errno);
        return;
    }
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        printf("wifi socket_errno=%d\n", errno);
        freeifaddrs(list);
        return;
    }
    int count = 0;
    for (struct ifaddrs *it = list; it; it = it->ifa_next) {
        // AF_LINK gives one entry per interface even with multiple IP addresses.
        if (!it->ifa_addr || it->ifa_addr->sa_family != AF_LINK ||
            (it->ifa_flags & (IFF_LOOPBACK | IFF_POINTOPOINT)) || !wifi_name(it->ifa_name)) continue;
        ++count;
        uint32_t power[6] = {0};
        int32_t state[2] = {0};
        struct wifi_request p = {.type = 19, .length = sizeof(power), .data = (uintptr_t)power};
        struct wifi_request s = {.type = 13, .length = sizeof(state), .data = (uintptr_t)state};
        struct wifi_request m = {.type = 15, .value = -1};
        struct wifi_request a = {.type = 21, .value = -1};
        strlcpy(p.name, it->ifa_name, sizeof(p.name));
        strlcpy(s.name, it->ifa_name, sizeof(s.name));
        strlcpy(m.name, it->ifa_name, sizeof(m.name));
        strlcpy(a.name, it->ifa_name, sizeof(a.name));
        int pe = ioctl(fd, 0xc02869c9UL, &p) ? errno : 0;
        int se = ioctl(fd, 0xc02869c9UL, &s) ? errno : 0;
        int me = ioctl(fd, 0xc02869c9UL, &m) ? errno : 0;
        int ae = ioctl(fd, 0xc02869c9UL, &a) ? errno : 0;
        int on = !pe && power[0] == 1 && power[1] == 1 && power[2] <= 1 ? (int)power[2] : -1;
        int link = !se && state[0] == 1 && state[1] == s.value &&
                   (s.value == 0 || s.value == 4) ? s.value : -1;
        printf("wifi power=%d power_errno=%d state=%d state_errno=%d mode=%d mode_errno=%d "
               "association=%d association_errno=%d\n", on, pe, link, se, me ? -1 : m.value, me,
               ae ? -1 : a.value, ae);
    }
    printf("wifi interfaces=%d\n", count);
    close(fd);
    freeifaddrs(list);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    const struct { const char *name; void (*run)(void); } groups[] = {
        {"iokit", iokit}, {"iops", iops}, {"wifi", wifi}, {"audio", audio}
    };
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); ++i) {
        if (argc == 1 || (argc == 2 && !strcmp(argv[1], groups[i].name))) {
            groups[i].run();
            if (argc == 2) return 0;
        }
    }
    if (argc == 1) return 0;
    fputs("usage: hardware-probe [iokit|iops|wifi|audio]\n", stderr);
    return 2;
}
