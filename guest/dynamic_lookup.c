// SPDX-License-Identifier: GPL-3.0-or-later
// ARM64 side of the SDK bridge. Keep data and function pointers distinct.
#include <dlfcn.h>
#include <mach-o/dyld.h>
#include <mach-o/getsect.h>
#include <mach-o/loader.h>
#include <ptrauth.h>
#include <stdint.h>
#include <string.h>
#include "../kernel/mac_macho_abi.h"
#if defined(MINE_LOOKUP_OBSERVER)
#include <sys/sysctl.h>
#include <errno.h>
#include <stdatomic.h>
#endif

#if defined(__arm64e__) || !__has_feature(ptrauth_intrinsics)
#error Build for plain arm64 with authenticated pointer field support
#endif

void *mine_dynamic_lookup(void *handle, const char *name);

// Capture the real libSystem entry points at load time before any third-party
// loader (e.g. fishhook in plain-arm64 apps) rebinds GOT entries across images.
// Mark the function-pointer slots volatile so the optimizer never constant-folds
// indirect calls back to the GOT stubs that fishhook overwrites.
static void *(*volatile real_dlsym)(void *, const char *);
static void *(*volatile real_dlopen)(const char *, int);
static int (*volatile real_dlclose)(void *);

__attribute__((constructor, used)) static void mine_init_dynamic_lookup(void) {
    if (!real_dlsym) real_dlsym = &dlsym;
    if (!real_dlopen) real_dlopen = &dlopen;
    if (!real_dlclose) real_dlclose = &dlclose;
}

// Only allow exact named functions in a loaded image's code section.
// dladdr describes the export. Never call its diagnostic address.
static int code_export(const Dl_info *info) {
    if (!info->dli_saddr) return 0;
    const struct mach_header_64 *image = info->dli_fbase;
    if (!image || mine_macho_abi(image->magic, image->cputype, image->cpusubtype,
                                 image->filetype) == MineMachUnknown) return 0;
    unsigned long size = 0;
    const uintptr_t start = (uintptr_t)getsectiondata(image, "__TEXT", "__text", &size);
    const uintptr_t entry = (uintptr_t)info->dli_saddr;
    return mine_arm64_instruction(entry, start, size);
}

// Built separately for a session experiment. Report only the disposition
// of a lookup to this task. Never send a symbol, a handle or a file name.
#if defined(MINE_LOOKUP_OBSERVER)
static void observe(void *result, unsigned disposition) {
    static atomic_uint samples;
    if (!((uintptr_t)result >> 48) || atomic_load_explicit(&samples,memory_order_relaxed)>=512 ||
        atomic_fetch_add_explicit(&samples,1,memory_order_relaxed)>=512) return;
    const int saved=errno;
    uint64_t fields[2]={(uintptr_t)result,disposition};
    sysctlbyname("mine.abi.lookup",NULL,NULL,fields,sizeof(fields));
    errno=saved;
}
#endif

static int is_mine_tlv_path(const char *path) {
    return path && strstr(path, "/MineTLV/") != NULL;
}

static void *convert_symbol(void *result, const char *name, void *raw_dlsym) {
    if (!result) return NULL;
    Dl_info info = {0};
    const int found = dladdr(result, &info);
    const int exact = found && info.dli_sname && !strcmp(info.dli_sname, name);
    const int signed_code = found && ((uintptr_t)result >> 48) != 0 &&
                            info.dli_saddr && result != info.dli_saddr && code_export(&info);
    if (!found || result == info.dli_saddr || (!exact && !signed_code) || !code_export(&info)) {
#if defined(MINE_LOOKUP_OBSERVER)
        observe(result, !found ? 1 : result == info.dli_saddr ? 2 :
                !info.dli_sname ? 3 : !exact && code_export(&info) ? 4 : 5);
#endif
        if (name && !strcmp(name, "dlsym") &&
            (result == raw_dlsym || (found && is_mine_tlv_path(info.dli_fname))))
            return (void *)&mine_dynamic_lookup;
        return result;
    }

    // The system linker returns its native function representation.
    // Clang authenticates it when converting it to the caller's ABI.
    // Compile with authentication traps enabled. Never substitute an
    // address from metadata on failure or synthesize a new signature.
    typedef void (*Function)(void);
    struct { Function __ptrauth(ptrauth_key_function_pointer, 0, 0) fn; } source;
    _Static_assert(sizeof(source) == sizeof(result), "incompatible dynamic lookup ABI");
    memcpy(&source, &result, sizeof(result));
    Function plain = source.fn;
#if defined(MINE_LOOKUP_OBSERVER)
    observe(result, (void *)plain == info.dli_saddr ? 6 : 7);
#endif
    if ((void *)plain != info.dli_saddr) return NULL;
    // Keep plain-arm64 loaders that resolve dlsym dynamically (e.g. RTLD_NEXT
    // or libSystem.B.dylib) on the ABI-converting wrapper instead of raw arm64e
    // libdyld, which returns PAC-signed function pointers that stall on OHOS.
    if (name && !strcmp(name, "dlsym") &&
        ((void *)plain == raw_dlsym || is_mine_tlv_path(info.dli_fname)))
        return (void *)&mine_dynamic_lookup;
    return (void *)plain;
}

