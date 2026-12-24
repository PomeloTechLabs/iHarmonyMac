// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "mac_abi.h"
#include "mac_reuse.h"
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

namespace idroid::inherited_text {
// A host fork already gave a helper its parent's private pages. During
// simulated exec keep a bounded set of libraries outside the guest arena,
// inaccessible until the same bundle opens the same slice itself. Never
// grant access based on a path or an inherited descriptor.
constexpr size_t minimum = 4u << 20, maximum = 256u << 20;
constexpr uint64_t lifetime = 8000000000ull;
inline uint64_t now() {
  timespec t{};
  return clock_gettime(CLOCK_MONOTONIC,&t) ? 0 : uint64_t(t.tv_sec)*1000000000ull+t.tv_nsec;
}
inline std::string_view bundle(std::string_view path) {
  constexpr std::string_view data = "/System/Volumes/Data/";
  if (path.starts_with(data)) path.remove_prefix(data.size()-1);
  if (!mac_abi::installed_application(path)) return {};
  // A folder before Applications (including the user name) is not
  // part of the bundle hierarchy.
  const auto apps=path.find("/Applications/");
  const auto end=apps==path.npos ? path.npos : path.find(".app/Contents/",apps+14);
  return end==path.npos ? std::string_view{} : path.substr(0,end+4);
}
inline bool related(std::string_view parent,std::string_view child) {
  const auto root=bundle(parent);
  return !root.empty() && root==bundle(child);
}
struct Key {
  dev_t dev;
  ino_t ino;
  off_t file_size;
  timespec changed;
  uint64_t offset;
  size_t bytes;
  bool operator==(const Key& b) const {
    return dev==b.dev && ino==b.ino && file_size==b.file_size &&
           changed.tv_sec==b.changed.tv_sec && changed.tv_nsec==b.changed.tv_nsec &&
           offset==b.offset && bytes==b.bytes;
  }
};
inline bool identify(int fd,uint64_t offset,size_t bytes,Key& out) {
  struct stat s{};
  if (bytes<minimum || bytes>maximum || (offset|bytes)%16384 ||
      fstat(fd,&s) || !S_ISREG(s.st_mode) || !s.st_ino || s.st_size<0 ||
      offset>uint64_t(s.st_size) || bytes>uint64_t(s.st_size)-offset) return false;
  out={s.st_dev,s.st_ino,s.st_size,s.st_ctim,offset,bytes};
  return true;
}
// A previous dyld mapping may have been removed, split, made writable,
// or replaced by a file or a shared memory entry before fork.
inline bool private_rx(uintptr_t address,size_t bytes) {
  if (!address || !bytes || bytes>UINTPTR_MAX-address) return false;
  FILE* f=fopen("/proc/self/maps","r");
  if (!f) return false;
  char line[512];
  bool ok=false;
  while (fgets(line,sizeof line,f)) {
    if (!strchr(line,'\n')) {
      int c;
      do { c=fgetc(f); } while (c!='\n' && c!=EOF);
      continue;
    }
    unsigned long long lo,hi,off,ino;
    unsigned major_id,minor_id;
    char mode[5]{};
    if (sscanf(line,"%llx-%llx %4s %llx %x:%x %llu",
               &lo,&hi,mode,&off,&major_id,&minor_id,&ino)!=7 || hi<=address) continue;
    ok=lo<=address && hi>=address+bytes && !strcmp(mode,"r-xp") &&
       !major_id && !minor_id && !ino && !off;
    break;
  }
  fclose(f);
  return ok;
}

// Re-read the entire current slice through the child's own fd. An identical
// page needs no write. A different page (including any parent's ABI edits)
// must be restored from the file before the child's normal ABI pass.
inline bool refresh(void* dest,int fd,const Key& key,size_t& identical) {
  if (!dest || key.bytes<minimum || key.bytes>maximum || key.bytes%16384) return false;
  const long unit=sysconf(_SC_PAGESIZE);
  if (unit!=4096 && unit!=16384) return false;
  auto* p=static_cast<unsigned char*>(dest);
  unsigned char block[16384];
  identical=0;
  for (size_t i=0;i<key.bytes;i+=sizeof block) {
    size_t used=0;
    while (used<sizeof block) {
      auto n=pread(fd,block+used,sizeof block-used,off_t(key.offset+i+used));
      if (n<0 && errno==EINTR) continue;
      if (n<=0) return false;
      used+=size_t(n);
    }
    for (size_t j=0;j<sizeof block;j+=unit) {
      if (!memcmp(p+i+j,block+j,unit)) identical+=unit;
      else memcpy(p+i+j,block+j,unit);
    }
  }
  Key current{};
  return identify(fd,key.offset,key.bytes,current) && current==key;
}
struct Item {
  void* addr{};
  Key key{};
};
struct Inventory {
  static constexpr unsigned capacity=8;
  std::atomic_flag busy=ATOMIC_FLAG_INIT;
  std::atomic<uint64_t> deadline{};
  Item current[capacity]{},pending[capacity]{};
  unsigned count{},waiting{};
  bool forked{};

