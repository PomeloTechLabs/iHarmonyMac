// SPDX-License-Identifier: GPL-3.0-or-later
// The two slices of <malloc/malloc.h> have different function pointer ABIs.
// Only the producing slice ever reads a client's callbacks. The other slice
// builds a stable SDK table of its own, using typed functions, in final
// storage (introspection pointers are address diversified). No signed fields
// cross this boundary. Never allocate, log, or look up symbols in a callback.
#pragma once
#include <malloc/malloc.h>
#include <mach/mach.h>

typedef malloc_zone_t Zone;
typedef malloc_introspection_t Tools;
struct ZoneView {
    Zone api;  // must stay first
    Tools tools;
    Zone *owner;
};

// SDK version, field, result, parameters and arguments after translation.
// Keep optional methods null and never read past an older zone's last field.
#define ZONE_METHODS(F) \
    F(0,size,size_t,(Zone *z,const void *p),(owner,p)) \
    F(0,malloc,void *,(Zone *z,size_t n),(owner,n)) \
    F(0,calloc,void *,(Zone *z,size_t n,size_t s),(owner,n,s)) \
    F(0,valloc,void *,(Zone *z,size_t n),(owner,n)) \
    F(0,free,void,(Zone *z,void *p),(owner,p)) \
    F(0,realloc,void *,(Zone *z,void *p,size_t n),(owner,p,n)) \
    F(0,destroy,void,(Zone *z),(owner)) \
    F(0,batch_malloc,unsigned,(Zone *z,size_t n,void **ptrs,unsigned k),(owner,n,ptrs,k)) \
    F(0,batch_free,void,(Zone *z,void **ptrs,unsigned k),(owner,ptrs,k)) \
    F(5,memalign,void *,(Zone *z,size_t a,size_t n),(owner,a,n)) \
    F(6,free_definite_size,void,(Zone *z,void *p,size_t n),(owner,p,n)) \
    F(8,pressure_relief,size_t,(Zone *z,size_t n),(owner,n)) \
    F(10,claimed_address,boolean_t,(Zone *z,void *p),(owner,p)) \
    F(13,try_free_default,void,(Zone *z,void *p),(owner,p)) \
    F(15,malloc_with_options,void *,(Zone *z,size_t a,size_t n,uint64_t o),(owner,a,n,o)) \
    F(16,malloc_type_malloc,void *,(Zone *z,size_t n,malloc_type_id_t t),(owner,n,t)) \
    F(16,malloc_type_calloc,void *,(Zone *z,size_t n,size_t s,malloc_type_id_t t),(owner,n,s,t)) \
    F(16,malloc_type_realloc,void *,(Zone *z,void *p,size_t n,malloc_type_id_t t),(owner,p,n,t)) \
    F(16,malloc_type_memalign,void *,(Zone *z,size_t a,size_t n,malloc_type_id_t t),(owner,a,n,t)) \
    F(16,malloc_type_malloc_with_options,void *,(Zone *z,size_t a,size_t n,uint64_t o,malloc_type_id_t t),(owner,a,n,o,t))

// Only local, zone-bound diagnostics. Remote task readers, recorders and
// discharge enumeration blocks require their own callback lifetimes.
#define ZONE_TOOLS(F) \
    F(0,good_size,size_t,(Zone *z,size_t n),(owner,n)) \
    F(0,check,boolean_t,(Zone *z),(owner)) \
    F(0,print,void,(Zone *z,boolean_t verbose),(owner,verbose)) \
    F(0,log,void,(Zone *z,void *p),(owner,p)) \
    F(0,force_lock,void,(Zone *z),(owner)) \
    F(0,force_unlock,void,(Zone *z),(owner)) \
    F(0,statistics,void,(Zone *z,malloc_statistics_t *s),(owner,s)) \
    F(0,zone_locked,boolean_t,(Zone *z),(owner)) \
    F(7,enable_discharge_checking,boolean_t,(Zone *z),(owner)) \
    F(7,disable_discharge_checking,void,(Zone *z),(owner)) \
    F(7,discharge,void,(Zone *z,void *p),(owner,p)) \
    F(9,reinit_lock,void,(Zone *z),(owner))

struct ZoneShape {
    unsigned version, kind;
    const char *name;
    _Bool tools;
#define HAS(v,f,r,p,a) _Bool has_##f;
    ZONE_METHODS(HAS)
    ZONE_TOOLS(HAS)
#undef HAS
};