static void *lookup_in_image(void *(*fn_dlopen)(const char *, int),
                             void *(*fn_dlsym)(void *, const char *),
                             int (*fn_dlclose)(void *),
                             const void *fbase, const char *fname, const char *name) {
    if (!fbase || !fname) return NULL;
    void *h = fn_dlopen(fname, RTLD_NOLOAD | RTLD_LAZY);
    if (!h) return NULL;
    void *r = fn_dlsym(h, name);
    Dl_info ri = {0};
    const int in_image = r && dladdr(r, &ri) && ri.dli_fbase == fbase;
    fn_dlclose(h);
    return in_image ? r : NULL;
}

void *mine_dynamic_lookup(void *handle, const char *name) {
    void *(*fn_dlsym)(void *, const char *) = real_dlsym ? real_dlsym : &dlsym;
    void *(*fn_dlopen)(const char *, int) = real_dlopen ? real_dlopen : &dlopen;
    int (*fn_dlclose)(void *) = real_dlclose ? real_dlclose : &dlclose;
    if (!handle) return fn_dlsym(handle, name);

    if (handle == RTLD_SELF || handle == RTLD_NEXT) {
        void *ret = __builtin_return_address(0);
        Dl_info caller = {0};
        Dl_info self = {0};
        const int have_caller = dladdr(ret, &caller) && caller.dli_fbase;
        const int have_self = dladdr((const void *)&mine_dynamic_lookup, &self) && self.dli_fbase;

        if (handle == RTLD_SELF && have_caller) {
            void *r = NULL;
            if (caller.dli_fbase == _dyld_get_image_header(0)) {
                r = fn_dlsym(RTLD_MAIN_ONLY, name);
            } else {
                r = lookup_in_image(fn_dlopen, fn_dlsym, fn_dlclose,
                                    caller.dli_fbase, caller.dli_fname, name);
            }
            if (r) return convert_symbol(r, name, (void *)fn_dlsym);
        }

        const uint32_t count = _dyld_image_count();
        uint32_t caller_idx = count, self_idx = count;
        for (uint32_t i = 0; i < count; ++i) {
            const void *hdr = _dyld_get_image_header(i);
            if (have_caller && hdr == caller.dli_fbase) caller_idx = i;
            if (have_self && hdr == self.dli_fbase) self_idx = i;
        }
        if (caller_idx < count && self_idx < count && caller_idx + 1 < self_idx) {
            for (uint32_t i = caller_idx + 1; i < self_idx; ++i) {
                const char *path = _dyld_get_image_name(i);
                if (!path || is_mine_tlv_path(path)) continue;
                void *r = lookup_in_image(fn_dlopen, fn_dlsym, fn_dlclose,
                                          _dyld_get_image_header(i), path, name);
                if (r) return convert_symbol(r, name, (void *)fn_dlsym);
            }
        }
        void *result = fn_dlsym(RTLD_NEXT, name);
        return convert_symbol(result, name, (void *)fn_dlsym);
    }

    void *result = fn_dlsym(handle, name);
    return convert_symbol(result, name, (void *)fn_dlsym);
}
