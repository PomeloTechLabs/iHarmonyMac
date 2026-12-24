// SPDX-License-Identifier: GPL-3.0-or-later
// CFMachPort copies its v0 context synchronously. Pass the original info
// unchanged so that the framework retains, releases and invalidates it.
// In particular CreateWithPort can return an existing port, ignoring all
// the new callbacks. No table of port names or extra retain is needed.
#include <CoreFoundation/CoreFoundation.h>
#include <CoreFoundation/CFFileDescriptor.h>
#include <stdint.h>

#if defined(MINE_SOURCE_REGISTER) != defined(__arm64e__)
#error Wrong target ABI
#endif
#if !defined(MINE_SOURCE_CALL)
typedef struct {
    void *info;
    uintptr_t retain, release, describe;
    Boolean cfRetain, cfRelease, cfDescribe;
} ClientContext;

// The SDK copies these v0 contexts synchronously. No CF object or
// callback is retained by the bridge. Descriptor hooks have mutable
// signatures, unlike the const-qualified socket and Mach port hooks.
typedef enum { NewSocket, NativeSocket, BoundSocket, ConnectedSocket } SocketKind;
typedef struct {
    SocketKind kind;
    SInt32 family, type, protocol;
    CFSocketNativeHandle fd;
    const CFSocketSignature *signature;
    CFTimeInterval timeout;
} SocketRequest;

extern CFFileDescriptorRef mine_fd_create(CFAllocatorRef,CFFileDescriptorNativeDescriptor,
                                          Boolean,uintptr_t,const ClientContext *);
extern CFSocketRef mine_socket_create(CFAllocatorRef,const SocketRequest *,CFOptionFlags,
                                      uintptr_t,const ClientContext *);
extern CFMachPortRef mine_port_create(CFAllocatorRef,Boolean,mach_port_t,uintptr_t,
                                      const ClientContext *,Boolean *);
extern void mine_port_set_expiry(CFMachPortRef,uintptr_t);
extern uintptr_t mine_port_get_expiry(CFMachPortRef);

#if defined(MINE_SOURCE_REGISTER)
#include "native_c_callback.h"
static Boolean register_context(const ClientContext *src,CFMachPortContext *c) {
    c->info=src->info;
    if (src->cfRetain) c->retain=CFRetain;
    else MINE_REGISTER_C_CALLBACK(c->retain,src->retain,return false);
    if (src->cfRelease) c->release=CFRelease;
    else MINE_REGISTER_C_CALLBACK(c->release,src->release,return false);
    if (src->cfDescribe) c->copyDescription=CFCopyDescription;
    else MINE_REGISTER_C_CALLBACK(c->copyDescription,src->describe,return false);
    return true;
}

CFFileDescriptorRef mine_fd_create(CFAllocatorRef a,CFFileDescriptorNativeDescriptor fd,
                                    Boolean close,uintptr_t fn,const ClientContext *src) {
    CFFileDescriptorCallBack callback;
    CFFileDescriptorContext c={0};
    MINE_REGISTER_C_CALLBACK(callback,fn,return NULL);
    if (src) {
        c.info=src->info;
        MINE_REGISTER_C_CALLBACK(c.retain,src->retain,return NULL);
        MINE_REGISTER_C_CALLBACK(c.release,src->release,return NULL);
        MINE_REGISTER_C_CALLBACK(c.copyDescription,src->describe,return NULL);
    }
    return CFFileDescriptorCreate(a,fd,close,callback,src?&c:NULL);
}

CFSocketRef mine_socket_create(CFAllocatorRef a,const SocketRequest *r,CFOptionFlags flags,
                                uintptr_t fn,const ClientContext *src) {
    CFSocketCallBack callback;
    MINE_REGISTER_C_CALLBACK(callback,fn,return NULL);
    CFMachPortContext c={0};
    if (src && !register_context(src,&c)) return NULL;
    CFSocketContext socket={0,c.info,c.retain,c.release,c.copyDescription};
    CFSocketContext *context=src?&socket:NULL;
    switch (r->kind) {
    case NewSocket:
        return CFSocketCreate(a,r->family,r->type,r->protocol,flags,callback,context);
    case NativeSocket:
        return CFSocketCreateWithNative(a,r->fd,flags,callback,context);
    case BoundSocket:
        return CFSocketCreateWithSocketSignature(a,r->signature,flags,callback,context);
    case ConnectedSocket:
        return CFSocketCreateConnectedToSocketSignature(a,r->signature,flags,callback,context,r->timeout);
    }
    return NULL;
}

