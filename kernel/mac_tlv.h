// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_cxx.h"
#include "zone_sdk.h"
#include <algorithm>
#include <array>
#include <string_view>
#include <unistd.h>

namespace idroid::mac_tlv {
inline constexpr char standard[] = "/usr/lib/libSystem.B.dylib";
inline constexpr char runtime[] = "/Library/MineTLV/minetlv.dylib";
inline constexpr char callback_module[] = "@loader_path/minetlv_call.dylib";
inline constexpr char message_module[] = "@loader_path/notecall.dylib";
inline constexpr char objc[] = "/usr/lib/libobjc.A.dylib";
inline constexpr char method_runtime[] = "/Library/MineTLV/swapabi.dylib";
inline constexpr char notice_runtime[] = "/Library/MineTLV/noteabi.dylib";
inline constexpr char path_runtime[] = "/Library/MineTLV/pathabi.dylib";
inline constexpr char video_runtime[] = "/Library/MineTLV/vtabi.dylib";
inline constexpr char native_video_runtime[] = "/Library/MineTLV/vtnative.dylib";
inline constexpr char video_toolbox[] = "/System/Library/Frameworks/VideoToolbox.framework/Versions/A/VideoToolbox";
inline constexpr char video_create[] = "_VTDecompressionSessionCreate";
inline constexpr char audio_runtime[] = "/Library/MineTLV/auabi.dylib";
inline constexpr char audio_toolbox[] = "/System/Library/Frameworks/AudioToolbox.framework/Versions/A/AudioToolbox";
inline constexpr char audio_property[] = "_AudioUnitSetProperty";
inline constexpr char device_runtime[] = "/Library/MineTLV/caabi.dylib";
inline constexpr char core_audio[] = "/System/Library/Frameworks/CoreAudio.framework/Versions/A/CoreAudio";
inline constexpr char device_callback[] = "_AudioDeviceCreateIOProcID";
inline constexpr char network[] = "/System/Library/Frameworks/Network.framework/Versions/A/Network";
inline constexpr char path_update[] = "_nw_path_monitor_set_update_handler";
inline constexpr char path_cancel[] = "_nw_path_monitor_set_cancel_handler";
inline constexpr char path_interfaces[] = "_nw_path_enumerate_interfaces";
inline constexpr char connection_state[] = "_nw_connection_set_state_changed_handler";
inline constexpr char connection_path[] = "_nw_connection_set_path_changed_handler";
inline constexpr char connection_viability[] = "_nw_connection_set_viability_changed_handler";
inline constexpr char connection_better[] = "_nw_connection_set_better_path_available_handler";
inline constexpr char connection_send[] = "_nw_connection_send";
inline constexpr char connection_receive[] = "_nw_connection_receive";
inline constexpr char cf_runtime[] = "/Library/MineTLV/cfabi.dylib";
inline constexpr char core_foundation[] = "/System/Library/Frameworks/CoreFoundation.framework/Versions/A/CoreFoundation";
inline constexpr char source_create[] = "_CFRunLoopSourceCreate";
inline constexpr char observer_create[] = "_CFRunLoopObserverCreate";
inline constexpr char observer_handler[] = "_CFRunLoopObserverCreateWithHandler";
inline constexpr char loop_perform[] = "_CFRunLoopPerformBlock";
inline constexpr char observer_get[] = "_CFRunLoopObserverGetContext";
inline constexpr char timer_create[] = "_CFRunLoopTimerCreate";
inline constexpr char timer_handler[] = "_CFRunLoopTimerCreateWithHandler";
inline constexpr char timer_get[] = "_CFRunLoopTimerGetContext";
inline constexpr char source_get[] = "_CFRunLoopSourceGetContext";
inline constexpr char fd_create[] = "_CFFileDescriptorCreate";
inline constexpr char socket_create[] = "_CFSocketCreate";
inline constexpr char socket_native[] = "_CFSocketCreateWithNative";
inline constexpr char socket_bound[] = "_CFSocketCreateWithSocketSignature";
inline constexpr char socket_connected[] = "_CFSocketCreateConnectedToSocketSignature";
inline constexpr char mach_create[] = "_CFMachPortCreate";
inline constexpr char mach_with_port[] = "_CFMachPortCreateWithPort";
inline constexpr char mach_set_expiry[] = "_CFMachPortSetInvalidationCallBack";
inline constexpr char mach_get_expiry[] = "_CFMachPortGetInvalidationCallBack";
inline constexpr char foundation[] = "/System/Library/Frameworks/Foundation.framework/Versions/C/Foundation";
inline constexpr char appkit[] = "/System/Library/Frameworks/AppKit.framework/Versions/C/AppKit";
inline constexpr char appearance_class[] = "_OBJC_CLASS_$_NSAppearance";
inline constexpr char file_manager[] = "_OBJC_CLASS_$_NSFileManager";
inline constexpr char device_class[] = "_OBJC_CLASS_$_DCDevice";
inline constexpr char device_sdk[] = "/System/Library/Frameworks/DeviceCheck.framework/Versions/A/DeviceCheck";
inline constexpr char un_center_class[] = "_OBJC_CLASS_$_UNUserNotificationCenter";
inline constexpr char un_sdk[] = "/System/Library/Frameworks/UserNotifications.framework/Versions/A/UserNotifications";
inline constexpr char notice_center[] = "_OBJC_CLASS_$_NSNotificationCenter";
inline constexpr char array_class[] = "_OBJC_CLASS_$_NSArray";
inline constexpr char mutable_array_class[] = "_OBJC_CLASS_$_NSMutableArray";
inline constexpr char stack_block[] = "__NSConcreteStackBlock";
inline constexpr char global_block[] = "__NSConcreteGlobalBlock";
inline constexpr char message[] = "_objc_msgSend";
inline constexpr char direct_retain[] = "_objc_retain";
inline constexpr char direct_release[] = "_objc_release";
static_assert(sizeof(runtime) <= 32 && sizeof(method_runtime) <= 32 &&
              sizeof(notice_runtime) <= sizeof(method_runtime));
inline constexpr char set_imp[] = "_method_setImplementation";
inline constexpr char add_imp[] = "_class_addMethod";
inline constexpr char replace_imp[] = "_class_replaceMethod";
inline constexpr char retain_block[] = "_objc_retainBlock";
inline constexpr char block_copy[] = "__Block_copy";
inline constexpr char block_assign[] = "__Block_object_assign";
inline constexpr char symbol[] = "__tlv_atexit";
inline constexpr char symbol_lookup[] = "_dlsym";
inline constexpr char once[] = "_dispatch_once";
inline constexpr char once_f[] = "_dispatch_once_f";
inline constexpr char sync[] = "_dispatch_sync";
inline constexpr char sync_f[] = "_dispatch_sync_f";
inline constexpr char async_wait[] = "_dispatch_async_and_wait";
inline constexpr char async_wait_f[] = "_dispatch_async_and_wait_f";
inline constexpr char barrier_wait[] = "_dispatch_barrier_async_and_wait";
inline constexpr char barrier_wait_f[] = "_dispatch_barrier_async_and_wait_f";
inline constexpr char barrier_sync[] = "_dispatch_barrier_sync";
inline constexpr char barrier_sync_f[] = "_dispatch_barrier_sync_f";
inline constexpr char barrier_async[] = "_dispatch_barrier_async";
inline constexpr char barrier_async_f[] = "_dispatch_barrier_async_f";
inline constexpr char async_block[] = "_dispatch_async";
inline constexpr char group_block[] = "_dispatch_group_async";
inline constexpr char darwin_notify[] = "_notify_register_dispatch";
inline constexpr char group_notify[] = "_dispatch_group_notify";
inline constexpr char block_notify[] = "_dispatch_block_notify";
inline constexpr char block_create[] = "_dispatch_block_create";
inline constexpr char block_qos[] = "_dispatch_block_create_with_qos_class";
inline constexpr char block_perform[] = "_dispatch_block_perform";
inline constexpr char data_create[] = "_dispatch_data_create";
inline constexpr char data_apply[] = "_dispatch_data_apply";
inline constexpr char after_block[] = "_dispatch_after";
inline constexpr char async_f[] = "_dispatch_async_f";
inline constexpr char group_async_f[] = "_dispatch_group_async_f";
inline constexpr char group_notify_f[] = "_dispatch_group_notify_f";
inline constexpr char after_f[] = "_dispatch_after_f";
inline constexpr char apply_block[] = "_dispatch_apply";
inline constexpr char apply_f[] = "_dispatch_apply_f";
inline constexpr char source_event[] = "_dispatch_source_set_event_handler";
inline constexpr char source_cancel[] = "_dispatch_source_set_cancel_handler";
inline constexpr char source_registration[] = "_dispatch_source_set_registration_handler";
inline constexpr char source_event_f[] = "_dispatch_source_set_event_handler_f";
inline constexpr char source_cancel_f[] = "_dispatch_source_set_cancel_handler_f";
inline constexpr char source_registration_f[] = "_dispatch_source_set_registration_handler_f";
inline constexpr char set_finalizer[] = "_dispatch_set_finalizer_f";
inline constexpr char set_specific[] = "_dispatch_queue_set_specific";
inline constexpr char thread_create[] = "_pthread_create";
inline constexpr char key_create[] = "_pthread_key_create";
inline constexpr char atfork[] = "_pthread_atfork";
inline constexpr char add_image[] = "__dyld_register_func_for_add_image";
inline constexpr char remove_image[] = "__dyld_register_func_for_remove_image";
inline constexpr char zone_register[] = "_malloc_zone_register";
inline constexpr char zone_unregister[] = "_malloc_zone_unregister";
inline constexpr char zone_list[] = "_malloc_get_all_zones";
inline constexpr char zone_create[] = "_malloc_create_zone";
inline constexpr char zone_default[] = "_malloc_default_zone";
inline constexpr char zone_purgeable[] = "_malloc_default_purgeable_zone";
inline constexpr char zone_owner[] = "_malloc_zone_from_ptr";
// A plugin may receive a zone from the executable and import only a
// consumer. Route those exact SDK imports through the same translation.
template<class Match>
inline bool zone_api(const Match& matches) {
#define MATCH_ZONE(f,r,p,a) matches("_" #f) ||
  return ZONE_SDK(MATCH_ZONE)
         matches(zone_register) || matches(zone_unregister) || matches(zone_list) ||
         matches(zone_create) || matches(zone_default) || matches(zone_purgeable) ||
         matches(zone_owner) || matches("_malloc_destroy_zone") || matches("_malloc_set_zone_name");
#undef MATCH_ZONE
}
#undef ZONE_SDK

inline bool callbacks_requested(const char* const* env, unsigned uid, unsigned euid) {
  if (!env || uid != 501 || uid != euid) return false;
  for (; *env; ++env)
    if (!strncmp(*env, "MINE_CALLBACK_ABI=", 18)) return !strcmp(*env, "MINE_CALLBACK_ABI=arm64");
  return false;
}

inline bool requested(const char* path, const char* const* env, unsigned uid, unsigned euid) {
  if (!path || !env || uid != 501 || euid != uid) return false;
  for (; *env; ++env)
    if (!strncmp(*env, "MINE_TLV_ABI=", 13)) return !strcmp(*env, "MINE_TLV_ABI=arm64");
  return !strncmp(path, "/opt/homebrew/", 14) && !strstr(path, "/../");
}

// A library can receive the array, queue or notification center without
// importing its class.
// Only consider complete Foundation selectors supported by noteabi.
// The bridge still checks the receiver class and callback at dispatch time.
inline bool uses_foundation_callback(const unsigned char* text, int fd, uint64_t base,
                                uint64_t length, uint64_t header, bool stack) {
  using mac_cxx::word;
  if (!text || word(text+4) < 72 || (word(text+4)-72)%80 ||
      word(text+64) != (word(text+4)-72)/80 ||
      word(text+40) || word(text+44) || word(text+52) || word(text+48)>length) return false;
  // Match the callback selectors registered by guest/notification_runtime.m.
  // Sort once at compile time. Methods without arguments need no table scan.
  static constexpr std::string_view selectors[] = {
    "addOperationWithBlock:", "addObserverForName:object:queue:usingBlock:",
    "dataTaskWithRequest:completionHandler:", "dataTaskWithURL:completionHandler:",
    "enumerateObjectsUsingBlock:", "enumerateObjectsWithOptions:usingBlock:",
    "enumerateObjectsAtIndexes:options:usingBlock:", "indexOfObjectPassingTest:",
    "indexOfObjectWithOptions:passingTest:", "indexOfObjectAtIndexes:options:passingTest:",
    "indexesOfObjectsPassingTest:", "indexesOfObjectsWithOptions:passingTest:",
    "indexesOfObjectsAtIndexes:options:passingTest:",
    "enumerateKeysAndObjectsUsingBlock:", "enumerateKeysAndObjectsWithOptions:usingBlock:",
    "enumerateAttributesInRange:options:usingBlock:",
    "enumeratorAtURL:includingPropertiesForKeys:options:errorHandler:",
    "scheduledTimerWithTimeInterval:repeats:block:", "timerWithTimeInterval:repeats:block:",
    "setInterruptionHandler:", "setInvalidationHandler:", "remoteObjectProxyWithErrorHandler:",
    "synchronousRemoteObjectProxyWithErrorHandler:",
    "getFileProviderServicesForItemAtURL:completionHandler:", "generateTokenWithCompletionHandler:",
    "requestAuthorizationWithOptions:completionHandler:",
    "addNotificationRequest:withCompletionHandler:",
    "getDeliveredNotificationsWithCompletionHandler:", "getPendingNotificationRequestsWithCompletionHandler:",
    "getNotificationSettingsWithCompletionHandler:", "getNotificationCategoriesWithCompletionHandler:",
    "addGlobalMonitorForEventsMatchingMask:handler:",
    "addLocalMonitorForEventsMatchingMask:handler:",
    "enumerateWindowsWithOptions:usingBlock:", "performAsCurrentDrawingAppearance:",
    "openApplicationAtURL:configuration:completionHandler:", "openURL:configuration:completionHandler:",
    "openURLs:withApplicationAtURL:configuration:completionHandler:",
    "beginSheet:completionHandler:", "beginCriticalSheet:completionHandler:",
    "beginSheetModalForWindow:completionHandler:", "beginWithCompletionHandler:",
    "runAnimationGroup:", "runAnimationGroup:completionHandler:",
    "requestAccessForMediaType:completionHandler:", "loadValuesAsynchronouslyForKeys:completionHandler:",
    "finishWritingWithCompletionHandler:", "requestMediaDataWhenReadyOnQueue:usingBlock:",
    "getDomainsWithCompletionHandler:", "addDomain:completionHandler:", "removeDomain:completionHandler:",
    "removeAllDomainsWithCompletionHandler:", "requestAuthorizationForAccessLevel:handler:",
    "performChanges:completionHandler:", "getShareableContentWithCompletionHandler:",
    "getShareableContentExcludingDesktopWindows:onScreenWindowsOnly:completionHandler:"
  };
  static constexpr auto sorted = [] {
    auto table = std::to_array(selectors);
    std::sort(table.begin(), table.end());
    return table;
  }();
  for (uint32_t i=0; i<word(text+64); ++i) {
    const auto* s = text + 72 + 80*i;
    if (memcmp(s,"__objc_methname",16) || memcmp(s+16,"__TEXT",7)) continue;
    const uint32_t size = word(s+40), offset = word(s+48);
    if ((word(s+64)&255) != 2 || word(s+44) || size > (1u<<20) ||
        offset < header || offset > word(text+48) || size > word(text+48)-offset) return false;
    char buffer[2048], name[128];
    size_t used = 0;
    for (uint32_t pos=0; pos<size;) {
      const size_t n = size-pos < sizeof buffer ? size-pos : sizeof buffer;
      if (pread(fd,buffer,n,base+offset+pos) != ssize_t(n)) return false;
      for (size_t j=0; j<n; ++j) {
        if (buffer[j]) {
          if (used < sizeof name) name[used++] = buffer[j];
        } else {
          if (used && used < sizeof name) {
            const std::string_view selector{name, used};
            if (stack && (selector=="retain" || selector=="release" ||
                          selector=="copy" || selector=="copyWithZone:")) return true;
            if (selector=="remoteObjectProxy" || (selector.back()==':' &&
                std::binary_search(sorted.begin(), sorted.end(), selector))) return true;
          }
          used = 0;
        }
      }
      pos += n;
    }
    return false;
  }
  return false;
}

// The application is private, and its original file is read only. Require
// a two-level namespace and an exact SDK import. The TLV-only path also
// requires MH_HAS_TLV_DESCRIPTORS in the importing image. A dylib can
// own its TLS destructors even when its client never accesses TLS.
// The adjacent arm64e registration module links libSystem directly.
// Read the load commands and symbol tables just once even when a client
// needs callbacks from both libSystem and libobjc.
struct Dependencies {
  unsigned char* system = nullptr;
  unsigned char* methods = nullptr;
  bool notifications = false;
  unsigned char* sources = nullptr;
  unsigned char* monitor = nullptr;
  unsigned char* video = nullptr;
  unsigned char* audio = nullptr;
  unsigned char* audio_device = nullptr;
};
inline Dependencies dependencies(void* image, size_t bytes, int fd, uint64_t base, uint64_t length,
                                 bool tlv = true, bool callbacks = false, bool library = false,
                                 bool methods = false, bool notifications = false, bool sources = false,
                                 bool monitor = false, bool video = false, bool native_video = false,
                                 bool audio = false) {
  using mac_cxx::word;
  auto* p = static_cast<unsigned char*>(image);
  // The native entry point accepts the existing arm64e callback record
  // unchanged. Never let a native caller select a plain callback bridge.
  if (native_video && (!video || library || tlv || callbacks || methods ||
                       notifications || sources || monitor || audio)) return {};
  const auto expected = native_video ? mac_abi::Architecture::Arm64e : mac_abi::Architecture::Arm64;
  if (bytes > length || base > INT64_MAX || length > INT64_MAX - base ||
      !mac_abi::identify(p, bytes).matches(expected, !library) ||
      (word(p+24) & 0x80000080) != 0x80) return {};
  tlv = tlv && (word(p+24) & 0x800000);
  audio = audio && callbacks;
  if (!tlv && !callbacks && !methods && !sources && !monitor && !video) return {};
  const auto count = word(p+16), size = word(p+20);
  if (size > bytes - 32 || size > (1u << 22) || count > size / 8) return {};
  unsigned char *name = nullptr, *objc_name = nullptr, *cf_name = nullptr, *net_name = nullptr;
  unsigned char *vt_name = nullptr, *au_name = nullptr, *ca_name = nullptr;
  unsigned vt = 0, au = 0, ca = 0;
  unsigned char* symbols = nullptr;
  unsigned char* dyn = nullptr;
  const unsigned char* text = nullptr;
  unsigned ordinal = 0, system = 0, libobjc = 0, framework = 0, device = 0, un_fw = 0, core = 0, net = 0;
  unsigned appkit_fw = 0;
  size_t offset = 0;
  for (uint32_t i = 0; i < count; ++i) {
    if (size - offset < 8) return {};
    auto* cmd = p + 32 + offset;
    const auto n = word(cmd+4);
    if (n < 8 || n % 8 || n > size - offset) return {};
    switch (word(cmd)) {
      case 0x19:  // LC_SEGMENT_64
        if (notifications && n >= 72 && !memcmp(cmd+8,"__TEXT",7)) text = cmd;
        break;
      case 2:  // LC_SYMTAB
        if (symbols || n != 24) return {};
        symbols = cmd;
        break;
      case 11:  // LC_DYSYMTAB
        if (dyn || n != 80) return {};
        dyn = cmd;
        break;
      case 0xd: { // LC_ID_DYLIB
        // These two helpers must reach the original libSystem and libobjc
        // entry points. Routing either helper back through its own bridge
        // recurses on ordinary objects, including the first copied Block.
        if (n < 24) return {};
        const auto pos = word(cmd+8);
        if (pos < 24 || pos >= n || !memchr(cmd+pos,0,n-pos)) return {};
        const auto* id = reinterpret_cast<char*>(cmd+pos);
        if (library && (!strcmp(id,callback_module) || !strcmp(id,message_module))) return {};
        break;
      }
      case 0xc: case 0x80000018: case 0x8000001f: case 0x80000023: case 0x20: {
        if (n < 24 || ++ordinal > 253) return {};
        const auto pos = word(cmd+8);
        if (pos < 24 || pos >= n || !memchr(cmd+pos, 0, n-pos)) return {};
        const auto* path = reinterpret_cast<char*>(cmd+pos);
        if ((tlv || callbacks) && !strcmp(path, standard)) {
          if (word(cmd) != 0xc || name || n-pos < sizeof(runtime)) return {};
          name = cmd+pos;
          system = ordinal;
        } else if (methods && !strcmp(path, objc)) {
          if (word(cmd) != 0xc || objc_name || n-pos < sizeof(method_runtime)) return {};
          objc_name = cmd+pos;
          libobjc = ordinal;
        } else if (notifications && !strcmp(path, device_sdk)) {
          if (word(cmd)==0xc && !device) device=ordinal;
          else device=254;
        } else if (notifications && !strcmp(path, un_sdk)) {
          if ((word(cmd)==0xc || word(cmd)==0x80000018) && !un_fw) un_fw=ordinal;
          else un_fw=254;
        } else if (notifications && !strcmp(path, appkit)) {
          appkit_fw = word(cmd)==0xc && !appkit_fw ? ordinal : 254;
        } else if (notifications && !strcmp(path, foundation)) {
          if (word(cmd) != 0xc || framework) notifications = false;
          framework = ordinal;
        } else if (sources && !strcmp(path, core_foundation)) {
          if (word(cmd) != 0xc || cf_name || n-pos < sizeof(cf_runtime)) return {};
          cf_name = cmd+pos;
          core = ordinal;
        } else if (monitor && !strcmp(path, network)) {
          if (word(cmd) != 0xc || net_name || n-pos < sizeof(path_runtime)) return {};
          net_name = cmd+pos;
          net = ordinal;
        } else if (video && !strcmp(path, video_toolbox)) {
          if (word(cmd) != 0xc || vt_name ||
              n-pos < (native_video ? sizeof(native_video_runtime) : sizeof(video_runtime))) return {};
          vt_name = cmd+pos;
          vt = ordinal;
        } else if (audio && !strcmp(path, audio_toolbox)) {
          if (word(cmd) != 0xc || au_name || n-pos < sizeof(audio_runtime)) return {};
          au_name = cmd+pos;
          au = ordinal;
        } else if (audio && !strcmp(path, core_audio)) {
          if (word(cmd) != 0xc || ca_name || n-pos < sizeof(device_runtime)) return {};
          ca_name = cmd+pos;
          ca = ordinal;
        }
        break;
      }
    }
    offset += n;
  }
  if (offset != size || (!name && !objc_name && !cf_name && !net_name && !vt_name && !au_name && !ca_name) ||
      !symbols || !dyn) return {};
  const auto sym = word(symbols+8), total = word(symbols+12);
  const auto strings = word(symbols+16), strsize = word(symbols+20);
  const auto first = word(dyn+24), num = word(dyn+28);
  if (sym > length || total > (length-sym)/16 || strings > length || strsize > length-strings ||
      first > total || !num || num > total-first || num > 8192 || strsize < sizeof(symbol_lookup)) return {};
  // Only read undefined nlist_64 records and the string blocks they use.
  Dependencies found;
  const bool drawing=appkit_fw && appkit_fw<=253;
  notifications = notifications && (framework || drawing || (device && device<=253) || (un_fw && un_fw<=253)) && name && objc_name;
  bool receiver = false, send = false, block = false, stack = false, ownership = false;
  static_assert(sizeof(path_update) <= sizeof(remove_image) && sizeof(path_cancel) <= sizeof(remove_image));
  static_assert(sizeof(timer_handler) <= sizeof(remove_image) && sizeof(loop_perform) <= sizeof(remove_image));
  static_assert(sizeof(observer_handler) <= sizeof(remove_image));
  static_assert(sizeof(notice_center) <= sizeof(remove_image));
  static_assert(sizeof(un_center_class) <= sizeof(connection_better));
  unsigned char entries[1024], cache[1024];
  uint32_t start = 0, valid = 0;
  for (uint32_t i = 0; i < num; ++i) {
    if (!(i % 64)) {
      const ssize_t take = (num-i < 64 ? num-i : 64) * 16;
      if (pread(fd, entries, take, base+sym+16ull*(first+i)) != take) return {};
    }
    const auto* e = entries + (i % 64) * 16;
    if (e[4] != 1) continue;
    const bool sys = name && e[7] == system && (!found.system || (notifications && !stack));
    const bool imp = objc_name && e[7] == libobjc && (!found.methods || (notifications && (!send || !ownership)));
    const bool base_class = notifications && !receiver && framework && e[7] == framework;
    const bool sdk_class = notifications && !receiver && device && device<=253 && e[7]==device;
    const bool un_class = notifications && !receiver && un_fw && un_fw<=253 && e[7]==un_fw;
    const bool app_class = notifications && !receiver && drawing && e[7]==appkit_fw;
    const bool cf = cf_name && e[7] == core && !found.sources;
    const bool nw = net_name && e[7] == net && !found.monitor;
    const bool decode = vt_name && e[7] == vt && !found.video;
    const bool render = au_name && e[7] == au && !found.audio;
    const bool io = ca_name && e[7] == ca && !found.audio_device;
    if (!sys && !imp && !base_class && !sdk_class && !un_class && !app_class && !cf && !nw && !decode && !render && !io) continue;
    const uint32_t idx = word(e);
    if (idx > strsize-sizeof(symbol_lookup)) continue;
    constexpr auto longest = sizeof(connection_better);
    static_assert(longest >= sizeof(video_create) && longest >= sizeof(audio_property));
    static_assert(longest >= sizeof(device_callback));
    static_assert(longest >= sizeof(block_qos));
    static_assert(longest >= sizeof(socket_connected));
    static_assert(longest >= sizeof(mach_set_expiry) && longest >= sizeof(mach_get_expiry));
    static_assert(longest >= sizeof(source_registration_f) && longest >= sizeof(remove_image));
    static_assert(longest >= sizeof(connection_state) && longest >= sizeof(connection_viability));
    if (idx < start || uint64_t(idx-start)+longest > valid) {
      start = idx;
      valid = strsize-start < sizeof(cache) ? strsize-start : sizeof(cache);
      if (pread(fd, cache, valid, base+strings+start) != ssize_t(valid)) return {};
    }
    const auto matches = [&](const auto& exact) {
      return sizeof(exact) <= valid-(idx-start) && !memcmp(cache+(idx-start), exact, sizeof(exact));
    };
    if (decode && matches(video_create)) found.video = vt_name;
    if (render && matches(audio_property)) found.audio = au_name;
    if (io && matches(device_callback)) found.audio_device = ca_name;
    if (nw && (matches(path_update) || matches(path_cancel) || matches(connection_state) ||
               matches(connection_path) || matches(connection_viability) || matches(connection_better) ||
               matches(connection_send) || matches(connection_receive) || matches(path_interfaces)))
      found.monitor = net_name;
    if (cf && (matches(source_create) || matches(source_get) || matches(observer_create) ||
               matches(observer_handler) || matches(loop_perform) ||
               matches(fd_create) || matches(socket_create) || matches(socket_native) ||
               matches(socket_bound) || matches(socket_connected) ||
               matches(mach_create) || matches(mach_with_port) || matches(mach_set_expiry) || matches(mach_get_expiry) ||
               matches(observer_get) || matches(timer_create) || matches(timer_get) || matches(timer_handler))) found.sources = cf_name;
    if (sys && ((tlv && matches(symbol)) || (callbacks && (matches(symbol_lookup) || matches(block_copy) ||
        matches(block_assign) || matches(once) || matches(once_f) ||
        matches(sync) || matches(sync_f) || matches(async_block) || matches(group_block) ||
        matches(async_wait) || matches(async_wait_f) || matches(barrier_wait) || matches(barrier_wait_f) ||
        matches(block_notify) || matches(data_create) || matches(data_apply) ||
        matches(block_create) || matches(block_qos) || matches(block_perform) ||
        matches(barrier_sync) || matches(barrier_sync_f) || matches(barrier_async) || matches(barrier_async_f) ||
        matches(group_notify) || matches(darwin_notify) || matches(after_block) || matches(async_f) || matches(group_async_f) ||
        matches(group_notify_f) || matches(after_f) || matches(apply_block) || matches(apply_f) ||
        matches(source_event) || matches(source_cancel) || matches(source_registration) ||
        matches(source_event_f) || matches(source_cancel_f) || matches(source_registration_f) ||
        matches(set_finalizer) || matches(set_specific) ||
        matches(thread_create) || matches(key_create) || matches(atfork) ||
        (valid-unsigned(idx-start)>=8 && !memcmp(cache+(idx-start),"_malloc_",8) && zone_api(matches)) ||
        matches(add_image) || matches(remove_image))))) found.system = name;
    // A getter alone does not require a method replacement runtime.
    if (imp && (matches(set_imp) || matches(add_imp) || matches(replace_imp) || matches(retain_block)))
      found.methods = objc_name;
    if (notifications) {
      if (sys && matches(stack_block)) stack = block = true;
      if (sys && matches(global_block)) block = true;
      if (imp && matches(message)) send = true;
      if (imp && (matches(direct_retain) || matches(direct_release))) ownership = true;
      if (sdk_class && matches(device_class)) receiver = true;
      if (un_class && matches(un_center_class)) receiver = true;
      if (app_class && matches(appearance_class)) receiver = true;
      if (base_class && (matches(file_manager) || matches(notice_center) || matches(array_class) ||
                         matches(mutable_array_class))) receiver = true;
      // Compilers can fold retain/release into direct SDK calls even
      // without emitting a selector. Require the exact stack class import.
      if ((receiver && block && send) || (framework && stack && ownership)) {
        found.methods = objc_name; // noteabi also re-exports swapabi
        found.notifications = true;
        notifications = false;
      }
    }
    if (!notifications && (!name || found.system) && (!objc_name || found.methods) &&
        (!cf_name || found.sources) && (!net_name || found.monitor) && (!vt_name || found.video) &&
        (!au_name || found.audio) && (!ca_name || found.audio_device)) break;
  }
  if (notifications && (framework || drawing) && block && send && !receiver && text &&
      uses_foundation_callback(text,fd,base,length,32+size,stack)) {
    found.methods = objc_name;
    found.notifications = true;
  }
  return found;
}

inline bool select_native_video(void* image, size_t bytes, int fd, uint64_t base, uint64_t length) {
  const auto d = dependencies(image, bytes, fd, base, length, false, false, false,
                              false, false, false, false, true, true);
  if (!d.video) return false;
  memcpy(d.video, native_video_runtime, sizeof(native_video_runtime));
  return true;
}
}  // namespace idroid::mac_tlv
