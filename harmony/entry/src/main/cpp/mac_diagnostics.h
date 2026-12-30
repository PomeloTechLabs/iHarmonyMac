// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <mutex>
#include <string>
#include <string_view>
#include <sys/sysinfo.h>

namespace mine::diagnostics {
// Maximum preview slot range, including 6 reserved and 64 high-RAM slots.
inline constexpr int desktop_slots = 208 + 6 + 64;
#ifdef MINE_TRIAL_SURFACE_MIB
inline constexpr int surface_limit_kib = MINE_TRIAL_SURFACE_MIB * 1024;
#else
inline constexpr int surface_limit_kib = 512 * 1024;
#endif
// The child log pipe can contain paths, arguments, URLs and text supplied
// by an app. Never spool it. Reconstruct only known events and integers.
inline int field(std::string_view line, std::string_view key) {
  auto pos = line.find(key);
  if (pos == line.npos) return -1;
  int value = -1;
  const auto result = std::from_chars(line.data() + pos + key.size(), line.data() + line.size(), value);
  return result.ec == std::errc{} ? value : -1;
}

// Account and Store events contain only fixed executable names and numeric
// process outcomes. Never retain an account identifier, URL or argument.
inline constexpr const char* account_components[] = {
    "AppleIDSettings", "akd", "appleaccountd", "appleidsetupd", "accountsd",
    "AuthKitUIMacService", "AuthKitUIService", "AuthenticationServicesAgent",
    "authd", "coreauthd", "biometrickitd", "cdpd", "cloudd", "bird", "swcd", "apsd",
    "identityservicesd", "imagent", "amsaccountsd", "amsengagementd",
    "amsondevicestoraged", "App Store", "appstored", "appstoreagent",
    "appstorecomponentsd", "storeaccountd", "storekitd", "storekitagent",
    "syncdefaultsd", "cloudphotod", "photolibraryd", "followupd", "adid", "ctkd"
};
inline const char* account_component(std::string_view leaf) {
  for (auto name : account_components) if (leaf == name) return name;
  return nullptr;
}

inline const char* component(std::string_view path) {
  // Fixed labels for embedded processes. Never emit a path or a caller-supplied role.
  const auto leaf=path.substr(path.rfind('/')+1);
  if (const auto* name = account_component(leaf)) return name;
  if (leaf=="WeChatAppEx Helper") return "WeChatAppExHelper";
  if (leaf=="WeChatAppEx Helper (GPU)") return "WeChatAppExGPU";
  if (leaf=="WeChatAppEx Helper (Renderer)") return "WeChatAppExRenderer";
  if (leaf=="WeChatAppEx Helper (Plugin)") return "WeChatAppExPlugin";
  for (auto name : {"Finder", "WindowServer", "loginwindow", "Dock", "Safari", "Terminal",
                    "MenuBarAgent", "SystemUIServer", "fontworker", "imklaunchagent", "ViewBridgeAuxiliary",
                    "iconservicesagent", "iconservicesd", "GeneralSettings", "AboutExtension", "DisplaysExt",
                    "WallpaperAgent", "WallpaperExport", "usernotificationsd", "NotificationCenter",
                    "donotdisturbd", "lsregister", "bundlefiles", "mine-web-start", "SetupAssistantSpringboard",
                    "diskimagescontroller", "diskimagesiod", "Language Chooser", "mine-desktop-network", "launchctl",
                    "System Settings", "WeChat", "WeChatAppEx", "VTDecoderXPCService",
                    "Stocks", "UIKitSystem", "Calculator", "Clock", "mobiletimerd",
                    "Calendar", "calaccessd", "Reminders", "remindd", "communicationtrustd",
                    "adprivacyd", "contentlinkingd", "com.apple.geod", "csnameddatad", "systemkeychain",
                    "audiomxd", "coreaudiod", "com.apple.audio.SandboxHelper",
                    "com.apple.WebKit.GPU", "com.apple.WebKit.WebContent",
                    "com.apple.WebKit.Networking", "mine-desktop-backdrop", "launchd"}) {
    if (leaf == name) return name;
  }
  return "other";
}

class Events {
  // A physical device can fail while another one succeeds. Report a floor
  // mismatch only after the runtime has rejected the entire candidate list.
  std::atomic<bool> old_api_{}, other_missing_{}, no_device_{};
  std::atomic<bool> legacy_gpu_{};
  // Retries can be synchronized across many XPC jobs. Keep one sample
  // per reason per ten seconds so the small rotating logs retain boot.
  std::atomic<int64_t> headroom_at_{}, backlog_at_{}, swap_at_{};
  static bool sample(std::atomic<int64_t>& deadline) {
    using namespace std::chrono;
    int64_t now = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    auto next = deadline.load(std::memory_order_relaxed);
    return now >= next && deadline.compare_exchange_strong(next, now + 10000, std::memory_order_relaxed);
  }
  static constexpr size_t capacity = 32768;
  std::mutex lock_;
  char buffer_[capacity];
  size_t used_ = 0;
  unsigned lost_ = 0;
 public:
  void gpu(std::string_view line) {
    // Never spool object labels, shader diagnostics or guest resource numbers.
    // The Rust logger limits each source to 16 samples, not a lifetime count.
    constexpr std::string_view pipeline = "INFO reims_vgpu::pipeline: ";
    if (line.starts_with(pipeline)) {
      const auto event = line.substr(pipeline.size());
      if (event.starts_with("large ")) {
        const int bytes = field(event," bytes=");
        if (bytes < 0 || bytes > (4 << 20)) return;
        if (event.starts_with("large seed bytes=")) {
          const int accepted = field(event," accepted=");
          if (accepted == 0 || (accepted == 1 && bytes > 32))
            record("gpu large seed bytes=%d accepted=%d",bytes,accepted);
        } else if (event.starts_with("large saved bytes=") && bytes > 32) {
          record("gpu large saved bytes=%d",bytes);
        }
        return;
      }
      if (event.starts_with("cache saved bytes=")) {
        const int bytes=field(event," bytes=");
        if (bytes>=32 && bytes<=(256<<20)) record("gpu cache saved bytes=%d",bytes);
        return;
      }
      if (event.starts_with("direct texture remap ")) {
        record("gpu texture event=%s", "remap");
        return;
      }
      if (event.starts_with("render ")) {
        if (event.starts_with("render surface refused (")) {
          const bool busy = event.find("Texture index ") != event.npos && event.ends_with(" is granted already");
          record("gpu texture event=%s", busy ? "surface_busy" : "surface_refused");
        } else if (event.starts_with("render pipeline refused (rt-refused-translation)") &&
                   event.ends_with("cause TextureState")) {
          record("gpu texture event=%s", "unsupported_state");
        } else if (event.starts_with("render command refused (rt-refused-gap)") &&
                   event.find("texture slot ") != event.npos) {
          if (event.ends_with("(bound=false)")) record("gpu texture event=%s", "unbound");
          if (event.ends_with("(bound=true)")) record("gpu texture event=%s", "view_mismatch");
        }
        return;
      }
      if (!event.starts_with("create graphics=") && !event.starts_with("cache bytes=")) return;
    }
    constexpr std::string_view swapchain = "INFO reims_vgpu_vulkan::rt_swapchain: OHOS swapchain ";
    if (line.starts_with(swapchain)) {
      const auto event = line.substr(swapchain.size());
      auto parse_dim = [](std::string_view text, std::string_view key, int& w, int& h) -> bool {
        const auto pos = text.find(key);
        if (pos == text.npos) return false;
        const char* p = text.data() + pos + key.size();
        const char* end = text.data() + text.size();
        const auto r1 = std::from_chars(p, end, w);
        if (r1.ec != std::errc{} || r1.ptr >= end || *r1.ptr != 'x') return false;
        const auto r2 = std::from_chars(r1.ptr + 1, end, h);
        return r2.ec == std::errc{} && w > 0 && w <= 16384 && h > 0 && h <= 16384;
      };
      auto parse_hex = [](std::string_view text, std::string_view key, unsigned& out) -> bool {
        const auto pos = text.find(key);
        if (pos == text.npos) return false;
        const char* p = text.data() + pos + key.size();
        const char* end = text.data() + text.size();
        if (end - p < 3 || p[0] != '0' || (p[1] != 'x' && p[1] != 'X')) return false;
        const auto r = std::from_chars(p + 2, end, out, 16);
        return r.ec == std::errc{} && out <= 0xffffu;
      };
      const auto pre_pos = event.find("pre_transform=");
      int w = 0, h = 0, cw = 0, ch = 0;
      unsigned pre = 0, cur_t = 0, sup = 0;
      const bool sub_true = event.find("ignore_suboptimal=true") != event.npos;
      const bool sub_false = event.find("ignore_suboptimal=false") != event.npos;
      if (pre_pos != event.npos &&
          parse_dim(event.substr(0, pre_pos), "extent=", w, h) &&
          parse_dim(event.substr(0, pre_pos), "(current=", cw, ch) &&
          parse_hex(event.substr(pre_pos), "pre_transform=", pre) &&
          parse_hex(event.substr(pre_pos), " (current=", cur_t) &&
          parse_hex(event.substr(pre_pos), " supported=", sup) &&
          sub_true != sub_false) {
        record("gpu swapchain extent=%dx%d cur=%dx%d pre=%u curT=%u sup=%u ignoreSub=%d",
               w, h, cw, ch, pre, cur_t, sup, int(sub_true));
      }
      return;
    }
    constexpr std::string_view prefix="INFO reims_vgpu::startup: ";
    if (line.starts_with(prefix)) {
      const auto event=line.substr(prefix.size());
      if (event=="missing=Vulkan1.2") old_api_=true;
      else if (event.starts_with("missing=")) other_missing_=true;
      else if (event=="error=noDevice") no_device_=true;
      else if (event.starts_with("profile=extensions12 rendering=")) legacy_gpu_=true;
    }
    record("%.*s", int(line.size()), line.data());
  }