CFMachPortRef mine_port_create(CFAllocatorRef a,Boolean existing,mach_port_t port,
                               uintptr_t fn,const ClientContext *src,Boolean *dispose) {
    CFMachPortCallBack callback;
    CFMachPortContext c={0};
    MINE_REGISTER_C_CALLBACK(callback,fn,goto invalid);
    if (src && !register_context(src,&c)) goto invalid;
    return existing ? CFMachPortCreateWithPort(a,port,callback,src?&c:NULL,dispose)
                    : CFMachPortCreate(a,callback,src?&c:NULL,dispose);
invalid:
    if (dispose) *dispose=true;
    return NULL;
}
void mine_port_set_expiry(CFMachPortRef p,uintptr_t fn) {
    CFMachPortInvalidationCallBack callback;
    MINE_REGISTER_C_CALLBACK(callback,fn,return);
    CFMachPortSetInvalidationCallBack(p,callback);
}
uintptr_t mine_port_get_expiry(CFMachPortRef p) {
    CFMachPortInvalidationCallBack callback=CFMachPortGetInvalidationCallBack(p);
    // Authenticate the SDK result before returning its plain C address.
    if (!callback) return 0;
    return (uintptr_t)ptrauth_auth_data((void *)callback,ptrauth_key_function_pointer,0);
}
#else
static ClientContext pack_context(void *info,const void *(*retain)(const void *),
                                  void (*release)(const void *),CFStringRef (*describe)(const void *)) {
    return (ClientContext){info,(uintptr_t)retain,(uintptr_t)release,(uintptr_t)describe,
                           retain==CFRetain,release==CFRelease,describe==CFCopyDescription};
}

CFFileDescriptorRef CFFileDescriptorCreate(CFAllocatorRef a,CFFileDescriptorNativeDescriptor fd,
                                            Boolean close,CFFileDescriptorCallBack fn,
                                            const CFFileDescriptorContext *c) {
    if (c && c->version) return NULL;
    ClientContext src={0};
    if (c) src=(ClientContext){.info=c->info,.retain=(uintptr_t)c->retain,
        .release=(uintptr_t)c->release,.describe=(uintptr_t)c->copyDescription};
    return mine_fd_create(a,fd,close,(uintptr_t)fn,c?&src:NULL);
}

static CFSocketRef create_socket(CFAllocatorRef a,SocketRequest r,CFOptionFlags flags,
                                  CFSocketCallBack fn,const CFSocketContext *c) {
    if (c && c->version) return NULL;
    ClientContext src={0};
    if (c) src=pack_context(c->info,c->retain,c->release,c->copyDescription);
    return mine_socket_create(a,&r,flags,(uintptr_t)fn,c?&src:NULL);
}
CFSocketRef CFSocketCreate(CFAllocatorRef a,SInt32 family,SInt32 type,SInt32 protocol,
                            CFOptionFlags flags,CFSocketCallBack fn,const CFSocketContext *c) {
    SocketRequest r={.kind=NewSocket,.family=family,.type=type,.protocol=protocol};
    return create_socket(a,r,flags,fn,c);
}
CFSocketRef CFSocketCreateWithNative(CFAllocatorRef a,CFSocketNativeHandle fd,
                                      CFOptionFlags flags,CFSocketCallBack fn,const CFSocketContext *c) {
    return create_socket(a,(SocketRequest){.kind=NativeSocket,.fd=fd},flags,fn,c);
}
CFSocketRef CFSocketCreateWithSocketSignature(CFAllocatorRef a,const CFSocketSignature *signature,
                                               CFOptionFlags flags,CFSocketCallBack fn,const CFSocketContext *c) {
    return create_socket(a,(SocketRequest){.kind=BoundSocket,.signature=signature},flags,fn,c);
}
CFSocketRef CFSocketCreateConnectedToSocketSignature(CFAllocatorRef a,const CFSocketSignature *signature,
    CFOptionFlags flags,CFSocketCallBack fn,const CFSocketContext *c,CFTimeInterval timeout) {
    SocketRequest r={.kind=ConnectedSocket,.signature=signature,.timeout=timeout};
    return create_socket(a,r,flags,fn,c);
}

static CFMachPortRef create(CFAllocatorRef a,Boolean existing,mach_port_t port,
                            CFMachPortCallBack fn,CFMachPortContext *c,Boolean *dispose) {
    ClientContext src={0};
    if (c) {
        if (c->version) {
            if (dispose) *dispose=true;
            return NULL;
        }
        src=pack_context(c->info,c->retain,c->release,c->copyDescription);
    }
    return mine_port_create(a,existing,port,(uintptr_t)fn,c?&src:NULL,dispose);
}
CFMachPortRef CFMachPortCreate(CFAllocatorRef a,CFMachPortCallBack fn,
                               CFMachPortContext *c,Boolean *dispose) {
    return create(a,false,MACH_PORT_NULL,fn,c,dispose);
}
CFMachPortRef CFMachPortCreateWithPort(CFAllocatorRef a,mach_port_t port,CFMachPortCallBack fn,
                                       CFMachPortContext *c,Boolean *dispose) {
    return create(a,true,port,fn,c,dispose);
}
void CFMachPortSetInvalidationCallBack(CFMachPortRef p,CFMachPortInvalidationCallBack fn) {
    mine_port_set_expiry(p,(uintptr_t)fn);
}
CFMachPortInvalidationCallBack CFMachPortGetInvalidationCallBack(CFMachPortRef p) {
    return (CFMachPortInvalidationCallBack)mine_port_get_expiry(p);
}
// GetContext is re-exported unmodified. CF returns the client's original
// info and opaque fields which are not necessarily callable addresses.
#endif
#endif
