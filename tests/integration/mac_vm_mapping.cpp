// SPDX-License-Identifier: GPL-3.0-or-later
// Use real VM, map permissions, packed requests, memory files, shared
// arena and cleanup. A small name table stands in for the IPC task.
#include <cassert>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include "guest_context.h"
#include "mig.cpp"
#include "memobj.cpp"
#include "codesign.cpp"

namespace idroid {
char g_exe_path[1024] = "/usr/libexec/fixture";
namespace trap {
bool immutable_image = false;
bool readonly_file(const char*) { return immutable_image; }
}
}

namespace idroid::loader {
bool macos_profile() { return true; }
bool arm64_application() { return false; }
void bind_cfstrings(uint64_t, uint64_t) { std::abort(); }
void forget_application_text(uint64_t, uint64_t) {}
bool snapshot_mapping(uint64_t,uint64_t,uint64_t,unsigned,unsigned,uint64_t) { return false; }
}
namespace idroid::ipc {
uint64_t objects[20]{};
uint32_t names = 0;
int current_task() { return 7; }
uint32_t kobject_port(mig::Kobj kind, uint64_t data) {
  assert(kind == mig::Kobj::kMemEntry && names < 19);
  objects[++names] = data;
  return names;
}
mig::Kobj kobject_of(uint32_t name, uint64_t* ptr, bool require_send) {
  assert(require_send);
  if (name == 100 || name == 101) {
    *ptr = name == 100 ? 7 : 8;
    return mig::Kobj::kTask;
  }
  if (!name || name > names) return mig::Kobj::kNone;
  *ptr = objects[name];
  return mig::Kobj::kMemEntry;
}
MemoryRights memory_ownership_rights(uint32_t name, uint64_t handle, uint32_t owner) {
  assert(name && name<=names && objects[name]==handle);
  return {owner==100 ? MemoryOwner::Self : owner==101 ? MemoryOwner::Other :
          !owner ? MemoryOwner::None : MemoryOwner::Invalid, memobj::named_ledger(handle)};
}
int task_map_memory_entry(uint32_t,uint32_t,uint64_t*,uint64_t,uint64_t,uint64_t,bool,int,int) {
  std::abort();
}
}
namespace idroid::proc {
int host_pids(int32_t* out, int cap) { assert(cap>0); out[0]=getpid(); return 1; }
}