#if defined(MINE_TLV_REGISTER) || defined(MINE_TLV_CALL)
#if defined(MINE_TLV_REGISTER)
#define LOCAL(f) mine_native_zone_##f
#else
#define LOCAL(f) mine_plain_zone_##f
#endif
#define CALL_ZONE(v,f,r,p,a) r LOCAL(f) p { Zone *owner=z; return z->f a; }
#define CALL_TOOL(v,f,r,p,a) r LOCAL(f) p { Zone *owner=z; return z->introspect->f a; }
ZONE_METHODS(CALL_ZONE)
ZONE_TOOLS(CALL_TOOL)
#undef CALL_ZONE
#undef CALL_TOOL
void LOCAL(describe)(Zone *z, struct ZoneShape *shape) {
    unsigned version = z->version;
    *shape = (struct ZoneShape){.version=version, .name=z->zone_name};
#define READ_ZONE(v,f,r,p,a) shape->has_##f = version >= v && z->f != NULL;
    ZONE_METHODS(READ_ZONE)
#undef READ_ZONE
    Tools *tools = z->introspect;
    if (!tools) return;
    shape->tools = 1;
    if (version >= 14) shape->kind = tools->zone_type;
#define READ_TOOL(v,f,r,p,a) shape->has_##f = version >= v && tools->f != NULL;
    ZONE_TOOLS(READ_TOOL)
#undef READ_TOOL
}
#undef LOCAL
#endif

#if !defined(MINE_TLV_CALL)
#if defined(MINE_TLV_REGISTER)
#define FOREIGN(f) mine_plain_zone_##f
#define MAKE_VIEW mine_native_zone_view
#else
#define FOREIGN(f) mine_native_zone_##f
#define MAKE_VIEW mine_plain_zone_view
#endif
#define FORWARD(v,f,r,p,a) \
    extern r FOREIGN(f) p; \
    static r zone_forward_##f p { \
        Zone *owner = ((struct ZoneView *)z)->owner; \
        return FOREIGN(f) a; \
    }
ZONE_METHODS(FORWARD)
ZONE_TOOLS(FORWARD)
#undef FORWARD
extern void FOREIGN(describe)(Zone *, struct ZoneShape *);
void MAKE_VIEW(struct ZoneView *view, Zone *owner) {
    struct ZoneShape shape;
    FOREIGN(describe)(owner, &shape);
    memset(view,0,sizeof *view);
    view->owner=owner;
    Zone *z=&view->api;
    z->version=shape.version > 16 ? 16 : shape.version;
    z->zone_name=shape.name;
#define SET_ZONE(v,f,r,p,a) if (shape.has_##f) z->f=zone_forward_##f;
    ZONE_METHODS(SET_ZONE)
#undef SET_ZONE
    if (shape.tools) {
        Tools *tools=&view->tools;
        tools->zone_type=shape.kind;
#define SET_TOOL(v,f,r,p,a) if (shape.has_##f) tools->f=zone_forward_##f;
        ZONE_TOOLS(SET_TOOL)
#undef SET_TOOL
        z->introspect=tools;
    }
}
#undef FOREIGN
#undef MAKE_VIEW
#endif
#undef ZONE_METHODS
#undef ZONE_TOOLS

#if !defined(MINE_TLV_CALL)
// Intercept only paths passing a zone identity. Keep the allocator's own
// bookkeeping, typed operations and fallback rules inside libSystem.
#include "../kernel/zone_sdk.h"

#if defined(MINE_TLV_REGISTER)
#define system_zone(z) (z)
#define SDK_CALL(f,r,p,a) r mine_sdk_##f p { return f a; }
ZONE_SDK(SDK_CALL)
#undef SDK_CALL
#undef system_zone
void mine_sdk_register(Zone *z) { malloc_zone_register(z); }
void mine_sdk_unregister(Zone *z) { malloc_zone_unregister(z); }
void mine_sdk_destroy(Zone *z) { malloc_destroy_zone(z); }
void mine_sdk_set_name(Zone *z,const char *name) { malloc_set_zone_name(z,name); }
Zone *mine_sdk_default(void) { return malloc_default_zone(); }
Zone *mine_sdk_purgeable(void) { return malloc_default_purgeable_zone(); }
Zone *mine_sdk_from_ptr(const void *p) { return malloc_zone_from_ptr(p); }
Zone *mine_sdk_create(vm_size_t n,unsigned flags) { return malloc_create_zone(n,flags); }
kern_return_t mine_sdk_zones(task_t task,vm_address_t **list,unsigned *count) {
    return malloc_get_all_zones(task,NULL,list,count);
}
#else
#include <os/lock.h>
extern void mine_native_zone_view(struct ZoneView *,Zone *);
extern void mine_sdk_register(Zone *);
extern void mine_sdk_unregister(Zone *);
extern void mine_sdk_destroy(Zone *);
extern void mine_sdk_set_name(Zone *,const char *);
extern Zone *mine_sdk_default(void);
extern Zone *mine_sdk_purgeable(void);
extern Zone *mine_sdk_from_ptr(const void *);
extern Zone *mine_sdk_create(vm_size_t,unsigned);
extern kern_return_t mine_sdk_zones(task_t,vm_address_t **,unsigned *);

