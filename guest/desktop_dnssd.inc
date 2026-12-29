// SPDX-License-Identifier: GPL-3.0-or-later
// Network.framework DNS-SD getaddrinfo wire format adapted from tiann/iDroid
// guest/dns/idroid-dns.c bd5541f4. The normal local IPC path still goes to
// the HSM host resolver. No DNS packets, network listener or guest DNS overrides.
#include <xpc/xpc.h>
#include <netdb.h>
extern xpc_connection_t make_listener(const char *, dispatch_queue_t,
                                      uint64_t) __asm__("_xpc_connection_create_mach_service");
static void recordAnswer(xpc_object_t results, const char *name, int type, const void *addr, size_t len) {
    xpc_object_t rr = xpc_dictionary_create(NULL, NULL, 0);
    xpc_dictionary_set_uint64(rr, "flags", 2);
    xpc_dictionary_set_uint64(rr, "rclass", 1);
    xpc_dictionary_set_uint64(rr, "interface_index", 0);
    xpc_dictionary_set_int64(rr, "error", addr ? 0 : -65554);
    xpc_dictionary_set_data(rr, "rdata", addr ? addr : "", len);
    xpc_dictionary_set_uint64(rr, "rtype", type);
    xpc_dictionary_set_string(rr, "rname", name);
    xpc_dictionary_set_uint64(rr, "rprotocol", 1);
    xpc_array_append_value(results, rr);
}
static xpc_connection_t dnsListener;
static void startDNS(void) {
    int on = 0;
    size_t size = sizeof on;
    if (sysctlbyname("mine.desktop.dnssd", &on, &size, NULL, 0) || !on)
        return;
    dnsListener = make_listener("com.apple.dnssd.service", NULL, XPC_CONNECTION_MACH_SERVICE_LISTENER);
    if (!dnsListener)
        return;
    xpc_connection_set_event_handler(dnsListener, ^(xpc_object_t remote) {
      if (xpc_get_type(remote) != XPC_TYPE_CONNECTION)
          return;
      xpc_connection_t peer = (xpc_connection_t)remote;
      NSMutableDictionary<NSNumber *, NSObject *> *pending = [NSMutableDictionary dictionary];
      __weak xpc_connection_t weak = peer;
      xpc_connection_set_event_handler(peer, ^(xpc_object_t request) {
        xpc_connection_t conn = weak;
        if (!conn)
            return;
        if (xpc_get_type(request) == XPC_TYPE_ERROR) {
            @synchronized(pending) {
                [pending removeAllObjects];
            }
            xpc_connection_cancel(conn);
            return;
        }
        if (xpc_get_type(request) != XPC_TYPE_DICTIONARY)
            return;
        const char *cmd = xpc_dictionary_get_string(request, "command");
        xpc_object_t args = xpc_dictionary_get_value(request, "params");
        const char *host = args && xpc_get_type(args) == XPC_TYPE_DICTIONARY
                               ? xpc_dictionary_get_string(args, "hostname")
                               : NULL;
        xpc_object_t hostValue = host ? xpc_dictionary_get_value(args, "hostname") : NULL;
        size_t n = hostValue ? xpc_string_get_length(hostValue) : 0;
        if (n > 254 || (n && memchr(host, 0, n)))
            n = 0;
        BOOL lookup = cmd && !strcmp(cmd, "getaddrinfo") && n && n <= 254;
        BOOL stop = cmd && !strcmp(cmd, "stop");
        uint64_t key = xpc_dictionary_get_uint64(request, "id");
        NSObject *token = [NSObject new];
        int err = lookup || stop ? 0 : -65544;
        static unsigned inflight;
        if (lookup) {
            if (__atomic_add_fetch(&inflight, 1, __ATOMIC_RELAXED) > 48) {
                __atomic_sub_fetch(&inflight, 1, __ATOMIC_RELAXED);
                err = -65539;
            }
        }
        @synchronized(pending) {
            if (stop)
                [pending removeObjectForKey:@(key)];
            if (lookup && !err)
                pending[@(key)] = token;
        }
        xpc_object_t reply = xpc_dictionary_create_reply(request);
        if (reply) {
            xpc_dictionary_set_int64(reply, "error", err);
            xpc_connection_send_message(conn, reply);
        }
        if (err || !lookup)
            return;
        BOOL https = xpc_dictionary_get_value(args, "service_scheme") != NULL;
        NSData *name = [NSData dataWithBytes:host length:n + 1];
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
          @autoreleasepool {
              const char *query = [name bytes];
              char fqdn[256];
              snprintf(fqdn, sizeof fqdn, "%s%s", query, query[n - 1] == '.' ? "" : ".");
              struct Answer {
                  uint16_t type, length;
                  unsigned char data[16];
              } addresses[32];
              size_t len = sizeof addresses;
              int rc = sysctlbyname("mine.desktop.dnssd", addresses, &len, (void *)query, n);
              if (rc || len > sizeof addresses || len % sizeof(*addresses))
                  len = 0;
              xpc_object_t results = xpc_array_create(NULL, 0);
              if (https)
                  recordAnswer(results, fqdn, 65, NULL, 0);
              for (int k = 0; k < 2; k++) {
                  int type = k ? 1 : 28;
                  int found = 0;
                  for (size_t i = 0; i < len / sizeof(*addresses); i++) {
                      const struct Answer *a = &addresses[i];
                      if (a->type != type || a->length != (k ? 4 : 16))
                          continue;
                      recordAnswer(results, fqdn, type, a->data, a->length);
                      ++found;
                  }
                  if (!found)
                      recordAnswer(results, fqdn, type, NULL, 0);
              }
              xpc_object_t event = xpc_dictionary_create(NULL, NULL, 0);
              xpc_dictionary_set_uint64(event, "id", key);
              xpc_dictionary_set_value(event, "results", results);
              __atomic_sub_fetch(&inflight, 1, __ATOMIC_RELAXED);
              @synchronized(pending) {
                  if (pending[@(key)] == token) {
                      [pending removeObjectForKey:@(key)];
                      xpc_connection_send_message(conn, event);
                  }
              }
          }
        });
      });
      xpc_connection_resume(peer);
    });
    xpc_connection_resume(dnsListener);
}