int main() {
  using namespace idroid;
  using namespace idroid::mig;
  namespace fs = std::filesystem;
  char tmp[] = "/tmp/ihmac-map-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp);
  fs::create_directories(root/"usr/share");
  fs::create_directories(root/"System/Volumes/Data/Users");
  std::ofstream(root/"usr/share/firmlinks") << "/Users\tUsers\n";
  path::set_root(tmp);
  path::configure_macos_firmlinks();
  path::set_shm_parent(tmp);
  assert(path::has_macos_firmlinks());
  shm::init();
  memobj::init();
  constexpr auto page = vm::kPage;
  // Claim the test's own subrange before any MAP_FIXED call.
  auto* area = mmap(reinterpret_cast<void*>(vm::kAllocHint), page*8, PROT_NONE,
                    MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED_NOREPLACE, -1, 0);
  assert(area == reinterpret_cast<void*>(vm::kAllocHint));
  const auto lo = reinterpret_cast<uint64_t>(area);
  {
    // Only replace the mapping we just reserved, including in the race replay.
    reuse::enabled=true;
    uint64_t at=lo,ticket=0;
    constexpr auto rw=PROT_READ|PROT_WRITE;
    assert(!vm::map_anon(&at,page,0,0x4000,rw) && at==lo);
    assert(reuse::snapshot(ticket));
    assert(!vm::map_anon(&at,page,0,0x4000,rw));
    auto* first=static_cast<unsigned char*>(area);
    *first=0x59;
    for (bool unmap:{false,true})
      assert(vm::reclaim_private(lo,page,ticket,unmap)==14 && *first==0x59 && !vm::is_free(lo,page));
    assert(reuse::snapshot(ticket));
    assert(!vm::reclaim_private(lo,page,ticket,false) && !*first && !vm::is_free(lo,page));
    *first=0x57;
    vm::entry_maximum(lo,page,rw);
    assert(vm::reclaim_private(lo,page,ticket,true)==14 && *first==0x57);
    assert(!vm::map_anon(&at,page,0,0x4000,rw) && reuse::snapshot(ticket));
    assert(!vm::reclaim_private(lo,page,ticket,true) && vm::is_free(lo,page));
    assert(!reuse::ranges.covers(lo,lo+page,false) && reuse::serial!=ticket);
    assert(!vm::map_anon(&at,page,0,0x4002,rw) && reuse::snapshot(ticket));
    for (bool unmap:{false,true}) assert(vm::reclaim_private(lo,page,ticket,unmap)==14);
    assert(!vm::deallocate(lo,page));
    reuse::enabled=false;
    reuse::reset();
    puts("PASS checked private reclaim, replacement, purgeable exclusion, protection and release");
  }
  uint32_t wire[32]{};
  auto submit = [&](uint32_t id, uint32_t object, const void* args, unsigned bytes,
                    int expected, int task=7, unsigned disp=19) {
    uint32_t body[19]{1, object, 0, disp<<16, 0, 1};
    memcpy(body+6, args, bytes);
    Request rq{0x80000013u, 48+bytes, 42, 53, 0, id, reinterpret_cast<uint8_t*>(body)};
    rq.kobj_data = task;
    assert(parse(rq));
    memset(body, 0, sizeof body);
    memset(wire, 0xff, sizeof wire);
    Reply r(rq, reinterpret_cast<uint8_t*>(wire), sizeof wire);
    const auto n = bytes == 20 ? make_memory(Kobj::kTask, rq, r) : map_memory(Kobj::kTask, rq, r);
    assert(wire[1]==n && wire[5]==id+100);
    if (expected) {
      assert(n==36 && int32_t(wire[8])==expected);
    } else if (bytes==20) {
      assert(n==56 && wire[6]==1 && wire[9]==(17u<<16) && wire[12]==page && wire[13]==0);
    } else {
      assert(n==44 && !wire[8] && !memcmp(args,wire+9,8));
    }
  };
  auto create = [&](uint32_t id, uint32_t parent, unsigned access, int expected=0) {
    const uint64_t data[3]{page, 0, access};
    submit(id, parent, data, 20, expected);
    return wire[7];
  };
  auto map = [&](uint32_t id, int slot, uint32_t name, unsigned cur, unsigned maximum,
                 bool copy=false, int kr=0, int task=7, unsigned disp=19) {
    uint32_t data[13]{};
    const uint64_t addr = lo + slot*page;
    memcpy(data, &addr, 8);
    data[2] = page;
    data[9] = copy;
    data[10] = cur;
    data[11] = maximum;
    data[12] = 1;
    submit(id, name, data, 52, kr, task, disp);
    return reinterpret_cast<uint8_t*>(addr);
  };
  for (const uint32_t id : {3816,3825,4817}) {
    const auto rw = create(id, 0, 0x20003);
    const auto ro = create(id, rw, 1);
    create(id, ro, 3, 2);
    for (const uint32_t mapid : {3812,3826,4811}) {
      auto* first = map(mapid,0,rw,3,3);
      auto* second = map(mapid,1,ro,3,1);
      auto* copy = map(mapid,2,rw,3,3,true);
      auto* mask = map(mapid,3,ro,0x43,0x43);
      auto* none = map(mapid,4,ro,0x42,0x43);
      auto* anon = map(mapid,5,0,3,1);
      first[1] = 19;
      copy[1] = 6;
      assert(second[1]==19 && first[1]==19 && copy[1]==6 && mask[1]==19);
      for (auto* ptr : {second, mask, none, anon}) {
        uint8_t ch = 0;
        assert(copy_local(ptr, &ch, 1)<0);
        assert(vm::mach_protect(reinterpret_cast<uint64_t>(ptr), page, false, 3)==2);
      }
      uint8_t byte;
      assert(copy_local(&byte, none, 1)<0);
      map(mapid,6,ro,3,3,false,17);
      map(mapid,6,ro,1,3,false,17);
      map(mapid,6,500,1,1,false,4);
      map(mapid,6,rw,3,3,false,46,8);
      map(mapid,6,0,3,3,false,46,8);
      map(mapid,6,rw,3,3,false,-304,7,17);
      assert(vm::is_free(lo+6*page, page));
      const pid_t child=fork();
      assert(child>=0);
      if (!child) {
        first[1]=41;
        copy[1]=12;
        _exit(second[1]==41 && copy[1]==12 ? 0 : 1);
      }
      int status;
      assert(waitpid(child,&status,0)==child && status==0);
      assert(first[1]==41 && second[1]==41 && copy[1]==6);
      vm::release(lo,6*page);
      assert(vm::is_free(lo,6*page));
    }
    memobj::port_gone(ipc::objects[ro]);
    memobj::port_gone(ipc::objects[rw]);
    shm::Hold h(memobj::g->lock);
    memobj::collect();
    assert(!memobj::g->used);
  }
  const auto shared = create(3816, 0, 0x20003);
  auto* first = map(4811, 0, shared, 3, 3);
  for (const uint32_t id : {3814,4813,3832,4821}) {
    const bool inout = id == 3832 || id == 4821;
    auto remap = [&](uint64_t from, uint64_t size, int dest, bool copy, int kr = 0,
                     int cur=3, int maximum=3, uint32_t source=100, int task=7,
                     unsigned flags=0x4000, unsigned inherit=1) {
      uint32_t body[19]{1, source, 0, 19u << 16, 0, 1};
      const uint64_t addr = lo + dest*page;
      memcpy(body+6, &addr, 8);
      memcpy(body+8, &size, 8);
      body[12] = flags;
      memcpy(body+13, &from, 8);
      body[15] = copy;
      body[16] = cur;
      body[17] = maximum;
      body[inout ? 18 : 16] = inherit;
      Request rq{0x80000013, inout ? 100u : 92u,42,53,0,id,reinterpret_cast<uint8_t*>(body)};
      rq.kobj_data=task;
      assert(parse(rq));
      memset(body,0,sizeof body);
      Reply r(rq,reinterpret_cast<uint8_t*>(wire),sizeof wire);
      const auto n = remap_memory(Kobj::kTask,rq,r);
      assert(wire[5] == id+100 && n == (kr ? 36u : 52u) && int32_t(wire[8]) == kr);
      if (!kr) {
        uint64_t result;
        memcpy(&result,wire+9,8);
        assert(result == addr + (from % page));
        assert(int(wire[11]) == cur && int(wire[12]) == maximum);
      }
      return reinterpret_cast<uint8_t*>(addr);
    };
    first[19] = 55;
    auto* snapshot = remap(lo+19, page-19, 1, true);
    auto* alias = remap(lo, page, 2, false);
    first[19] = 88;
    assert(snapshot[19] == 55 && alias[19] == 88);
    alias[19] = 10;
    assert(first[19] == 10);
    snapshot[19] = 1;
    assert(first[19] == 10);
    remap(lo,page,1,true,4,3,3,101);
    remap(lo,page,1,true,46,3,3,100,8);
    remap(lo,0,1,true,4);
    remap(lo+1,UINT64_MAX,1,true,1);
    remap(lo+page*7,page,1,true,1);
    if (inout) {
      remap(lo,page,1,true,4,3,1);
      remap(lo,page,1,true,2,3,7);
      remap(lo,page,1,true,4,3,3,100,7,0x80000000u);
      remap(lo,page,1,true,4,3,3,100,7,0x4000,3);
      auto* ro = remap(lo,page,3,false,0,1,1);
      assert(ro[19] == 10 && vm::mach_protect(lo+3*page,page,false,3)==2);
      remap(lo+page*3,page,1,false,2);
    }
    assert(snapshot[19] == 1);
    vm::release(lo+page,3*page);
    for (bool copy : {true,false}) {
      constexpr auto offset = page*4;
      auto start=lo+offset;
      assert(!vm::map_anon(&start,page*2,0,0,3));
      auto* bytes = reinterpret_cast<uint8_t*>(start);
      bytes[0] = 10;
      bytes[page] = 22;
      auto* target=remap(start,2*page,5,copy,0,3,inout?3:7);
      assert(target[0] == 10 && target[page] == 22);
      bytes[0] = 99;
      assert(target[0] == (copy ? 10 : 99));
      vm::release(start,3*page);
    }
  }
  vm::release(lo,page);
  memobj::port_gone(ipc::objects[shared]);
  {
    shm::Hold h(memobj::g->lock);
    memobj::collect();
    assert(!memobj::g->used);
  }
  puts("PASS VM remap 3814, 4813, 3832, 4821, stable 55 and 10/22, shared writes, overlap, limits and failed overwrite");
  const auto tagged=create(3816,0,0x22003), child=create(3816,tagged,1);
  const auto plain=create(3816,0,0x20003), purgeable=create(3816,0,0x62003);
  auto own=[&](uint32_t name,uint32_t owner,int32_t tag,uint32_t flags,int kr,
               uint32_t disp=19,uint32_t length=56,Kobj kind=Kobj::kMemEntry) {
    uint32_t body[9]{1,owner,0,disp<<16,0,1,uint32_t(tag),flags};
    Request rq{0x80000013u,length,name,53,0,4902,reinterpret_cast<uint8_t*>(body)};
    rq.kobj_data=ipc::objects[name];
    assert(parse(rq));
    memset(body,0,sizeof body);
    Reply reply(rq,reinterpret_cast<uint8_t*>(wire),sizeof wire);
    assert(memory_ownership(kind,rq,reply)==36 && wire[5]==5002 && int32_t(wire[8])==kr);
  };
  for (auto obj:{tagged,child,purgeable}) {
    for (auto tag:{-1,1,3,4,5}) own(obj,100,tag,0,0);
    own(obj,0,3,0,0);
    own(obj,100,0,0,obj==purgeable ? 0 : 4);
    own(obj,100,-2,0,4);
    own(obj,100,6,0,4);
    own(obj,100,2,0,8);
    own(obj,101,6,0,8);
    own(obj,101,1,4,4);
    own(obj,101,3,0,8);
    own(obj,102,3,0,4);
    for (auto flags:{1,2,3}) own(obj,100,3,flags,8);
    own(obj,100,3,0,-304,17);
    own(obj,100,3,0,-304,19,52);
    own(obj,100,3,0,-304,19,60);
    own(obj,100,3,0,4,19,56,Kobj::kTask);
  }
  own(plain,100,3,0,4);
  fs::create_directories(root/"usr/libexec");
  auto& sig=*const_cast<trap::Sig*>(trap::sig_of(g_exe_path));
  std::string xml;
  auto set_xml=[&](std::string value) {
    xml="12345678<key>com.apple.private.memory.ownership_transfer</key>\n"+value;
    sig.ents=reinterpret_cast<uint8_t*>(xml.data());
    sig.ents_len=xml.size();
  };
  set_xml("<true/>");
  own(tagged,101,3,0,8);
  trap::immutable_image=true;
  own(tagged,101,3,0,0);
  own(tagged,100,2,3,0);
  own(tagged,101,6,0,4);
  own(tagged,101,0,0,4);
  own(purgeable,101,0,1,0);
  for (auto value:{"<false/>","<string>true</string>","<array><true/></array>","<tru"}) {
    set_xml(value);
    own(tagged,101,3,0,8);
  }
  sig.ents=nullptr;
  sig.ents_len=0;
  memobj::port_gone(ipc::objects[tagged]);
  own(child,100,3,0,0);
  for (auto obj:{child,plain,purgeable}) memobj::port_gone(ipc::objects[obj]);
  own(child,100,3,0,4);
  {
    shm::Hold h(memobj::g->lock);
    memobj::collect();
    assert(!memobj::g->used);
  }
  puts("PASS Mach memory ownership 4902, named ledger, subview, purgeable, entitlement and release");
  uint32_t bad[19]{2};
  Request rq{0x80000013,40,0,0,0,3812,reinterpret_cast<uint8_t*>(bad)};
  assert(!parse(rq));
  rq.size=101;
  assert(!parse(rq));
  assert(!munmap(area,8*page));
  fs::remove_all(root);
  puts("PASS VM entry and map 3x3, 9 forks, shared and private mappings, maximum, no access, strict and masked rights, release and collection");
}
