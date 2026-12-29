// SPDX-License-Identifier: GPL-3.0-or-later
// Publish the host's default link to configd on the independent desktop.
// configd owns the global keys and decides which service is primary.
#import <Foundation/Foundation.h>
#import <SystemConfiguration/SystemConfiguration.h>
#include <arpa/inet.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <sys/sysctl.h>
#include <unistd.h>
#ifdef MINE_LAUNCHD_SESSION_TRIAL
#include "launchd_session.h"
#endif

static NSString *const prefix = @"State:/Network/Service/DE6D9159-0C75-4030-B212-243FF9F55E50/";

static BOOL valid(NSString *value, int family) {
    unsigned char bytes[16];
    return [value isKindOfClass:NSString.class] && value.length < INET6_ADDRSTRLEN &&
        strlen(value.UTF8String) == value.length &&
        inet_pton(family, value.UTF8String, bytes) == 1 &&
        memcmp(bytes, (unsigned char[16]){0}, family == AF_INET ? 4 : 16);
}

static NSDictionary *snapshot(NSString **activeInterface, BOOL *validated, BOOL *wifi) {
    char json[2048];
    size_t len = sizeof json;
    if (sysctlbyname("mine.desktop.network", json, &len, NULL, 0) || !len) return nil;
    NSDictionary *state = [NSJSONSerialization JSONObjectWithData:
        [NSData dataWithBytes:json length:len] options:0 error:NULL];
    if (![state isKindOfClass:NSDictionary.class]) return nil;
    NSString *name = state[@"name"];
    if (![name isKindOfClass:NSString.class] || !name.length || name.length >= IFNAMSIZ ||
        strlen(name.UTF8String) != name.length) return @{};

    // Do not publish a stale address after a link change. Always confirm the
    // interface/address pair against the live Darwin route snapshot.
    struct ifaddrs *list = NULL;
    if (getifaddrs(&list)) return nil;
    NSString *mask = nil;
    for (struct ifaddrs *p = list; p; p = p->ifa_next) {
        if (!p->ifa_name || !p->ifa_addr || !p->ifa_netmask || p->ifa_addr->sa_family != AF_INET ||
            p->ifa_netmask->sa_family != AF_INET || !(p->ifa_flags & IFF_UP) ||
            (p->ifa_flags & IFF_LOOPBACK) || strcmp(p->ifa_name, name.UTF8String)) continue;
        char addr[INET_ADDRSTRLEN], net[INET_ADDRSTRLEN];
        if (inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_addr)->sin_addr, addr, sizeof addr) &&
            inet_ntop(AF_INET, &((struct sockaddr_in *)p->ifa_netmask)->sin_addr, net, sizeof net) &&
            [@(addr) isEqual:state[@"address"]]) {
            mask = @(net);
            if ((p->ifa_flags & IFF_RUNNING) && !strchr(p->ifa_name, '/'))
                *activeInterface = name;
            break;
        }
    }
    freeifaddrs(list);
    if (!mask || !valid(state[@"address"], AF_INET)) {
        *activeInterface = nil;
        return @{};
    }
    *wifi = [state[@"wifi"] isEqual:@YES];
    NSMutableDictionary *ipv4 = [@{@"InterfaceName": name, @"Addresses": @[state[@"address"]],
                                     @"SubnetMasks": @[mask]} mutableCopy];
    // NetworkKit may validate a route without exporting an IPv4 gateway.
    // Keep validation tied to the live address, never invent a router.
    *validated = *activeInterface != nil && [state[@"validated"] isEqual:@YES];
    if (valid(state[@"router"], AF_INET)) ipv4[@"Router"] = state[@"router"];
    NSMutableDictionary *values = [NSMutableDictionary dictionary];
    values[[prefix stringByAppendingString:@"IPv4"]] = ipv4;
    NSMutableArray *servers = [NSMutableArray array];
    if ([state[@"dns"] isKindOfClass:NSArray.class]) {
        for (NSString *server in state[@"dns"]) {
            if (valid(server, AF_INET) || valid(server, AF_INET6)) [servers addObject:server];
        }
    }
    if (servers.count)
        values[[prefix stringByAppendingString:@"DNS"]] = @{@"ServerAddresses": servers};
    return values;
}

static BOOL publish(SCDynamicStoreRef store, NSDictionary *wanted) {
    NSMutableArray *removed = [NSMutableArray array];
    NSMutableDictionary *changed = [NSMutableDictionary dictionary];
    for (NSString *entity in @[@"IPv4", @"DNS"]) {
        NSString *key = [prefix stringByAppendingString:entity];
        id prior = CFBridgingRelease(SCDynamicStoreCopyValue(store, (__bridge CFStringRef)key));
        if (wanted[key] && ![wanted[key] isEqual:prior]) changed[key] = wanted[key];
        if (!wanted[key] && prior) [removed addObject:key];
    }
    if (!changed.count && !removed.count) return YES;
    return SCDynamicStoreSetMultiple(store, (__bridge CFDictionaryRef)changed,
                                    (__bridge CFArrayRef)removed, NULL);
}

