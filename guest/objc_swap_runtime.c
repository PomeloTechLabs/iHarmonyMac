// SPDX-License-Identifier: GPL-3.0-or-later
// Ordinary C imports between the client, native runtime and callback module.
// An IMP stays on its originating ABI. Only integer handles cross this API.
#include <objc/runtime.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>

#if defined(MINE_SWAP_REGISTER) != defined(__arm64e__)
#error Native registration and plain callers need different compiler targets.
#endif

enum {
#define SLOT(i) +1
  kSlots=0
#include "swap_slots.inc"
#undef SLOT
};
_Static_assert(kSlots==512 && sizeof(IMP)==8 && ATOMIC_POINTER_LOCK_FREE==2,
               "Expected arm64 with lock-free pointers");
// Staging checks the role as well as the architecture before installing a set.
#if defined(MINE_SWAP_CALL)
#define MINE_ROLE "call"
#elif defined(MINE_SWAP_REGISTER)
#define MINE_ROLE "register"
#else
#define MINE_ROLE "abi"
#endif
__attribute__((used)) static const char module_id[] = "Mine.IMP.v2.512." MINE_ROLE;
enum { kNothing=-1, kFull=-2 };
extern int mine_save_plain(IMP);
extern IMP mine_read_plain(int);
extern int mine_change_value(Method,int);
extern int mine_get_value(Method);
extern BOOL mine_add_value(Class,SEL,int,const char *);
extern int mine_replace_value(Class,SEL,int,const char *);

#if defined(MINE_SWAP_CALL) || defined(MINE_SWAP_REGISTER)
// Never recycle a slot. Another thread may keep the returned IMP after
// the owner changes methods. Acquire in the entry stub pairs with release.
__attribute__((visibility("hidden"))) _Alignas(8) _Atomic(IMP) mine_imp_table[kSlots];
static int save(IMP value) {
  if (!value) return kNothing;
  for (int i=0;i<kSlots;i++) {
    IMP seen=atomic_load_explicit(&mine_imp_table[i],memory_order_acquire);
    if (seen==value) return i;
    if (seen) continue;
    if (atomic_compare_exchange_strong_explicit(&mine_imp_table[i],&seen,value,
          memory_order_acq_rel,memory_order_acquire) || seen==value) return i;
  }
  return kFull;
}
#endif

#if defined(MINE_SWAP_CALL)
int mine_save_plain(IMP value) { return save(value); }
IMP mine_read_plain(int slot) {
  return (unsigned)slot<kSlots ? atomic_load_explicit(&mine_imp_table[slot],memory_order_acquire) : NULL;
}
#else
#if defined(MINE_SWAP_REGISTER)
#define ENTRY(i) mine_plain_entry_##i
#else
#define ENTRY(i) mine_native_entry_##i
#endif
// The compiler and dyld supply ordinary function imports for these stubs.
// No pointer casts across architectures and no executable heap storage.
#define SLOT(i) extern void ENTRY(i)(void);
#include "swap_slots.inc"
#undef SLOT
static const IMP imported[kSlots]={
#define SLOT(i) (IMP)ENTRY(i),
#include "swap_slots.inc"
#undef SLOT
};
static int find_import(IMP value) {
  for (int i=0;i<kSlots;i++) if (value==imported[i]) return i;
  return kNothing;
}

#if defined(MINE_SWAP_REGISTER)
// IDs below kSlots denote plain implementations. The higher IDs represent
// SDK implementations, including originals saved for subsequent restoration.
static IMP native_imp(int slot) {
  if ((unsigned)slot>=2*kSlots) return NULL;
  if (slot<kSlots) return imported[slot];
  return atomic_load_explicit(&mine_imp_table[slot-kSlots],memory_order_acquire);
}
static int publish(IMP old) {
  if (!old) return kNothing;
  int plain=find_import(old);
  if (plain>=0) return plain;
  int native=save(old);
  return native<0 ? native : kSlots+native;
}
int mine_change_value(Method m,int slot) {
  IMP value=native_imp(slot);
  if (!m || !value) return kNothing;
  return publish(method_setImplementation(m,value));
}
int mine_get_value(Method m) {
  return m ? publish(method_getImplementation(m)) : kNothing;
}
BOOL mine_add_value(Class c,SEL key,int slot,const char *types) {
  IMP value=native_imp(slot);
  return c && key && value && class_addMethod(c,key,value,types);
}
int mine_replace_value(Class c,SEL key,int slot,const char *types) {
  IMP value=native_imp(slot);
  if (!c || !key || !value) return kNothing;
  return publish(class_replaceMethod(c,key,value,types));
}
#else
// Re-export libobjc for other entry points. Only plain clients select this
// facade. On resource exhaustion fail explicitly, never return the wrong IMP.
static void exhausted(void) {
  fputs("Mine Objective-C method table exhausted\n",stderr);
  abort();
}
static int encode(IMP value) {
  if (!value) return kNothing;
  int native=find_import(value);
  if (native>=0) return kSlots+native;
  int slot=mine_save_plain(value);
  if (slot==kFull) exhausted();
  return slot;
}
static IMP decode(int slot) {
  if (slot==kNothing) return NULL;
  if ((unsigned)slot>=2*kSlots) exhausted();
  return slot<kSlots ? mine_read_plain(slot) : imported[slot-kSlots];
}
extern void *mine_copy_block(const void *);
void *objc_retainBlock(void *block) {
  return mine_copy_block(block);
}
IMP method_setImplementation(Method m,IMP value) {
  return decode(mine_change_value(m,encode(value)));
}
IMP method_getImplementation(Method m) {
  return decode(mine_get_value(m));
}
BOOL class_addMethod(Class c,SEL key,IMP value,const char *types) {
  return mine_add_value(c,key,encode(value),types);
}
IMP class_replaceMethod(Class c,SEL key,IMP value,const char *types) {
  return decode(mine_replace_value(c,key,encode(value),types));
}
#endif
#endif
