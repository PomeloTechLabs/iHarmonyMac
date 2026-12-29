// SPDX-License-Identifier: GPL-3.0-or-later

// Mach memory entries (named memory objects) shared between processes: each is a backing
// file in /.ikernel-shm/mem-<id> whose metadata sits in the shared arena.
//
// Mutable entries (MAP_MEM_VM_SHARE / NAMED_CREATE) are mapped MAP_SHARED so writes are
// visible across processes. Immutable CoW snapshot entries (MAP_MEM_VM_COPY / large
// mach_vm_copy) are always mapped MAP_PRIVATE, and write-protected in the local process
// until a write occurs (on_write_fault / prepare_write), allowing repeated mach_vm_copy +
// make_entry(VM_COPY) handoffs (e.g. lsd's 11.5 MiB CSStore) to run zero-copy.
#pragma once
#include <cstdint>

namespace idroid::memobj {

// Eligibility is immutable for the lifetime of the backing, including
// subviews. Only call with a live memory port held under the IPC lock.
enum class Ledger : uint8_t { None, Tagged, Purgeable };
Ledger named_ledger(uint64_t handle);

uint32_t shared_entry_id(uint64_t addr, uint64_t offset);
void log_host_mapping(uint64_t address);
// Query host permissions only for explicit maximum changes and private snapshots.
int protection_info(uint64_t addr, uint64_t len, int* host, bool* backed);
bool has_local_overlap(uint64_t addr, uint64_t len);
bool entirely_non_executable(uint64_t addr, uint64_t len);
// Creates the shared table (first process, before any fork).
void init();

// mach_make_memory_entry_64. *size in/out; returns a kern_return_t and the new entry's
// send right name in *name.
int make_entry(uint64_t* size, uint64_t offset, uint32_t permission, uint32_t parent, uint32_t* name);

// A port naming entry `index` is gone (its last send right was released).
void port_gone(uint64_t index);

// mach_vm_map of a memory entry (by its index, the kobject data). Returns a kern_return_t.
int map_entry(uint64_t index, uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags,
              uint64_t offset, bool copy, int cur_prot, int max_prot = 0x47);

// mach_vm_remap within this task: maps the pages at src again at *addr (file-backed
// ranges map the same file; others are copied). Returns a kern_return_t.
int remap(uint64_t* addr, uint64_t size, uint64_t mask, uint32_t flags, uint64_t src, bool copy,
          int* cur, int* max, bool inout = false);

// mach_vm_copy within this task: large aligned, non-overlapping copies use CoW for one
// private destination mapping and stage the source before copying across writable mappings.
int vm_copy(uint64_t src, uint64_t size, uint64_t dst);

// Install a complete kernel snapshot into existing guest mappings, respecting CoW.
int write_staged(uint64_t dst, const void* bytes, uint64_t size);

// Async-signal-safe SIGSEGV (SEGV_ACCERR) handler hook: if `addr` lies in a write-protected
// CoW snapshot range whose logical protection includes PROT_WRITE, restores writable
// protection (letting Linux MAP_PRIVATE CoW duplicate only touched pages) and returns true.
bool on_write_fault(uint64_t addr);

// Unprotects any write-protected CoW snapshot range overlapping [addr, addr + len) before
// host kernel syscalls (read/pread/recv/madvise) write into it. Returns true if any range
// was unprotected.
bool prepare_write(uint64_t addr, uint64_t len);

// Keeps the per-process VMA cache in sync with unmaps, overwrites, mprotect, fork, and exec.
void on_unmap(uint64_t addr, uint64_t len);
bool install_private(uint64_t addr, uint64_t len, void* snapshot);
int apply_protection(uint64_t addr, uint64_t len, int new_prot);
void reset_local();
void reset_lock_after_fork();

// Returns the logical guest protection for `addr` (restoring PROT_WRITE if `addr` is
// temporarily write-protected for CoW). O(1) fast exit when no CoW mappings exist.
int logical_prot(uint64_t addr, int host_prot);

}  // namespace idroid::memobj