// A standalone IPv4 service supplies a route, but leaves the Wi-Fi service
// in Settings without an address. Resolve only the current configuration's
// unique AirPort service for the verified BSD device. No preference writes.
static NSString *wifi_service(SCDynamicStoreRef store, NSString *name) {
    if (![name hasPrefix:@"wlan"] && ![name hasPrefix:@"wifi"]) return nil;
    NSArray *patterns = @[@"^Setup:/Network/Service/[^/]+/Interface$",
                          @"^Setup:/Network/Service/[^/]+/IPv4$",
                          @"^Setup:/Network/Service/[^/]+/DNS$"];
    NSDictionary *interfaces = CFBridgingRelease(SCDynamicStoreCopyMultiple(
        store, NULL, (__bridge CFArrayRef)patterns));
    NSString *match = nil;
    for (NSString *key in interfaces) {
        NSDictionary *info = interfaces[key];
        if (![info isKindOfClass:NSDictionary.class] || ![info[@"DeviceName"] isEqual:name] ||
            ![info[@"Hardware"] isEqual:@"AirPort"] || ![info[@"Type"] isEqual:@"Ethernet"]) continue;
        NSArray *parts = [key componentsSeparatedByString:@"/"];
        if (match || parts.count != 5 || ![parts[3] length]) return nil;
        match = parts[3];
    }
    if (!match) return nil;
    // An idle manual service may have no State keys at all. Respect its
    // configuration even before configd starts applying its addresses.
    NSString *base = [NSString stringWithFormat:@"Setup:/Network/Service/%@/", match];
    NSDictionary *ip = interfaces[[base stringByAppendingString:@"IPv4"]];
    NSDictionary *dns = interfaces[[base stringByAppendingString:@"DNS"]];
    if (ip && (![ip isKindOfClass:NSDictionary.class] ||
               ![ip[@"ConfigMethod"] isEqual:@"DHCP"] || ip[@"Addresses"] || ip[@"Router"])) return nil;
    if (dns && (![dns isKindOfClass:NSDictionary.class] || dns.count)) return nil;
    return match;
}

// A successful store write does not mean configd has selected this service.
// Retain the independent route until both global results are current.
static BOOL wifi_primary(SCDynamicStoreRef store, NSString *service, NSString *active, NSDictionary *state) {
    NSString *ipKey = @"State:/Network/Global/IPv4";
    NSString *dnsKey = @"State:/Network/Global/DNS";
    NSArray *keys = @[ipKey, dnsKey];
    NSDictionary *global = CFBridgingRelease(SCDynamicStoreCopyMultiple(
        store, (__bridge CFArrayRef)keys, NULL));
    NSDictionary *ip = global[ipKey];
    if (![ip isKindOfClass:NSDictionary.class] || ![ip[@"PrimaryService"] isEqual:service] ||
        ![ip[@"PrimaryInterface"] isEqual:active]) return NO;
    NSArray *expected = state[[prefix stringByAppendingString:@"DNS"]][@"ServerAddresses"];
    if (!expected.count) return YES;
    NSDictionary *dns = global[dnsKey];
    return [dns isKindOfClass:NSDictionary.class] && [dns[@"ServerAddresses"] isEqual:expected];
}

// Temporary values disappear on disconnect, helper exit or a handover.
// If another session has updated a key, it owns that value. Do not delete
// it or replace the service's DNS with the host's. Fall back to the
// independent service if either key conflicts or configd is restarting.
static BOOL publish_wifi(SCDynamicStoreRef store, NSString *active, NSDictionary *state) {
    static SCDynamicStoreRef session;
    static NSDictionary *previous;
    NSString *service = store && active ? wifi_service(store, active) : nil;
    NSMutableDictionary *wanted = [NSMutableDictionary dictionary];
    if (service) {
        for (NSString *entity in @[@"IPv4", @"DNS"]) {
            id value = state[[prefix stringByAppendingString:entity]];
            if (value) {
                NSString *key = CFBridgingRelease(SCDynamicStoreKeyCreateNetworkServiceEntity(
                    NULL, kSCDynamicStoreDomainState, (__bridge CFStringRef)service, (__bridge CFStringRef)entity));
                if (!key) {
                    [wanted removeAllObjects];
                    break;
                }
                wanted[key] = value;
            }
        }
    }
    if (session && ![previous isEqual:wanted]) {
        CFRelease(session);
        session = NULL;
        previous = nil;
    }
    if (!wanted.count) return NO;
    if (!session) session = SCDynamicStoreCreate(NULL, CFSTR("dev.mine.desktop.wifi"), NULL, NULL);
    if (!session) return NO;
    NSMutableArray *missing = [NSMutableArray array];
    for (NSString *key in wanted) {
        CFStringRef ref = (__bridge CFStringRef)key;
        id prior = CFBridgingRelease(SCDynamicStoreCopyValue(session, ref));
        if ([prior isEqual:wanted[key]]) continue;
        if (prior || SCError() != kSCStatusNoKey) goto conflict;
        [missing addObject:key];
    }
    for (NSString *key in missing) {
        if (!SCDynamicStoreAddTemporaryValue(session, (__bridge CFStringRef)key,
                                              (__bridge CFDictionaryRef)wanted[key])) goto conflict;
    }
    previous = [wanted copy];
    return wifi_primary(store, service, active, state);
conflict:
    CFRelease(session);
    session = NULL;
    previous = nil;
    return NO;
}

