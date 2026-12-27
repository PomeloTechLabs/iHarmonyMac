// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <string_view>
#include "mac_local_services.h"

namespace idroid::pane_dependency {
// The only directory policy for PID 1's System/Library/{LaunchAgents,LaunchDaemons}.
// Use the imported macOS jobs, including the separate system and Aqua instances
// of akd and cloudd. Apple's auth, cloud and commerce services retain their
// original endpoints, credentials and launch conditions. No synthetic replies.
inline bool omit_desktop_job(std::string_view file, bool daemon, bool local,
                             bool static_backdrop = false, bool apple_push = false,
                             bool extended = false) {
  if (file.size() <= 16 || !file.starts_with("com.apple.") || !file.ends_with(".plist")) return false;
  // Opt in to four jobs with startup or restart conditions on 26B131.
  // Keep APNs and remote sharing independent of these local clients.
  if (extended && (daemon ? (file == "com.apple.dasd-OSX.plist" ||
                             file == "com.apple.revisiond.plist" ||
                             file == "com.apple.mediaremoted.plist")
                          : file == "com.apple.notificationcenterui.plist")) return false;
  if (local) {
    // 26B131 on Pro S: IDS exits with status 1 during startup. launchd
    // retains the advertised endpoints and pending client handshakes even
    // on repeated startup failures. In the compact desktop, let clients
    // handle the absent service normally. The opt-in Apple services
    // profile retains the stock job for testing, with no synthetic replies.
    if (!daemon && !apple_push && file=="com.apple.identityservicesd.plist") return true;
    if ((daemon && firmware_updater(file)) || omit_container_idle_job(file, daemon)) return true;
    if (!daemon && discover(file)) return false;
  }
  // Keep the paired App Intents (linkd + siriactionsd), GameController
  // and GamePolicy providers, artwork and local media routing visible.
  // Their original launch events are intact. No extra login jobs here.
  // Exact names only. No persistent changes to either Data or System.
  static constexpr std::string_view jobs[] = {
    "controlcenter.PreloginSystemBannerRenderer", "AirPlayUIAgent",
    "CommCenter-osx", "BTServerAgent.le", "cloudpaird", "RapportUIAgent",
    "cmio.ContinuityCaptureAgent",
    "telephonyutilities.callservicesd", "sidecar-relay", "rapportd-user",
    "sharingd", "cmfsyncagent",
    "CallHistorySyncHelper", "chronod",
    // Keep CoreLocationAgent and Maps.mapssyncd available on demand.
    // Their stock 26B131 plists have neither RunAtLoad nor KeepAlive.
    "sociallayerd", "routined",
    "biomesyncd", "BiomeAgent", "ContextStoreAgent", "knowledge-agent",
    "suggestd", "triald", "replicatord", "Siri.agent",
    "amp.mediasharingd", "appplaceholdersyncd",
    "contacts.donation-agent", "corespeechd", "appleseed.seedusaged", "icdd", "mobiletimerd",
    "AMPDeviceDiscoveryAgent", "replayd",
    "liveactivitiesd", "milod", "inputanalyticsd", "duetexpertd",
    "notificationcenterui",
    "assistantd", "assistant_cdmd", "assistant_service", "speechmaintenanced",
    "siriknowledged", "siriinferenced", "sirittsd", "SiriTTSTrainingAgent",
    "intelligencecontextd", "intelligenceflowd", "intelligenceplatformd",
    "intelligencetasksd", "generativeexperiencesd", "visualintelligenced",
    "parsecd", "parsec-fbf", "analyticsagent", "itunescloudd", "amsondevicestoraged",
    "MTLAssetUpgraderD", "remindd",
    "accessibility.heard", "screensharing.agent", "screensharing.MessagesAgent",
    "screensharing.menuextra", "ptpcamerad",
    // The virtual desktop has no mobile hardware repair endpoint.
    "mobilerepaird",
    // No voice asset downloads in the compact desktop. Its asset agent
    // otherwise loops launching unsupported speech plug-ins at login.
    "accessibility.axassetsd"
  };
  // The foreground-only guest has no radio control, cameras, remote accessories
  // or background media/continuity endpoints. Keep both providers
  // of com.apple.coremedia.routingcontext.xpc visible for local audio.
  static constexpr std::string_view daemons[] = {
    "dasd-OSX", "nearbyd", "mediaremoted",
    "corespeechd.system", "cmio.registerassistantservice",
    "cmio.videodriverkithostextension", "cmio.uvcassistantextension", "cameracaptured",
    "appleh13camerad", "modelmanagerd", "nfcd", "uarpd", "uarpassetmanagerd",
    "accessoryupdaterd", "wallpaper.export", "modelcatalogd",
    "triald.system", "contextstored", "biomed", "ospredictiond", "coreduetd",
    "postfix.master", "postfix.newaliases", "nfsconf", "nfsd", "screensharing",
    "backupd", "backupd-helper", "corecaptured",
    "PerfPowerServices", "PerfPowerServicesExtended", "powerexperienced",
    "wifiFirmwareLoader", "accessoryaccessd", "appleh16camerad",
    // The host owns panel brightness. No Apple Neural Engine, SCSI
    // bus or hardware repair interface is exposed by this profile.
    "aned", "aneuserd", "scsid", "corebrightnessd", "corerepaird"
  };
  // Keep the lists grouped by purpose. Build their sorted views at
  // compile time so directory reads neither allocate nor rescan names.
  constexpr auto sorted = [](const auto& entries) {
    auto names = std::to_array(entries);
    std::sort(names.begin(), names.end());
    return names;
  };
  static constexpr auto agents = sorted(jobs);
  static constexpr auto services = sorted(daemons);
  // Standalone desktop trial. No LAN content distribution,
  // Apple remote devices, network shares or physical boot installer.
  // Keep system updates, trust, media routing and local DNS intact.
  static constexpr std::string_view optional[] = {
    "AssetCache.builtin", "AssetCacheLocatorService",
    "AssetCacheManagerService", "AssetCacheTetheratorService",
    "netbiosd", "smb.preferences", "remoted", "InstallerProgress",
    "bootinstalld", "analyticsd", "systemstats.analysis", "warmd",
    // No guest automount maps, BLE accessories or physical Apple
    // sensors. Power and thermal management stay with HarmonyOS.
    "autofsd", "automountd", "PowerUIAgent", "thermalmonitord",
    "icloud.searchpartyd",
    // The virtual display has no physical panel calibration endpoint.
    // The 26B131 RunAtLoad job faults at address zero on every startup.
    "iomfb_bics_daemon",
    // No physical APFS media or cloud telemetry on the local desktop.
    // Keep disk arbitration, StorageKit and cloud account jobs intact.
    "apfsd", "cloudtelemetryd"
  };
  static constexpr auto background = sorted(optional);
  auto name = file.substr(10, file.size() - 16);
  if (daemon) {
    // On 26B131 apsd has RunAtLoad and a KeepAlive path. Allow its
    // original plist only when explicitly testing guest Apple push.
    if (name == "apsd") return !apple_push;
    return (local && std::binary_search(background.begin(), background.end(), name)) ||
           std::binary_search(services.begin(), services.end(), name);
  }
  return (local && static_backdrop && name == "wallpaper") ||
         std::binary_search(agents.begin(), agents.end(), name);
}
}  // namespace idroid::pane_dependency
