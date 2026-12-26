// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_inherited_text.h"
#include <cassert>
#include <sys/wait.h>

using namespace idroid::inherited_text;
static void check_child(pid_t child) {
  int status{};
  assert(child>0 && waitpid(child,&status,0)==child && WIFEXITED(status) && !WEXITSTATUS(status));
}

// A plain arm64 plugin receives its object from another image. It imports
// objc_msgSend and a Block class, but no specific Objective-C receiver class.
static void check_callback_imports() {
  namespace tlv = idroid::mac_tlv;
  constexpr unsigned base=4096, names=1024, start=names+2040;
  unsigned char image[4096]{};
  auto put=[&](unsigned pos, uint32_t value) { memcpy(image+pos,&value,4); };
  put(0,0xfeedfacf); put(4,0x0100000c); put(12,6); put(16,6); put(24,0x80);
  unsigned end=32;
  auto command=[&](unsigned type, unsigned bytes) {
    unsigned pos=end;
    put(pos,type); put(pos+4,bytes);
    end+=bytes;
    return pos;
  };
  auto load=[&](const char* path) {
    auto pos=command(0xc,128);
    put(pos+8,24);
    strcpy(reinterpret_cast<char*>(image+pos+24),path);
    return image+pos+24;
  };
  load(tlv::standard);
  auto objc=load(tlv::objc);
  auto framework=load(tlv::foundation);
  auto text=command(0x19,152), section=text+72;
  memcpy(image+text+8,"__TEXT",7);
  put(text+48,sizeof image); put(text+64,1);
  memcpy(image+section,"__objc_methname",16);
  memcpy(image+section+16,"__TEXT",7);
  put(section+48,names); put(section+64,2);
  auto sym=command(2,24), dyn=command(11,80);
  put(20,end-32);
  put(sym+8,end); put(sym+12,2); put(sym+16,end+32); put(sym+20,96);
  put(dyn+28,2);
  image[end+4]=image[end+20]=1; // N_UNDF | N_EXT
  image[end+7]=1; image[end+23]=2;
  put(end,1); put(end+16,49);
  memcpy(image+end+33,tlv::global_block,sizeof tlv::global_block);
  memcpy(image+end+81,tlv::message,sizeof tlv::message);
  int fd=memfd_create("callback",MFD_CLOEXEC);
  assert(fd>=0);
  auto selected=[&](const char* selector, bool terminated=true) {
    // Cross the 2048-byte read boundary. No earlier selector may qualify.
    size_t len=strlen(selector);
    assert(start+len<sizeof image);
    memcpy(image+start,selector,len+1);
    put(section+40,start-names+len+terminated);
    assert(pwrite(fd,image,sizeof image,base)==ssize_t(sizeof image));
    auto deps=tlv::dependencies(image,end,fd,base,sizeof image,false,true,true,true,true);
    assert(deps.methods==(deps.notifications ? objc : nullptr));
    return deps.notifications;
  };
  for (auto selector : {"getNotificationSettingsWithCompletionHandler:",
                        "getFileProviderServicesForItemAtURL:completionHandler:",
                        "requestAccessForMediaType:completionHandler:",
                        "loadValuesAsynchronouslyForKeys:completionHandler:",
                        "finishWritingWithCompletionHandler:", "getShareableContentWithCompletionHandler:",
                        "requestAuthorizationForAccessLevel:handler:", "remoteObjectProxy"})
    assert(selected(selector));
  memcpy(framework,tlv::appkit,sizeof tlv::appkit);
  assert(selected("beginSheet:completionHandler:") && selected("openURL:configuration:completionHandler:"));
  assert(!selected("beginSheet:completionHandler:",false));
  assert(!selected("beginSheet:completionHandler:extra") && !selected("_beginSheet:completionHandler:"));
  assert(!selected("retain") && !selected("unknown:completionHandler:"));
  memcpy(image+end+33,tlv::stack_block,sizeof tlv::stack_block);
  assert(selected("retain"));
  constexpr auto open="openURL:configuration:completionHandler:";
  image[end+7]=2; // wrong Block import ordinal
  assert(!selected(open));
  image[end+7]=1; image[end+23]=1;
  assert(!selected(open));
  image[end+23]=2; put(8,2); // arm64e never selects this bridge
  assert(!selected(open));
  put(8,0); framework[0]='?';
  assert(!selected(open));
  assert(!close(fd));
}