// Private to this exec. Never move a view or reuse the slot while registered.
// A native zone can legitimately be unregistered then registered again by
// a client reordering its own zones. Its plain view survives until destroy.
// Callback dispatch itself does not take this lock, even on a nested malloc.
enum { zone_limit=256 };
struct ZonePair { Zone *plain, *system; struct ZoneView view; };
static struct ZonePair zones[zone_limit];
static os_unfair_lock zone_lock=OS_UNFAIR_LOCK_INIT;
static unsigned zone_end;

static struct ZonePair *find_zone(Zone *z,int native) {
    for (unsigned i=0; i<zone_end; ++i)
        if ((native ? zones[i].system : zones[i].plain)==z) return &zones[i];
    return NULL;
}
static Zone *translate_zone(Zone *z,int native,int create) {
    if (!z) return NULL;
    os_unfair_lock_lock(&zone_lock);
    struct ZonePair *pair=find_zone(z,native);
    if (!pair && create) {
        for (unsigned i=0;i<zone_end;++i)
            if (!zones[i].system) { pair=&zones[i]; break; }
        if (!pair && zone_end<zone_limit) pair=&zones[zone_end++];
        if (pair) {
            if (native) mine_plain_zone_view(&pair->view,z);
            else mine_native_zone_view(&pair->view,z);
            pair->plain=native ? &pair->view.api : z;
            pair->system=native ? z : &pair->view.api;
        }
    }
    Zone *result=pair ? (native ? pair->plain : pair->system) : NULL;
    os_unfair_lock_unlock(&zone_lock);
    if (!result && create) errno=ENOMEM;
    return result;
}
static void retire_zone(Zone *plain,Zone *system,int destroyed) {
    os_unfair_lock_lock(&zone_lock);
    struct ZonePair *pair=find_zone(plain,0);
    if (pair && pair->system==system && (destroyed || pair->plain!=&pair->view.api)) {
        pair->plain=pair->system=NULL;
        while (zone_end && !zones[zone_end-1].system) --zone_end;
    }
    os_unfair_lock_unlock(&zone_lock);
}
static Zone *client_zone(Zone *z) { return translate_zone(z,1,1); }
static Zone *system_zone(Zone *z) {
    Zone *known=translate_zone(z,0,0);
    return known ? known : z;
}
#define SDK_CALL(f,r,p,a) extern r mine_sdk_##f p; r f p { return mine_sdk_##f a; }
ZONE_SDK(SDK_CALL)
#undef SDK_CALL
void malloc_zone_register(Zone *z) {
    Zone *system=translate_zone(z,0,1);
    if (system) mine_sdk_register(system);
}
void malloc_zone_unregister(Zone *z) {
    Zone *system=system_zone(z);
    mine_sdk_unregister(system);
    retire_zone(z,system,0);
}
void malloc_destroy_zone(Zone *z) {
    Zone *system=system_zone(z);
    mine_sdk_destroy(system);
    retire_zone(z,system,1);
}
void malloc_set_zone_name(Zone *z,const char *name) {
    Zone *system=system_zone(z);
    mine_sdk_set_name(system,name);
    if (z && z!=system) z->zone_name=system->zone_name;
}
Zone *malloc_default_zone(void) { return client_zone(mine_sdk_default()); }
Zone *malloc_default_purgeable_zone(void) { return client_zone(mine_sdk_purgeable()); }
Zone *malloc_zone_from_ptr(const void *p) { return client_zone(mine_sdk_from_ptr(p)); }
Zone *malloc_create_zone(vm_size_t size,unsigned flags) {
    Zone *system=mine_sdk_create(size,flags);
    Zone *plain=client_zone(system);
    if (system && !plain) mine_sdk_destroy(system);
    return plain;
}

kern_return_t malloc_get_all_zones(task_t task,memory_reader_t reader,vm_address_t **out,unsigned *count) {
    if (!out || !count) return KERN_INVALID_ARGUMENT;
    if (reader || (task!=MACH_PORT_NULL && task!=mach_task_self())) return KERN_NOT_SUPPORTED;
    // libSystem may return its live list. Never change that list or its
    // protection; return a per-thread snapshot in the caller's ABI.
    static _Thread_local vm_address_t snapshot[zone_limit];
    vm_address_t *list=NULL;
    unsigned n=0;
    kern_return_t status=mine_sdk_zones(task,&list,&n);
    if (status) return status;
    if (n>zone_limit) return KERN_RESOURCE_SHORTAGE;
    for (unsigned i=0;i<n;++i) {
        Zone *zone=client_zone((Zone *)list[i]);
        if (!zone) return KERN_RESOURCE_SHORTAGE;
        snapshot[i]=(vm_address_t)zone;
    }
    *out=snapshot;
    *count=n;
    return KERN_SUCCESS;
}
#endif
#undef ZONE_SDK
#endif
