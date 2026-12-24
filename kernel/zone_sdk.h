// SPDX-License-Identifier: GPL-3.0-or-later
// Shared list for the SDK wrappers and exact Mach-O import matching.
#define ZONE_SDK(F) \
    F(malloc_zone_malloc,void *,(Zone *z,size_t n),(system_zone(z),n)) \
    F(malloc_zone_calloc,void *,(Zone *z,size_t n,size_t s),(system_zone(z),n,s)) \
    F(malloc_zone_valloc,void *,(Zone *z,size_t n),(system_zone(z),n)) \
    F(malloc_zone_free,void,(Zone *z,void *p),(system_zone(z),p)) \
    F(malloc_zone_realloc,void *,(Zone *z,void *p,size_t n),(system_zone(z),p,n)) \
    F(malloc_zone_memalign,void *,(Zone *z,size_t a,size_t n),(system_zone(z),a,n)) \
    F(malloc_zone_batch_malloc,unsigned,(Zone *z,size_t n,void **ptrs,unsigned k),(system_zone(z),n,ptrs,k)) \
    F(malloc_zone_batch_free,void,(Zone *z,void **ptrs,unsigned k),(system_zone(z),ptrs,k)) \
    F(malloc_zone_statistics,void,(Zone *z,malloc_statistics_t *s),(system_zone(z),s)) \
    F(malloc_zone_check,boolean_t,(Zone *z),(system_zone(z))) \
    F(malloc_zone_log,void,(Zone *z,void *p),(system_zone(z),p)) \
    F(malloc_zone_print,void,(Zone *z,boolean_t v),(system_zone(z),v)) \
    F(malloc_get_zone_name,const char *,(Zone *z),(system_zone(z))) \
    F(malloc_zone_pressure_relief,size_t,(Zone *z,size_t n),(system_zone(z),n)) \
    F(malloc_type_zone_malloc,void *,(Zone *z,size_t n,malloc_type_id_t t),(system_zone(z),n,t)) \
    F(malloc_type_zone_calloc,void *,(Zone *z,size_t n,size_t s,malloc_type_id_t t),(system_zone(z),n,s,t)) \
    F(malloc_type_zone_realloc,void *,(Zone *z,void *p,size_t n,malloc_type_id_t t),(system_zone(z),p,n,t)) \
    F(malloc_type_zone_valloc,void *,(Zone *z,size_t n,malloc_type_id_t t),(system_zone(z),n,t)) \
    F(malloc_type_zone_memalign,void *,(Zone *z,size_t a,size_t n,malloc_type_id_t t),(system_zone(z),a,n,t)) \
    F(malloc_type_zone_free,void,(Zone *z,void *p,malloc_type_id_t t),(system_zone(z),p,t))