  bool legacy_gpu() const { return legacy_gpu_.load(); }

  const char* gpu_failure() const {
    if (no_device_ && other_missing_) return "设备缺少桌面所需的 Vulkan 功能（状态 -19）";
    if (no_device_ && old_api_) return "设备驱动低于 Vulkan 1.2（状态 -19）";
    return "GPU 服务启动失败（状态 -19）";
  }

  // Called even with GPU locks held. No file I/O or ArkTS on these threads.
  template<class... Args>
  void record(const char* fmt, Args... args) {
    using namespace std::chrono;
    char text[384];
    int n = std::snprintf(text, sizeof text, fmt, args...);
    if (n <= 0 || size_t(n) >= sizeof text) return;
    auto at = duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
    auto mono = duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count();
    std::lock_guard guard(lock_);
    if (used_ + size_t(n) + 64 > capacity) { ++lost_; return; }
    int size = std::snprintf(buffer_ + used_, capacity - used_, "%lld mono=%lld %s\n",
                             (long long)at, (long long)mono, text);
    if (size > 0) used_ += size_t(size);
  }

  // Sample system-wide swap on the host polling thread. It is neither a
  // process allowance nor a measurement of the guest's swapped pages.
  std::string take_with_memory() {
    if (sample(swap_at_)) {
      struct sysinfo info{};
      if (!sysinfo(&info) && info.mem_unit && info.freeswap <= info.totalswap) {
        const auto kib = [&](unsigned long value) {
          return static_cast<unsigned long long>(value) * info.mem_unit / 1024;
        };
        record("system swap totalKiB=%llu freeKiB=%llu", kib(info.totalswap), kib(info.freeswap));
      }
    }
    return take();
  }

  std::string take() {
    std::lock_guard guard(lock_);
    std::string result(buffer_, used_);
    if (lost_) result += "native events dropped=" + std::to_string(lost_) + "\n";
    lost_ = 0;
    used_ = 0;
    return result;
  }