// configd already owns the interface list, addresses, routes and resolvers.
// Supply a missing Link only for the verified host default. A separate store
// owns our temporary value and drops it on disconnect, switch or process exit.
// Never overwrite a driver's existing Link record.
static void publish_link(NSString *name) {
    static SCDynamicStoreRef session;
    static NSString *current;
    NSString *key = name ? CFBridgingRelease(SCDynamicStoreKeyCreateNetworkInterfaceEntity(
        NULL, kSCDynamicStoreDomainState, (__bridge CFStringRef)name, kSCEntNetLink)) : nil;
    if (session && ![current isEqual:key]) {
        CFRelease(session);
        session = NULL;
        current = nil;
    }
    if (!key) return;
    if (!session) session = SCDynamicStoreCreate(NULL, CFSTR("dev.mine.desktop.link"), NULL, NULL);
    if (!session) return;
    current = key;
    CFStringRef ref = (__bridge CFStringRef)key;
    CFPropertyListRef prior = SCDynamicStoreCopyValue(session, ref);
    if (prior) {
        CFRelease(prior);
    } else if (SCError() == kSCStatusNoKey) {
        NSDictionary *link = @{(__bridge NSString *)kSCPropNetLinkActive: @YES};
        SCDynamicStoreAddTemporaryValue(session, ref, (__bridge CFDictionaryRef)link);
    }
}

// Let the guest's own Network framework serialize its resolver, just as
// configd does. A missing optional API must not stop the console bridge.
extern id nw_resolver_config_create(void) __attribute__((weak_import,ns_returns_retained));
extern void nw_resolver_config_add_name_server(id, const char *) __attribute__((weak_import));
extern CFDataRef nw_resolver_config_copy_plist_data_ref(id) __attribute__((weak_import,cf_returns_retained));

static NSData *resolver_data(NSArray<NSString *> *servers) {
    static NSArray *last;
    static NSData *data;
    if (!servers.count || !nw_resolver_config_create || !nw_resolver_config_add_name_server ||
        !nw_resolver_config_copy_plist_data_ref) return nil;
    if ([last isEqual:servers]) return data;
    id config = nw_resolver_config_create();
    if (!config) return nil;
    for (NSString *server in servers) nw_resolver_config_add_name_server(config,server.UTF8String);
    data = CFBridgingRelease(nw_resolver_config_copy_plist_data_ref(config));
    last = data.length ? [servers copy] : nil;
    return data;
}

static void publish_path(NSString *active, NSDictionary *state, BOOL validated) {
    struct {
        uint32_t index, source, internet;
        uint8_t bytes[2048];
    } path = {};
    size_t size = 12;
    if (active && (path.index=if_nametoindex(active.UTF8String))) {
        NSString *address = [state[[prefix stringByAppendingString:@"IPv4"]][@"Addresses"] firstObject];
        if (address && inet_pton(AF_INET,address.UTF8String,&path.source)==1) {
            path.internet = validated ? 1 : 0;
            NSData *dns = resolver_data(state[[prefix stringByAppendingString:@"DNS"]][@"ServerAddresses"]);
            if (dns.length && dns.length<=sizeof path.bytes) {
                memcpy(path.bytes,dns.bytes,dns.length);
                size+=dns.length;
            }
        }
    }
    sysctlbyname("mine.desktop.resolver",NULL,NULL,&path,size);
}

#include "desktop_dnssd.inc"

int main(void) {
    @autoreleasepool { startDNS(); }
    SCDynamicStoreRef store = NULL;
    unsigned failures = 0;
    for (;;) {
#ifdef MINE_LAUNCHD_SESSION_TRIAL
        observe_console();
#endif
        @autoreleasepool {
            if (!store) store = SCDynamicStoreCreate(NULL, CFSTR("dev.mine.desktop.network"), NULL, NULL);
            NSString *activeInterface = nil;
            BOOL validated = NO, wifi = NO;
            NSDictionary *state = snapshot(&activeInterface,&validated,&wifi);
            // A failed read says nothing about the link. Keep the last
            // lease for one retry. A verified disconnect is an empty
            // dictionary and clears it immediately.
            if (!state && ++failures == 1) {
                sleep(1);
                continue;
            }
            if (!state) state = @{};
            failures = 0;
            BOOL attached = publish_wifi(store, wifi ? activeInterface : nil, state);
            BOOL published = store && state && publish(store, attached ? @{} : state);
            publish_path(published ? activeInterface : nil,state,validated);
            publish_link(published ? activeInterface : nil);
            if (store && state && !published) {
                CFRelease(store);
                store = NULL;
            }
        }
        sleep(store ? 5 : 15);
    }
}
