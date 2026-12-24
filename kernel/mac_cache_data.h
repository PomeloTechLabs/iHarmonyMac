// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdint>
#include <cstring>
#include <vector>
#include <cerrno>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// A dyld subcache groups code and immutable data in the same __TEXT
// mapping. Keep whole data pages file-backed and read-only. All offsets
// below are relative to the start of a single mapping, never a host path.
namespace idroid::cache_data {
struct Span { uint64_t begin, end; };

// One immutable inventory for the session owner. The loader publishes once
// before running the guest. A later reload cancels an unfinished sweep and
// never reuses its storage. No pointer into the loader's vectors survives.
class CacheSurvey {
  enum Phase : unsigned { Empty, Active, Cancelled };
  std::atomic<unsigned> phase{Empty};
  std::vector<Span> ranges;
  size_t code_count{};
  // Only the owner pressure thread advances these fields.
  size_t index{};
  uint64_t offset{}, start{}, next{};
public:
  struct Result {
    uint64_t bytes[2]{}, resident[2]{}, failed[2]{}, duration{};
    unsigned errors{};
    int first_error{};
  };
private:
  Result current{};
public:
  void cancel() {
    if (phase.load(std::memory_order_relaxed)==Active)
      phase.store(Cancelled,std::memory_order_release);
  }
  // smaps reports the calling process's accounting. It cannot give a
  // union of touched pages. Do not attribute a VMA crossing a boundary,
  // a replacement with different sharing, or an incomplete scan.
  struct Totals {
    uint64_t size{},rss{},pss{},anon{},dirty{};
  };
  struct View { Totals code{},data{},other{}; };
  bool account(FILE* input, View& out, const char** reason=nullptr) const {
    if (reason) *reason="inactive";
    if (!input || phase.load(std::memory_order_acquire)!=Active) return false;
    View result{};
    uint64_t expected[2]{};
    for (size_t i=0;i<ranges.size();++i)
      expected[i>=code_count]+=(ranges[i].end-ranges[i].begin)>>10;
    Totals* group=nullptr;
    char line[1024];
    unsigned fields=0;
    unsigned long long previous=0;
    if (reason) *reason="header";
    while (fgets(line,sizeof line,input)) {
      if (!strchr(line,'\n')) {
        int c;
        do { c=fgetc(input); } while (c!=EOF && c!='\n');
        if (c==EOF) return false;
      }
      unsigned long long lo,hi;
      char mode[5]{};
      if (strchr(line,'-') && sscanf(line,"%llx-%llx %4s",&lo,&hi,mode)==3) {
        if ((group && fields!=15) || hi<=lo || lo<previous ||
            ((lo|hi)%4096) || strlen(mode)!=4) return false;
        previous=hi;
        group=&result.other;
        // Adjacent entries in the same private snapshot can be merged by
        // mmap. Publication rejects overlaps, so sum intersections and
        // require exact coverage by one type with no gap or overhang.
        uint64_t covered[2]{};
        for (size_t i=0;i<ranges.size();++i) {
          const auto r=ranges[i];
          if (hi<=r.begin || lo>=r.end) continue;
          covered[i>=code_count]+=std::min<uint64_t>(hi,r.end)-std::max<uint64_t>(lo,r.begin);
        }
        if (covered[0]) {
          if (reason) *reason="code";
          if (covered[0]!=hi-lo || strcmp(mode,"r-xs")) return false;
          group=&result.code;
        } else if (covered[1]) {
          if (reason) *reason="data";
          if (covered[1]!=hi-lo || mode[3]!='p' || mode[2]=='x') return false;
          group=&result.data;
        }
        if (reason) *reason="metrics";
        group->size+=(hi-lo)>>10;
        fields=0;
        continue;
      }
      if (!group) return false;
      auto add=[&](unsigned bit,uint64_t& target,const char* p) {
        unsigned long long n;
        char unit[4]{};
        if ((fields&bit) || sscanf(p,"%llu %3s",&n,unit)!=2 ||
            strcmp(unit,"kB") || n>group->size-target) return false;
        fields|=bit;
        target+=n;
        return true;
      };
      if (!strncmp(line,"Rss:",4) && !add(1,group->rss,line+4)) return false;
      if (!strncmp(line,"Pss:",4) && !add(2,group->pss,line+4)) return false;
      if (!strncmp(line,"Anonymous:",10) && !add(4,group->anon,line+10)) return false;
      if (!strncmp(line,"Private_Dirty:",14) && !add(8,group->dirty,line+14)) return false;
    }
    if (reason) *reason="coverage";
    if (ferror(input) || fields!=15 || result.code.size!=expected[0] ||
        result.data.size!=expected[1] || phase.load(std::memory_order_acquire)!=Active) return false;
    if (reason) *reason="ok";
    out=result;
    return true;
  }
  // Only the serial loader calls publish/cancel.
  template<class Text, class Data>
  bool publish(const Text& code, const Data* data, size_t count) {
    if (phase.load(std::memory_order_relaxed)!=Empty || code.empty() ||
        (count && !data)) return false;
    std::vector<Span> plan;
    auto add=[&](const auto& r) {
      if (!r.addr || !r.size || (r.addr|r.size)%4096 || r.size>UINT64_MAX-r.addr)
        return false;
      for (auto old:plan)
        if (old.begin<r.addr+r.size && old.end>r.addr) return false;
      plan.push_back({r.addr,r.addr+r.size});
      return true;
    };
    for (const auto& r:code) if (!add(r)) return false;
    for (size_t i=0;i<count;++i) if (!add(data[i])) return false;
    code_count=code.size();
    ranges.swap(plan);
    phase.store(Active,std::memory_order_release);
    return true;
  }
  // At most 128 MiB of virtual addresses per half-second pressure tick.
  // mincore queries residency without reading the pages. A missing range
  // is reported separately and never counted as a successful eviction.
  bool step(uint64_t now_ms, Result& result, size_t budget=128u<<20) {
    if (phase.load(std::memory_order_acquire)!=Active || now_ms<next) return false;
    const long unit=sysconf(_SC_PAGESIZE);
    if ((unit!=4096 && unit!=16384) || !budget || budget%unit) return false;
    if (!index && !offset) start=now_ms;
    const int saved=errno;
    unsigned char vec[2048];
    while (budget && index<ranges.size()) {
      const auto range=ranges[index];
      const auto kind=index>=code_count;
      const size_t left=range.end-range.begin-offset;
      const size_t n=std::min({left,budget,sizeof(vec)*unit});
      if (n%unit || (range.begin+offset)%unit) {
        if (!current.errors++) current.first_error=EINVAL;
        current.failed[kind]+=n;
      } else if (mincore(reinterpret_cast<void*>(range.begin+offset),n,vec)) {
        if (!current.errors++) current.first_error=errno;
        current.failed[kind]+=n;
      } else {
        current.bytes[kind]+=n;
        for (size_t i=0;i<n/unit;++i)
          if (vec[i]&1) current.resident[kind]+=unit;
      }
      budget-=n;
      offset+=n;
      if (left==n) { ++index; offset=0; }
    }
    errno=saved;
    if (index<ranges.size() || phase.load(std::memory_order_acquire)!=Active) return false;
    current.duration=now_ms-start;
    result=current;
    index=0;
    current={};
    next=now_ms+10000;
    return true;
  }
};
// Each range splits the VMA in every descendant. Favor large ranges.
constexpr uint64_t page=16384, minimum=2*1024*1024;
constexpr size_t max_ranges=64;
// Measure the cost of fewer file boundaries at the same process count.
constexpr uint64_t long_minimum=8ull<<20;
// Favor a few long file runs. Splitting a subcache adds VMAs to every
// descendant, including services that never read the section.
constexpr size_t compact_limit=24;
constexpr uint64_t compact_minimum=3ull<<20;
inline void keep_large(std::vector<Span>& spans,size_t used) {
  if (used>=compact_limit) { spans.clear(); return; }
  spans.erase(std::remove_if(spans.begin(),spans.end(),[](const Span& item) {
    return item.end<item.begin || item.end-item.begin<compact_minimum;
  }),spans.end());
  if (spans.size()<=compact_limit-used) return;
  std::sort(spans.begin(),spans.end(),[](const Span& l,const Span& r) {
    const auto a=l.end-l.begin, b=r.end-r.begin;
    return a>b || (a==b && l.begin<r.begin);
  });
  spans.resize(compact_limit-used);
  std::sort(spans.begin(),spans.end(),[](const Span& l,const Span& r) {
    return l.begin<r.begin;
  });
}

// Only measure complete copies, before any guest runs. A temporary
// read-only mapping lets mincore check the input without faulting it in.
// Neither the live text mapping nor writable snapshot is advised.
struct SourcePages {
  uint64_t checked{}, warm{}, copied{}, remaining{}, advised{};
  unsigned spans{}, errors{};
  int last_error{};
  struct View {
    void* addr=MAP_FAILED;
    size_t length{};
    uint64_t offset{}, initial{};
    int source=-1;
    View()=default;
    View(const View&)=delete;
    View& operator=(const View&)=delete;
    ~View() {
      const int saved=errno;
      if (addr!=MAP_FAILED) munmap(addr,length);
      errno=saved;
    }
    bool resident(uint64_t& bytes) const {
      const auto unit=sysconf(_SC_PAGESIZE);
      if (unit!=4096 && unit!=16384) return false;
      unsigned char vec[4096];
      bytes=0;
      for (size_t at=0;at<length;) {
        const size_t take=std::min(length-at,sizeof(vec)*unit);
        if (mincore(static_cast<uint8_t*>(addr)+at,take,vec)) return false;
        for (size_t i=0;i<take/unit;++i) if (vec[i]&1) bytes+=unit;
        at+=take;
      }
      return true;
    }
    bool open_file(int fd,uint64_t off,uint64_t len) {
      struct stat st{};
      if (addr!=MAP_FAILED || !len || (off|len)%page || len>SIZE_MAX ||
          fstat(fd,&st) || !S_ISREG(st.st_mode) || st.st_size<0 ||
          off>uint64_t(st.st_size) || len>uint64_t(st.st_size)-off ||
          (fcntl(fd,F_GETFL)&O_ACCMODE)!=O_RDONLY) return false;
      addr=mmap(nullptr,len,PROT_READ,MAP_PRIVATE,fd,off);
      if (addr==MAP_FAILED) return false;
      length=len;
      offset=off;
      if (!resident(initial)) return false;
      source=fd;
      return true;
    }
  };
  bool finish(const View& v) {
    const int saved=errno;
    uint64_t before=0, after=0;
    if (v.source<0 || !v.resident(before)) {
      ++errors;
      errno=saved;
      return false;
    }
    const int rc=posix_fadvise(v.source,v.offset,v.length,POSIX_FADV_DONTNEED);
    if (rc) { ++errors; last_error=rc; }
    else advised+=v.length;
    if (!v.resident(after)) { ++errors; errno=saved; return false; }
    ++spans;
    checked+=v.length;
    warm+=v.initial;
    copied+=before;
    remaining+=after;
    errno=saved;
    return !rc;
  }
};

template<class T> T get(const uint8_t* p) {
  T v;
  memcpy(&v,p,sizeof v);
  return v;
}

inline std::vector<uint64_t> images(const uint8_t* base, uint64_t length) {
  if (!base || length<0x1c8 || memcmp(base,"dyld_v1",7)) return {};
  const auto off=get<uint32_t>(base+0x1c0), n=get<uint32_t>(base+0x1c4);
  if (!n || n>20000 || off<0x1c8 || off>length || n>(length-off)/32) return {};
  std::vector<uint64_t> out;
  out.reserve(n);
  for (unsigned i=0;i<n;++i) out.push_back(get<uint64_t>(base+off+32*i));
  std::sort(out.begin(),out.end());
  if (!out.front() || std::adjacent_find(out.begin(),out.end())!=out.end()) return {};
  return out;
}

inline bool data_section(const uint8_t* record) {
  const auto flags=get<uint32_t>(record+64);
  if (flags!=0 && flags!=2 && flags!=0x6800000b) return false;
  const auto* name=reinterpret_cast<const char*>(record);
  // Swift protocol, conformance, type and layout descriptors contain
  // references, not function bodies. Accept only plain data sections.
  if (!flags)
    for (const auto* candidate:{"__swift5_proto","__swift5_protos","__swift5_types",
                                "__swift5_types2","__swift5_builtin","__swift5_mpenum"})
      if (!strncmp(name,candidate,16)) return true;
  for (const auto* candidate:{"__const","__cstring","__oslogstring","__ustring","__unwind_info",
                              "__eh_frame","__gcc_except_tab","__objc_methlist","__constg_swiftt",
                              "__swift5_typeref","__swift5_reflstr","__swift5_fieldmd",
                              "__swift5_capture","__swift5_assocty","__speechdata"})
    if (!strncmp(name,candidate,16)) return true;
  return false;
}

// One bad image invalidates the whole mapping's plan. Known section names
// alone are insufficient: flags, extents, offsets, and ordering must agree.
inline bool image(const uint8_t* data, uint64_t base, uint64_t file, uint64_t start,
                  uint64_t limit, std::vector<Span>& spans, uint64_t threshold=minimum) {
  if (limit<start || limit-start<32) return false;
  const auto* header=data+start;
  const auto count=get<uint32_t>(header+16), bytes=get<uint32_t>(header+20);
  if (get<uint32_t>(header)!=0xfeedfacf || get<uint32_t>(header+4)!=0x100000c ||
      !count || bytes>limit-start-32 || bytes>(1u<<20) || count>bytes/8) return false;
  bool found=false;
  const uint8_t* cmd=header+32;
  uint32_t remaining=bytes;
  for (unsigned i=0;i<count;++i) {
    if (remaining<8) return false;
    const auto len=get<uint32_t>(cmd+4);
    if (len<8 || len>remaining) return false;
    if (get<uint32_t>(cmd)==0x19) {
      if (len<72) return false;
      if (!memcmp(cmd+8,"__TEXT",7)) {
        if (found) return false;
        found=true;
        const auto size=get<uint64_t>(cmd+32);
        const auto n=get<uint32_t>(cmd+64);
        if (get<uint64_t>(cmd+24)!=base+start || size>limit-start || size<32+bytes ||
            get<uint64_t>(cmd+40)!=file+start || get<uint64_t>(cmd+48)!=size ||
            get<uint32_t>(cmd+56)!=5 || get<uint32_t>(cmd+60)!=5 ||
            n>(len-72)/80 || 72+n*80!=len) return false;
        uint64_t last=start+32+bytes, run=0;
        auto finish=[&] {
          if (!run) return;
          const auto begin=(run+page-1)&~(page-1), end=last&~(page-1);
          if (end>begin && end-begin>=threshold) spans.push_back({begin,end});
          run=0;
        };
        for (unsigned j=0;j<n;++j) {
          const auto* s=cmd+72+80*j;
          const auto length=get<uint64_t>(s+40);
          if (!length) continue;
          const auto off=get<uint64_t>(s+32)-base;
          if (off<last || off>start+size || length>start+size-off ||
              memcmp(s+16,"__TEXT",7)) return false;
          const bool eligible=data_section(s) && get<uint32_t>(s+48)==file+off;
          // Permit at most an alignment gap, and only zero padding.
          static constexpr uint8_t zeros[16]{};
          if (!eligible || off-last>sizeof zeros || memcmp(data+last,zeros,off-last)) finish();
          if (eligible && !run) run=off;
          last=off+length;
        }
        finish();
      } else if (get<uint32_t>(cmd+60)&4) {
        return false; // another executable segment needs its own layout
      }
    }
    cmd+=len;
    remaining-=len;
  }
  return found && !remaining;
}

inline std::vector<Span> plan(const std::vector<uint64_t>& addresses, const uint8_t* data,
                              uint64_t base, uint64_t file, uint64_t length,
                              uint64_t threshold=minimum, size_t capacity=max_ranges) {
  if (threshold<page || threshold%page || !capacity ||
      !data || !length || length>UINT32_MAX || (base|file|length)&(page-1) ||
      base>UINT64_MAX-length || file>UINT64_MAX-length) return {};
  std::vector<Span> ranges;
  auto it=std::lower_bound(addresses.begin(),addresses.end(),base);
  while (it!=addresses.end() && *it<base+length) {
    const uint64_t start=*it++-base;
    const auto limit=it==addresses.end() ? length : std::min(*it-base,length);
    if (!image(data,base,file,start,limit,ranges,threshold) || ranges.size()>capacity) return {};
  }
  return ranges;
}
}  // namespace idroid::cache_data