  void guest(std::string_view line) {
    if (line == "macOS Apple push job enabled=0" || line == "macOS Apple push job enabled=1") {
      record("guest apple push enabled=%d", int(line.back() == '1'));
    } else if (line.starts_with("macOS account gate ")) {
      const int kind=field(line," kind="), ok=field(line," slotOk=");
      const int focused=field(line," focused="), live=field(line," live=");
      if (kind<1 || kind>10 || unsigned(ok)>1 || unsigned(focused)>1 || live<1 || live>desktop_slots) return;
      // Reject partial numbers, duplicate fields and any appended account data.
      char event[80];
      const int n=std::snprintf(event,sizeof event,"account gate kind=%d slotOk=%d focused=%d live=%d",
                                kind,ok,focused,live);
      if (n>0 && size_t(n)<sizeof event && line.substr(sizeof("macOS ")-1)==event)
        record("guest %s",event);
    } else if (line == "macOS extended app services enabled=0" || line == "macOS extended app services enabled=1") {
      record("guest extended app services enabled=%d", int(line.back() == '1'));
    } else if (line == "macOS idle pageout requested=0 enabled=0" ||
               line == "macOS idle pageout requested=1 enabled=0" ||
               line == "macOS idle pageout requested=1 enabled=1") {
      record("guest idle pageout requested=%d enabled=%d", field(line, " requested="), int(line.back() == '1'));
    } else if (line.starts_with("ikernel: guest ")) {
      auto pos = line.rfind(" pid ");
      if (pos != line.npos && line.find("): signal ", pos) != line.npos) {
        record("guest fault component=%s pid=%d signal=%d code=%d", component(line.substr(0, pos)),
               field(line.substr(pos), "pid "), field(line.substr(pos), "signal "), field(line.substr(pos), "code "));
      }
    } else if (line.starts_with("ikernel: pid ") && line.find(") exits, status 0x") != line.npos) {
      constexpr std::string_view marker = ") exits, status 0x";
      auto pos = line.find(marker);
      auto code = line.substr(pos + marker.size());
      unsigned status = 0;
      const auto parsed = std::from_chars(code.data(), code.data() + code.size(), status, 16);
      auto name = std::string_view(component(line.substr(0, pos)));
      if (parsed.ec == std::errc{} && parsed.ptr == code.data() + code.size() &&
          (account_component(name) || name == "WindowServer" || name == "iconservicesagent" || name == "GeneralSettings" ||
           name == "AboutExtension" || name == "DisplaysExt" || name == "WeChat" || name == "WeChatAppEx" ||
           name == "WeChatAppExHelper" || name == "WeChatAppExGPU" ||
           name == "WeChatAppExRenderer" || name == "WeChatAppExPlugin" ||
           name == "com.apple.WebKit.Networking" || name == "audiomxd" || name == "coreaudiod" || name == "com.apple.audio.SandboxHelper" ||
           name == "com.apple.WebKit.WebContent" || name == "com.apple.WebKit.GPU")) {
        record("guest exit component=%s pid=%d status=%u", name.data(), field(line, "pid "), status);
      }
    } else if (line.starts_with("ikernel: pid ") && line.find("ended without notice:") != line.npos) {
      // The reaper reports either CLD_EXITED or a host signal. A normal
      // exit can reach this path too. Parse only the final kernel suffix.
      constexpr std::string_view marker = ") ended without notice: ";
      const auto end = line.rfind(marker);
      const auto pos = line.rfind(", host ", end);
      const int pid = field(line, "pid ");
      if (end == line.npos || pos == line.npos || pid <= 0) return;
      auto reason = line.substr(end + marker.size());
      constexpr std::string_view signal = "host signal ", exited = "exit status ";
      const bool signaled = reason.starts_with(signal);
      if (!signaled && !reason.starts_with(exited)) return;
      reason.remove_prefix(signaled ? signal.size() : exited.size());
      unsigned value = 0;
      auto parsed = std::from_chars(reason.data(), reason.data() + reason.size(), value);
      if (parsed.ec != std::errc{} || parsed.ptr != reason.data() + reason.size()) return;
      const char* name = component(line.substr(0, pos));
      if (signaled && value && value <= 64)
        record("guest lost pid=%d signal=%u component=%s", pid, value, name);
      if (!signaled && value <= 255)
        record("guest reaped pid=%d exit=%u component=%s", pid, value, name);
    } else if (line.starts_with("exec /")) {
      auto end = line.find(": dyld ");
      if (end != line.npos) {
        auto name = component(line.substr(0, end));
        if (std::string_view(name) != "other") record("guest exec component=%s", name);
      }
    } else if (line.ends_with("/VTDecoderSandboxProfile.sb") &&
               (line.starts_with("macOS verified read-only job ") ||
                line.starts_with("macOS system job digest mismatch: "))) {
      record("video decoder profile verified=%d", int(line.starts_with("macOS verified")));
    } else if (line.starts_with("macOS launchd dispatch tid=")) {
      const int tid=field(line,"tid="), count=field(line," calls="), mach=field(line," mach=");
      const int number=field(line," number="), cpu=field(line," cpuUs=");
      const int low=field(line," processMinor="), high=field(line," processMajor=");
      if (tid>0 && (count==1 || (count>=65536 && count<=1048576 && !(count&(count-1)))) &&
          (mach==0 || mach==1) && number>=0 && number<1024 && cpu>=0 && low>=0 && high>=0)
        record("guest launchd tid=%d calls=%d mach=%d number=%d cpuUs=%d processMinor=%d processMajor=%d",
               tid,count,mach,number,cpu,low,high);
    } else if (line.starts_with("macOS GUI loss pid=")) {
      const int pid=field(line," pid="), requested=field(line," requested=");
      const int live=field(line," live="), measured=field(line," measured=");
      const int kib=field(line," KiB="), departing=field(line," departingKiB=");
      if (pid>1 && (requested==0 || requested==1) && live>0 && live<=512 &&
          measured>=0 && measured<=live && kib>0 && departing>=0 && departing<=kib)
        record("guest GUI loss pid=%d requested=%d live=%d measured=%d KiB=%d departingKiB=%d",
               pid,requested,live,measured,kib,departing);
    } else if (line.starts_with("macOS fault site pid=")) {
      // Reconstruct the same event for each fault. A second thread can
      // crash during teardown, before the original report has finished.
      const int pid=field(line," pid="), tid=field(line," tid=");
      const int sig=field(line," signal="), code=field(line," code=");
      const int text=field(line," text="), word=field(line," word=");
      const int caller=field(line," caller="), call=field(line," callWord=");
      auto valid=[](int kind,int index) {
        return (!kind && !index) || ((kind==1 || kind==2) && index>=0);
      };
      if (pid>1 && tid>0 && (sig==4 || sig==5 || sig==7 || sig==8 || sig==11) &&
          code>=0 && code<=255 && valid(text,word) && valid(caller,call)) {
        const bool extended = line.find(" addrClass=") != line.npos || line.find(" primary=") != line.npos;
        if (extended) {
          const int addr_class = field(line, " addrClass=");
          const int primary = field(line, " primary=");
          if (addr_class >= 0 && addr_class <= 8 && (primary == 0 || primary == 1))
            record("guest site pid=%d tid=%d signal=%d code=%d text=%d word=%d caller=%d callWord=%d addrClass=%d primary=%d",
                   pid,tid,sig,code,text,word,caller,call,addr_class,primary);
        } else {
          record("guest site pid=%d tid=%d signal=%d code=%d text=%d word=%d caller=%d callWord=%d",
                 pid,tid,sig,code,text,word,caller,call);
        }
      }
    } else if (line.starts_with("macOS progress stall guest=")) {
      const int pid=field(line," guest="), rate=field(line," minorPerSec=");
      if (pid>1 && rate>=128000 && rate%1000==0)
        record("guest stall pid=%d minorPerSec=%d",pid,rate);
    } else if (line.starts_with("macOS progress main guest=")) {
      const int pid=field(line," guest="), tick=field(line," tick="), seq=field(line," seq=");
      const int pending=field(line," pending="), mach=field(line," mach="), number=field(line," number=");
      const int attempts=field(line," attempts=");
      if (pid>1 && (tick==6 || tick==20 || tick==40) && seq>=0 &&
          (pending==0 || pending==1) && (mach==0 || mach==1) && number>=0 && number<1024 &&
          (seq || !(pending || mach || number)) && attempts>=0)
        record("guest main pid=%d tick=%d seq=%d pending=%d mach=%d number=%d attempts=%d",
               pid,tick,seq,pending,mach,number,attempts);
    } else if (line.starts_with("macOS progress checkpoint guest=")) {
      // Only bounded counters. Do not copy guest paths, register values or the input line.
      const int pid=field(line," guest="), tick=field(line," tick=");
      const int peak=field(line," peak="), high=field(line," high=");
      const int tcp=field(line," tcp="), reads=field(line," reads="), mach=field(line," mach=");
      const int options=field(line," tcpFail="), pending=field(line," pendingErr="), locks=field(line," lockFail=");
      if (pid>1 && (tick==6 || tick==20 || tick==40) && peak>=0 && peak<=6 &&
          (high==0 || (high==1 && peak>0)) && tcp>=0 && reads>=0 && mach>=0 &&
          options>=0 && pending>=0 && locks>=0)
        record("guest checkpoint pid=%d tick=%d peak=%d high=%d tcp=%d reads=%d mach=%d tcpFail=%d pendingErr=%d lockFail=%d",
               pid,tick,peak,high,tcp,reads,mach,options,pending,locks);
    } else if (line.starts_with("macOS spawn pressure pending page=")) {
      const int page=field(line," page="), live=field(line," live="), measured=field(line," measured=");
      const int kib=field(line," KiB="), pending=field(line," pendingKiB="), spare=field(line," surplusMiB=");
      if ((page==0 || page==1) && live>0 && live<=512 && measured>=0 && measured<=live && measured*5>=live*4 &&
          kib>=4096*1024 && pending>0 && pending<=live*320*1024 && spare>=0 && spare<640)
        record("guest launch pressure page=%d live=%d measured=%d KiB=%d pendingKiB=%d surplusMiB=%d",
               page,live,measured,kib,pending,spare);
    } else if (line.starts_with("macOS spawn pressure groups=")) {
      record("spawn groups=%d requested=%d empty=%d reaped=%d", field(line, "groups="),
             field(line, "requested="), field(line, "empty="), field(line, "reaped="));
    } else if (line.starts_with("macOS spawn pressure ") && line.find(" limit=") != line.npos) {
      const char* reason = line.starts_with("macOS spawn pressure slots ") ? "slots" :
                           line.starts_with("macOS spawn pressure task ") ? "task" :
                           line.starts_with("macOS spawn pressure fork ") ? "fork" : "other";
      record("spawn pressure count=%d limit=%d live=%d pending=%d exited=%d errno=%d reason=%s",
             field(line, "count="), field(line, "limit="), field(line, "live="),
             field(line, "pending="), field(line, "exited="), field(line, "errno="), reason);
    } else if (line.starts_with("macOS overflow pid=")) {
      const int pid=field(line," pid="), slot=field(line," slot="), forked=field(line," fork=");
      if (pid>1 && slot>=214 && slot<desktop_slots && unsigned(forked)<=1)
        record("guest overflow pid=%d slot=%d fork=%d",pid,slot,forked);
    } else if (line.starts_with("macOS host RAM tier totalMiB=")) {
      const int total=field(line," totalMiB="), ceiling=field(line," ceilingMiB=");
      const int extra=field(line," extraSlots=");
      // Preserve a mismatched tier for diagnosis. Never derive it from MemTotal.
      if (total>0 && total<=1048576 && ceiling>0 && ceiling<=16384 && unsigned(extra)<=128)
        record("guest ram tier totalMiB=%d ceilingMiB=%d extraSlots=%d",total,ceiling,extra);
    } else if (line.starts_with("macOS memory view physicalKiB=")) {
      const auto physical=field(line,"physicalKiB="), guest=field(line," guestKiB=");
      if (guest>0 && guest<=physical)
        record("memory view physicalKiB=%d guestKiB=%d",physical,guest);
    } else if (line.starts_with("macOS idle checks samples=")) {
      const int samples=field(line," samples="), idle=field(line," idle="), allowed=field(line," allowed=");
      const int drained=field(line," drained="), resident=field(line," resident=");
      if (samples<=100000000 && samples>=idle && idle>=allowed && allowed>=drained &&
          drained>=resident && resident>=0)
        record("guest idle checks samples=%d idle=%d allowed=%d drained=%d resident=%d",
               samples,idle,allowed,drained,resident);
    } else if (line.starts_with("macOS idle paging open=")) {
      const int open=field(line," open="), attempts=field(line," attempts=");
      const int kib=field(line," acceptedKiB="), failed=field(line," failed="), slow=field(line," slow=");
      if (unsigned(open)<=1 && attempts>=0 && attempts<=10000000 &&
          unsigned(failed)<=unsigned(attempts) && unsigned(slow)<=unsigned(attempts-failed) &&
          unsigned(kib)<=unsigned(attempts-failed)*64)
        record("guest idle paging open=%d attempts=%d acceptedKiB=%d failed=%d slow=%d",
               open,attempts,kib,failed,slow);
    } else if (line.starts_with("macOS cache trim active=")) {
      const int active=field(line," active="), paced=field(line," paced=");
      const int live=field(line," live="), measured=field(line," measured=");
      const int mem=field(line," privateMiB="), pending=field(line," pendingMiB=");
      const int avail=field(line," availMiB="), free=field(line," freeMiB="), advised=field(line," volatileKiB=");
      if (unsigned(active)<=1 && unsigned(paced)<=unsigned(active) && unsigned(live)<=desktop_slots &&
          unsigned(measured)<=unsigned(live) && unsigned(mem)<=1048576 && unsigned(pending)<=desktop_slots*320 &&
          unsigned(avail)<=1048576 && unsigned(free)<=unsigned(avail) && advised>=0)
        record("guest cache trim active=%d paced=%d live=%d measured=%d privateMiB=%d pendingMiB=%d availMiB=%d freeMiB=%d volatileKiB=%d",
               active,paced,live,measured,mem,pending,avail,free,advised);
    } else if (line.starts_with("macOS resident samples fresh=")) {
      const auto fresh=field(line," fresh="), reused=field(line," reused=");
      const auto missing=field(line," missing="), notices=field(line," notices=");
      if (fresh>=0 && fresh<=480 && reused>=0 && reused<=480 && missing>=0 && missing<=480 &&
          fresh+reused+missing<=480 && notices>=0 && notices<=fresh)
        record("guest resident samples fresh=%d reused=%d missing=%d notices=%d",fresh,reused,missing,notices);
    } else if (line.starts_with("macOS memory pressure note=")) {
      record("guest memory pressure=%d listeners=%d", field(line, "note="), field(line, "listeners="));
    } else if (line.starts_with("macOS host memory pressure recovered availMiB=")) {
      const int avail = field(line, " availMiB=");
      if (avail >= 0 && avail <= 1048576)
        record("guest memory pressure recovered availMiB=%d", avail);
    } else if (line.starts_with("macOS pte pressure level=")) {
      const int level = field(line, " level=");
      const int host = field(line, " hostPteMiB=");
      const int cap = field(line, " capMiB=");
      const int base = field(line, " baseMiB=");
      if (unsigned(level) <= 3 && host >= 0 && host <= 1048576 &&
          cap >= 0 && cap <= 1048576 && base >= 0 && base <= 1048576)
        record("guest pte level=%d hostMiB=%d capMiB=%d baseMiB=%d", level, host, cap, base);
    } else if (line.starts_with("macOS surface creates noRoom=")) {
      const int room=field(line," noRoom="), pool=field(line," noPool=");
      const int slot=field(line," noSlot="), client=field(line," noClient="), mapping=field(line," noMapping=");
      if (room>=0 && pool>=0 && slot>=0 && client>=0 && mapping>=0) {
#ifdef MINE_TRIAL_SURFACE_MIB
        record("surface trial capacityKiB=%d",surface_limit_kib);
#endif
        record("surface creates noRoom=%d noPool=%d noSlot=%d noClient=%d noMapping=%d",
               room,pool,slot,client,mapping);
      }
    } else if (line.starts_with("macOS surface pressure guestPid=")) {
      const int pid=field(line," guestPid="), sole=field(line," soleKiB="), active=field(line," activeKiB=");
      const int subscribed=field(line," subscribed="), warned=field(line," warned=");
      if (pid>1 && sole>=128*1024 && sole<=active && active<=surface_limit_kib &&
          unsigned(subscribed)<=1 && unsigned(warned)<=unsigned(subscribed) &&
          (!warned || active>=384*1024 || (sole>=224*1024 && sole>=active-active/4)))
        record("surface pressure pid=%d soleKiB=%d activeKiB=%d subscribed=%d warned=%d",
               pid,sole,active,subscribed,warned);
    } else if (line.starts_with("macOS surface owners slots=")) {
      const int slots=field(line," slots="), pid=field(line," guestPid="), top=field(line," topKiB=");
      const int sole=field(line," soleKiB="), shared=field(line," sharedKiB="), ports=field(line," portsKiB=");
      const int detached=field(line," detachedKiB="), retired=field(line," retiredKiB=");
      const int64_t total=int64_t(sole)+shared+ports+detached+retired;
      if (slots>0 && top>=0 && top<=sole && shared>=0 && ports>=0 && retired>=0 && detached>=0 &&
          total>0 && total<=surface_limit_kib && (!top || pid>1))
        record("surface pool slots=%d allocatedKiB=%d pid=%d topKiB=%d",
               slots,int(total),top ? pid : 0,top);
    } else if (line.starts_with("macOS GUI domain pid=")) {
      record("guest login anchored=%d delayed=%d", field(line, "anchored="),
             int(line.ends_with(" delayed=1")));
    } else if (line.starts_with("macOS subreaper errno=")) {
      const int error=field(line," errno=");
      if (error>=0 && error<4096) record("guest subreaper errno=%d",error);
    } else if (line.starts_with("macOS orphan reaped pid=")) {
      const int pid=field(line," pid="), host=field(line," host=");
      if (pid>1 && host>1) record("guest orphan reaped pid=%d host=%d",pid,host);
    } else if (line.starts_with("macOS child signal pid=")) {
      const int pid=field(line," pid="), code=field(line," code="), error=field(line," errno=");
      if (pid>1 && code>=1 && code<=7 && error>0 && error<256)
        record("guest child signal pid=%d code=%d errno=%d",pid,code,error);
    } else if (line.starts_with("macOS library pages pid=")) {
      const int pid=field(line," pid="), stage=field(line," stage=");
      const int size=field(line," sizeKiB="), same=field(line," sameKiB=");
      if (pid>1 && unsigned(stage)<=3 && size>=4096 && size<=262144 && size%16==0 &&
          same>=0 && same<=size && same%4==0 && (stage==3 || !same))
        record("guest library pid=%d stage=%d sizeKiB=%d sameKiB=%d",pid,stage,size,same);
    } else if (line.starts_with("macOS window queued pid=") ||
               line.starts_with("macOS window resumed pid=") ||
               line.starts_with("macOS window expired pid=")) {
      const int pid=field(line," pid=");
      if (pid<=1) return;
      if (line.starts_with("macOS window expired")) record("guest window expired pid=%d",pid);
      else if (line.starts_with("macOS window queued")) record("guest window queued pid=%d",pid);
      else {
        const int ms=field(line," waited_ms=");
        if (unsigned(ms)<14000) record("guest window resumed pid=%d waited_ms=%d",pid,ms);
      }
    } else if (line.starts_with("macOS launch deferred page=")) {
      const int page=field(line," page="), live=field(line," live="), measured=field(line," measured=");
      const int raw=field(line," KiB="), pending=field(line," pendingKiB="), spare=field(line," spareMiB=");
      const bool paced=field(line," paced=")==1;
      if (unsigned(page)<=1 && live>0 && live<=desktop_slots && measured>=0 && measured<=live &&
          (paced ? measured*5>=live*4 && raw>=(3072+20*(live-measured))*1024 : live>=(page ? 176 : 184)) &&
          raw>0 && pending>=0 && unsigned(spare)<=640)
        record("guest launch deferred page=%d live=%d measured=%d KiB=%d pendingKiB=%d spareMiB=%d%s",
               page,live,measured,raw,pending,spare,paced ? " paced=1" : "");
    } else if (line.starts_with("macOS family budget slotOk=")) {
      const int ok=field(line," slotOk="), focused=field(line," focused="), room=field(line," uiRoom=");
      const int raw=field(line," KiB="), pending=field(line," pendingKiB="), paired=field(line," paired=");
      if (unsigned(ok)<=1 && unsigned(focused)<=1 && unsigned(room)<=1 && raw>0 &&
          pending>=0 && unsigned(paired)<=unsigned(ok))
        record("guest family budget slotOk=%d focused=%d uiRoom=%d KiB=%d pendingKiB=%d paired=%d",
               ok,focused,room,raw,pending,paired);
    } else if (line.starts_with("macOS provider loan slotOk=")) {
      const int ok=field(line," slotOk="), focused=field(line," focused=");
      const int room=field(line," uiRoom="), budget=field(line," budget=");
      if (unsigned(ok)<=1 && unsigned(focused)<=1 && unsigned(room)<=1 && unsigned(budget)<=1)
        record("guest provider loan slotOk=%d focused=%d uiRoom=%d budget=%d",ok,focused,room,budget);
    } else if (line.starts_with("macOS web sample run=")) {
      const int run=field(line," run="), bin=field(line," interval="), origin=field(line," origin=");
      if (run>=1 && run<=15 && bin>=1 && bin<=24 && ((origin>=2 && origin<=4) || origin==8))
        record("guest web sample run=%d interval=%d origin=%d",run,bin,origin);
    } else if (line.starts_with("macOS web flow run=")) {
      const int run=field(line," run="), bin=field(line," interval=");
      const int src=field(line," src="), dst=field(line," dst=");
      const int sent=field(line," queued="), taken=field(line," taken=");
      if (run>=1 && run<=15 && bin>=1 && bin<=24 && unsigned(src)<=12 && unsigned(dst)<=12 &&
          unsigned(sent)<=65535 && unsigned(taken)<=65535 && (sent || taken))
        record("guest web flow run=%d interval=%d src=%d dst=%d queued=%d taken=%d",
               run,bin,src,dst,sent,taken);
    } else if (line.starts_with("macOS queued agent kind=")) {
      const int kind=field(line," kind="), work=field(line," work="), age=field(line," ageMs=");
      const int ok=field(line," slotOk="), raw=field(line," KiB="), pending=field(line," pendingKiB=");
      const int loaded=line.find(" loadedMiB=")==line.npos ? 0 : field(line," loadedMiB=");
      if (unsigned(loaded)>64 || (loaded && (!ok || !work))) return;
      if (kind>=3 && kind<=6 && unsigned(work)<=1 && unsigned(age)<=3600000 &&
          unsigned(ok)<=1 && raw>0 && unsigned(pending)<=desktop_slots*320*1024) {
        if (loaded)
          record("guest queued agent kind=%d work=%d ageMs=%d slotOk=%d KiB=%d pendingKiB=%d loadedMiB=%d",
                 kind,work,age,ok,raw,pending,loaded);
        else
          record("guest queued agent kind=%d work=%d ageMs=%d slotOk=%d KiB=%d pendingKiB=%d",
                 kind,work,age,ok,raw,pending);
      }
    } else if (line.starts_with("macOS UI service kind=")) {
      const int kind=field(line," kind="), ok=field(line," slotOk="), denied=field(line," denied=");
      const int bound=field(line," bound="), live=field(line," live="), measured=field(line," measured=");
      const int spare=field(line," spareMiB=");
      if (kind>=1 && kind<=14 && unsigned(ok)<=1 && unsigned(bound)<=1 && denied>=0 &&
          (ok || denied) && live>0 && live<=desktop_slots && measured>=0 && measured<=live && unsigned(spare)<=640)
        record("guest ui kind=%d slotOk=%d denied=%d bound=%d live=%d measured=%d spareMiB=%d",
               kind,ok,denied,bound,live,measured,spare);
    } else if (line.starts_with("macOS socket dependency sources=") ||
               line.starts_with("macOS socket child spawn parent=")) {
      const int ok=field(line," slotOk="), live=field(line," live=");
      const int measured=field(line," measured="), spare=field(line," spareMiB=");
      if (unsigned(ok)<=1 && live>0 && live<=desktop_slots && measured>=0 && measured<=live && unsigned(spare)<=640) {
        record("guest socket child=%d slotOk=%d live=%d measured=%d spareMiB=%d",
               int(line.starts_with("macOS socket child ")),ok,live,measured,spare);
        const int source=field(line," sources="), resumed=field(line," resumed=");
        const int free=field(line," vacancies="), pending=field(line," pendingKiB=");
        if (line.starts_with("macOS socket dependency ") && unsigned(source)<=6 &&
            (source&3)!=3 && unsigned(resumed)<=1 && (!resumed || source==4) &&
            unsigned(free)<=159 && unsigned(pending)<=unsigned(live)*320*1024)
          record("guest socket demand=%d resumed=%d vacancies=%d pendingKiB=%d slotOk=%d",
                 source,resumed,free,pending,ok);
      }
    } else if (line.starts_with("macOS proxy delay pid=")) {
      const int pid=field(line," pid="),host=field(line," host="),step=field(line," step=");
      const int holds=field(line," holds="),ms=field(line," ms=");
      if (pid>1 && host>1 && step>=1 && step<=5 && unsigned(holds)<=255 && ms>=3000)
        record("guest proxy pid=%d host=%d step=%d holds=%d ms=%d",pid,host,step,holds,ms);
    } else if (line.starts_with("macOS budget gap pid=")) {
      const int pid=field(line," pid="), host=field(line," host=");
      const int code=field(line," code="), missing=field(line," missing=");
      if (pid>0 && host>=0 && code>=1 && code<=6 && (code==1)==(host==0) &&
          missing>0 && missing<=desktop_slots)
        record("guest budget gap pid=%d host=%d code=%d missing=%d",pid,host,code,missing);
    } else if (line.starts_with("macOS background cohort memory live=")) {
      record("guest budget live=%d measured=%d estimatedKiB=%d reserveMiB=%d",
             field(line, "live="), field(line, "measured="), field(line, "KiB="), field(line, "reserveMiB="));
    } else if (line.starts_with("macOS WebContent request id=")) {
      const int id=field(line," id="), age=field(line," ageMs=");
      const int reserve=field(line," reserveMiB="), recent=field(line," recent=");
      if (id>0 && age>=0 && unsigned(reserve)<=640 && unsigned(recent)<=1)
        record("web request id=%d ageMs=%d reserveMiB=%d recent=%d",id,age,reserve,recent);
    } else if (line.starts_with("macOS WebContent deferred id=")) {
      const int id=field(line," id=");
      if (id>0) record("web deferred id=%d",id);
    } else if (line.starts_with("macOS WebContent fork id=")) {
      const int id=field(line," id="), pid=field(line," pid=");
      if (id>0 && pid>1) record("web fork id=%d pid=%d",id,pid);
    } else if (line.starts_with("macOS WebContent enter pid=")) {
      const int pid=field(line," pid=");
      if (pid>1) record("web enter pid=%d",pid);
    } else if (line.starts_with("macOS WebContent cooldown pid=")) {
      record("web cooldown seconds=%d workerKiB=%d", field(line, "seconds="), field(line, "workerKiB="));
    } else if (line.starts_with("macOS WebContent recovery headroom live=")) {
      if (sample(headroom_at_)) record("web headroom shortKiB=%d", field(line, "shortKiB="));
    } else if (line.starts_with("macOS WebContent recovery fork lossMs=")) {
      const int elapsed=field(line, " lossMs=");
      if (elapsed>=20000 && elapsed<60000) record("web recovery fork lossMs=%d",elapsed);
    } else if (line.starts_with("macOS WebContent backlog hold ageMs=")) {
      if (sample(backlog_at_))
        record("web backlog hold ageMs=%d lossMs=%d", field(line, "ageMs="), field(line, "lossMs="));
    } else if (line.starts_with("macOS WebContent backlog release pid=")) {
      record("%s", "web backlog release");
    } else if (line.starts_with("macOS WebContent queue pid=")) {
      const int pid=field(line," pid="), depth=field(line," depth=");
      if (pid>1 && depth>0 && depth<=3) record("web queue pid=%d depth=%d",pid,depth);
    } else if (line.starts_with("macOS WebContent wait pid=")) {
      const int pid=field(line," pid="), code=field(line," code="), ms=field(line," ms=");
      const int workers=field(line," workers="), settled=field(line," settled=");
      const int live=field(line," live="), measured=field(line," measured="), reserve=field(line," reserveMiB=");
      const int total=field(line," totalKiB="), sum=field(line," sumKiB="), peak=field(line," peakKiB=");
      if (pid>1 && code>=1 && code<=8 && ms>=3000 && ms<10000 &&
          live<=512 && live>=workers && workers>=settled && settled>=0 &&
          live>=measured && measured>=settled && unsigned(reserve)<=640 &&
          total>=sum && sum>=peak && peak>=0)
        record("web wait pid=%d code=%d ms=%d workers=%d settled=%d live=%d measured=%d reserveMiB=%d totalKiB=%d sumKiB=%d peakKiB=%d",
               pid,code,ms,workers,settled,live,measured,reserve,total,sum,peak);
    } else if (line.starts_with("macOS WebContent proxy queued pid=")) {
      record("%s","web xpcproxy queued");
    } else if (line.starts_with("macOS WebContent proxy expired pid=")) {
      record("%s","web xpcproxy expired");
    } else if (line.starts_with("macOS WebContent proxy release pid=")) {
      const int wait=field(line," waited_ms=");
      if (unsigned(wait)<10000) record("web xpcproxy released waitMs=%d",wait);
    } else if (line.starts_with("macOS WebContent demand workers=")) {
      const int count=field(line," workers="), reserve=field(line," reserveMiB="), retry=field(line," retry=");
      if (count>=2 && count<196 && reserve>=128 && reserve<=640 && unsigned(retry)<=1)
        record("web demand workers=%d reserveMiB=%d retry=%d",count,reserve,retry);
    } else if (line.starts_with("macOS WebContent pair reserveMiB=")) {
      const int reserve=field(line," reserveMiB="), largest=field(line," largestKiB=");
      const int candidate=field(line," candidate=");
      if (unsigned(reserve)<=640 && largest>128*1024 && unsigned(candidate)<=1 &&
          (!candidate || largest<=reserve*1024))
        record("web pair reserveMiB=%d largestKiB=%d candidate=%d",reserve,largest,candidate);
    } else if (line.starts_with("macOS swap review live=")) {
      const int live=field(line," live="), measured=field(line," measured=");
      const int checked=field(line," checked="), sharing=field(line," sharing=");
      const int swap=field(line," swapKiB="), shared=field(line," sharedKiB=");
      if (live>0 && live<=desktop_slots && live>=measured && measured>=checked && checked>=sharing &&
          sharing>=0 && swap>=shared && shared>=0 && shared<=4096*sharing && bool(sharing)==bool(shared))
        record("guest swap live=%d measured=%d checked=%d sharing=%d swapKiB=%d sharedKiB=%d",
               live,measured,checked,sharing,swap,shared);
    } else if (line.starts_with("macOS WebContent swap candidate totalKiB=")) {
      const int total=field(line," totalKiB="), shared=field(line," sharedKiB="), used=field(line," usedKiB=");
      if (total>=shared && used>0 && used<=128*1024 && used<=shared/4)
        record("web swap candidate totalKiB=%d sharedKiB=%d usedKiB=%d",total,shared,used);
    } else if (line.starts_with("macOS WebContent accounting totalKiB=")) {
      const int total=field(line," totalKiB="), shared=field(line," sharedSwapKiB=");
      if (total>0 && shared>=0 && shared<=total)
        record("web accounting totalKiB=%d sharedSwapKiB=%d",total,shared);
    } else if (line.starts_with("macOS WebContent interactive focus=")) {
      const int focus=field(line," focus="), current=field(line," current=");
      const int fresh=field(line," new="), candidate=field(line," candidate=");
      if (unsigned(focus)<=1 && unsigned(current)<=1 && unsigned(fresh)<=1 &&
          unsigned(candidate)<=1 && (!candidate || (focus && current)))
        record("web interactive focus=%d current=%d new=%d candidate=%d",focus,current,fresh,candidate);
    } else if (line.starts_with("macOS WebContent workers live=")) {
      const int live=field(line,"live="), measured=field(line,"measured=");
      const int total=field(line,"sumKiB="), largest=field(line,"largestKiB=");
      const int gap=field(line,"residualKiB="), interval=field(line," interval=");
      if (interval>0 && live>=measured && measured>=0 && total>=largest && largest>=0 && gap>=0 &&
          (measured || !total) && (!gap || (live && measured==live)))
        record("web workers live=%d measured=%d sumKiB=%d largestKiB=%d residualKiB=%d interval=%d",
               live,measured,total,largest,gap,interval);
    } else if (line.starts_with("macOS WebContent overlap proxyEligible=")) {
      const int eligible = field(line, "proxyEligible=");
      const int nav = field(line, "navExcessKiB="), queue = field(line, "queueExcessKiB=");
      if ((eligible == 0 || eligible == 1) && nav >= queue && queue >= 0 && !(eligible && queue))
        record("web overlap xpcproxyEligible=%d navExcessKiB=%d queueExcessKiB=%d", eligible, nav, queue);
    } else if (line.starts_with("macOS WebContent burst live=")) {
      record("web pages=%d live=%d measured=%d estimatedKiB=%d room=%d delay=%d navigation=%d",
             field(line, "overlap="), field(line, "live="), field(line, "measured="), field(line, "KiB="),
             field(line, "room="), field(line, "delay="), field(line, "navigation="));
    } else if (line.starts_with("macOS background deferred requests=")) {
      record("guest deferred requests=%d room=%d", field(line, "requests="), field(line, "foregroundRoom="));
    } else if (line.starts_with("macOS memory sweep: freed ")) {
      record("guest mappings freed=%d live=%d complete=%d", field(line, "freed "),
             field(line, "live "), field(line, "complete "));
    } else if (line.starts_with("macOS fileports available=")) {
      record("guest fileports capacity=%d", field(line, "available="));
    } else if (line.starts_with("macOS desktop dock ")) {
      for (const auto* state : {"waiting", "window", "overlay", "custom", "requested", "failed", "accepted"})
        if (line.substr(sizeof("macOS desktop dock ") - 1) == state) record("desktop dock %s", state);
    } else if (line == "macOS workspace static backdrop not installed") {
      record("%s", "desktop backdrop install_failed");
    } else if (line == "macOS desktop WebKit warmup suppressed=0" ||
               line == "macOS desktop WebKit warmup suppressed=1") {
      record("desktop web warmup suppressed=%d", int(line.back() == '1'));
    } else if (line.starts_with("macOS PTY input method ready /Library/mine-desktop-backdrop")) {
      record("%s", "desktop backdrop ready");
    }
#ifndef NDEBUG
    else if (line.starts_with("macOS panel swap id=")) {
      record("swap id=%d surface=%d queued=%d event=%d present=%d release=%d held=%d copied=%d",
             field(line,"id="), field(line,"surface="), field(line,"queued="), field(line,"event="),
             field(line,"present="), field(line,"release="), field(line,"held="), field(line,"copied="));
    }
#endif
  }
};
}  // namespace mine::diagnostics