int main() {
  check_callback_imports();
  constexpr auto app="/Applications/Demo.app/Contents/MacOS/Demo";
  constexpr auto helper="/System/Volumes/Data/Applications/Demo.app/Contents/Frameworks/H.app/Contents/MacOS/H";
  assert(related(app,helper) && related(helper,app));
  assert(!related(app,"/Applications/Demo.app2.app/Contents/MacOS/Demo"));
  assert(!related(app,"/Applications/Demo.app/Contents/../Demo"));
  assert(!related(app,"/Users/user/Applications/Demo.app/Contents/MacOS/Demo"));
  assert(!related("/bin/sh","/bin/sh"));
  constexpr size_t length=minimum, offset=16384;
  int fd=memfd_create("mock",MFD_CLOEXEC);
  assert(fd>=0 && !ftruncate(fd,offset+length));
  unsigned char byte=9;
  assert(pwrite(fd,&byte,1,offset+length-1)==1);
  Key key{};
  assert(!identify(fd,offset+1,length,key) && !identify(fd,offset,length+16384,key));
  assert(identify(fd,offset,length,key));
  auto* original=static_cast<unsigned char*>(mmap(nullptr,length,PROT_READ|PROT_WRITE,
                                                 MAP_ANONYMOUS|MAP_PRIVATE,-1,0));
  assert(original!=MAP_FAILED && !private_rx(uintptr_t(original),length));
  original[0]=1; // parent-only ABI edit
  original[length-1]=9;
  assert(!mprotect(original,length,PROT_READ|PROT_EXEC));
  assert(private_rx(uintptr_t(original),length));
  auto* dest=mmap(nullptr,length,PROT_NONE,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
  assert(dest!=MAP_FAILED);
  idroid::reuse::enabled=true;
  Inventory test;
  test.remember(original,key);
  test.remember(original,key);
  assert(test.count==1);
  assert(!test.consume_forked());
  auto descendant=fork();
  if (!descendant) {
    test.after_fork();
    auto nested=fork();
    if (!nested) {
      test.after_fork();
      assert(test.consume_forked() && !test.consume_forked());
      _exit(0);
    }
    check_child(nested);
    assert(test.consume_forked() && !test.consume_forked());
    test.after_fork();
    test.reset_exec();
    assert(!test.consume_forked() && !test.count);
    _exit(0);
  }
  check_child(descendant);
  assert(!test.consume_forked() && test.count==1);
  auto report=[](size_t n){assert(n==length);};
  for (unsigned trial=0;trial<7;++trial) {
    const auto child=fork();
    if (child) { check_child(child); continue; }
    if (trial==1) assert(!mprotect(original+16384,16384,PROT_READ));
    if (trial==2) assert(!test.busy.test_and_set());
    test.after_fork();
    const bool inherited=test.consume_forked();
    assert(inherited==(trial!=2) && !test.consume_forked());
    const auto parked=test.prepare(inherited && trial!=0,100,report);
    if (trial<3) { assert(!parked && !test.waiting); _exit(0); }
    assert(parked==length && !test.count && test.waiting==1);
    size_t same{};
    Key other=key;
    ++other.ino;
    assert(test.take(dest,fd,other,101,same)==MAP_FAILED && test.waiting==1);
    if (trial==3) {
      test.expire(100+lifetime);
      assert(!test.waiting && !test.deadline);
    } else if (trial==4) {
      assert(test.take(dest,fd,key,100+lifetime,same)==MAP_FAILED && !test.waiting);
    } else if (trial==5) {
      assert(test.take(dest,-1,key,101,same)==MAP_FAILED && !test.waiting);
    } else {
      assert(test.take(dest,fd,key,101,same)==dest && !test.waiting && !test.deadline);
      auto* p=static_cast<unsigned char*>(dest);
      assert(same==length-sysconf(_SC_PAGESIZE) && p[0]==0 && p[length-1]==9);
      assert(test.take(dest,fd,key,102,same)==MAP_FAILED);
      p[length-1]=7;
      assert(!mprotect(p,length,PROT_READ|PROT_EXEC));
      assert(private_rx(uintptr_t(p),length));
      auto nested=fork();
      if (!nested) _exit(p[length-1]==7 ? 0 : 1);
      check_child(nested);
    }
    _exit(0);
  }
  auto multi=fork();
  if (!multi) {
    for (unsigned i=1;i<12;++i) {
      Key other=key;
      other.bytes=(i+1)*minimum;
      other.ino+=i;
      void* p=mmap(nullptr,other.bytes,PROT_READ|PROT_EXEC,MAP_PRIVATE|MAP_ANONYMOUS,-1,0);
      assert(p!=MAP_FAILED);
      test.remember(p,other);
    }
    assert(test.count==test.capacity && test.current[0].key.bytes==12*minimum);
    size_t total=0;
    test.after_fork();
    auto n=test.prepare(true,100,[&](size_t bytes){ total+=bytes; });
    assert(n==total && total<=maximum && total>maximum-12*minimum);
    assert(test.waiting>1 && test.waiting<test.capacity);
    test.reset_exec();
    assert(!test.waiting && !test.count && !test.deadline);
    _exit(0);
  }
  check_child(multi);
  assert(original[0]==1 && original[length-1]==9);
  assert(!munmap(original,length) && !munmap(dest,length) && !close(fd));
  puts("Inherited text isolation, file refresh, invalidation and expiry passed");
}