  void remember(void* addr,const Key& key) {
    if (!addr || key.bytes<minimum || key.bytes>maximum ||
        busy.test_and_set(std::memory_order_acquire)) return;
    // Keep the largest mappings, in descending order. A repeated load
    // replaces the address for that slice, never its parent's bytes.
    for (unsigned i=0;i<count;) {
      if (current[i].addr==addr || current[i].key==key) {
        --count;
        for (unsigned j=i;j<count;++j) current[j]=current[j+1];
      } else ++i;
    }
    unsigned pos=0;
    while (pos<count && current[pos].key.bytes>=key.bytes) ++pos;
    if (pos<capacity) {
      if (count<capacity) ++count;
      for (unsigned j=count-1;j>pos;--j) current[j]=current[j-1];
      current[pos]={addr,key};
    }
    busy.clear(std::memory_order_release);
  }
  void discard() {
    for (unsigned i=0;i<waiting;++i) munmap(pending[i].addr,pending[i].key.bytes);
    waiting=0;
    deadline.store(0,std::memory_order_release);
  }
  void reset_exec() {
    if (busy.test_and_set(std::memory_order_acquire)) return;
    count=0;
    forked=false;
    discard();
    busy.clear(std::memory_order_release);
  }
  void expire(uint64_t time) {
    uint64_t end=deadline.load(std::memory_order_acquire);
    if (!end || (time && time<end) || busy.test_and_set(std::memory_order_acquire)) return;
    if (deadline.load(std::memory_order_relaxed)==end) discard();
    busy.clear(std::memory_order_release);
  }
  // Only the surviving thread calls this after fork. Parked host views
  // are DONTFORK. Never close a stale address inherited during a move.
  void after_fork() {
    if (busy.test_and_set(std::memory_order_acquire)) count=0;
    waiting=0;
    forked=count!=0;
    deadline.store(0,std::memory_order_relaxed);
    busy.clear(std::memory_order_release);
  }
  bool consume_forked() {
    const bool value=forked;
    forked=false;
    return value;
  }
  // Single-threaded spawn child immediately before VM reset. The original
  // range, including a hole left by the move, is reset by the caller.
  template<class Report>
  size_t prepare(bool eligible,uint64_t time,Report report) {
    const unsigned n=count;
    count=0;
    forked=false;
    if (!eligible || !time || time>UINT64_MAX-lifetime) return 0;
    size_t total=0;
    for (unsigned i=0;i<n;++i) {
      const auto& source=current[i];
      const size_t size=source.key.bytes;
      if (size>maximum-total || !private_rx(uintptr_t(source.addr),size)) continue;
      void* tmp=mmap(nullptr,size,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      if (tmp==MAP_FAILED) continue;
      if (reuse::move(source.addr,size,size,MREMAP_FIXED|MREMAP_MAYMOVE,tmp)==MAP_FAILED ||
          mprotect(tmp,size,PROT_NONE) || madvise(tmp,size,MADV_DONTFORK)) {
        munmap(tmp,size);
        continue;
      }
      pending[waiting++]={tmp,source.key};
      total+=size;
      report(size);
    }
    if (total) deadline.store(time+lifetime,std::memory_order_release);
    return total;
  }
  void* take(void* target,int fd,const Key& key,uint64_t time,size_t& identical) {
    if (!deadline.load(std::memory_order_acquire) ||
        busy.test_and_set(std::memory_order_acquire)) return MAP_FAILED;
    void* result=MAP_FAILED;
    if (!time || time>=deadline.load(std::memory_order_relaxed)) discard();
    for (unsigned i=0;i<waiting;++i) {
      if (!(pending[i].key==key)) continue;
      void* p=pending[i].addr;
      if (!mprotect(p,key.bytes,PROT_READ|PROT_WRITE) && refresh(p,fd,key,identical)) {
        result=reuse::move(p,key.bytes,key.bytes,MREMAP_FIXED|MREMAP_MAYMOVE,target);
        if (result!=MAP_FAILED && madvise(result,key.bytes,MADV_DOFORK)) {
          // The caller will replace the moved range with its normal copy.
          reuse::unmap(result,key.bytes);
          result=MAP_FAILED;
        } else if (result==MAP_FAILED) munmap(p,key.bytes);
      } else {
        munmap(p,key.bytes);
      }
      pending[i]=pending[--waiting];
      if (!waiting) deadline.store(0,std::memory_order_release);
      break;
    }
    busy.clear(std::memory_order_release);
    return result;
  }
};
inline Inventory slot;
}  // namespace idroid::inherited_text
