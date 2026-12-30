// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <string_view>

namespace idroid::pane_dependency {
// Imported system volumes are replaced by the host. There is no firmware
// installer or reboot into a new system volume in this profile. Match only
// these launchd jobs, leaving MobileAsset and application updates intact.
constexpr bool firmware_updater(std::string_view file) {
  return file=="com.apple.mobile.softwareupdated.plist" ||
         file=="com.apple.softwareupdated.plist" ||
         file=="com.apple.suhelperd.plist";
}

// Standalone HarmonyOS container has no Apple NFC/FindMy/PTP
// hardware, enterprise MDM enrollment, Apple XProtect/ALF firewall, or
// Spotlight bulk indexing. Hide only these exact plists at readdir time so
// the imported system/data volumes stay untouched and ~800-950 MiB of idle
// PSS is reclaimed for user apps (WeChat, Safari, Office, etc.).
constexpr bool omit_container_idle_job(std::string_view file, bool daemon) {
  if (file.size() <= 16 || !file.starts_with("com.apple.") || !file.ends_with(".plist")) return false;
  file.remove_prefix(10);
  file.remove_suffix(6);
  if (daemon) {
    // Keep ManagedClient* (loginwindow auth mechanism) and
    // backgroundtaskmanagementd (macOS Login Items gate for /Library/LaunchAgents
    // like dev.mine.desktop.backdrop.plist). Keep biometrickitd too:
    // coreauthd looks it up for LocalAuthentication even without Touch ID.
    // Leave the original Mach service and hardware triggers to launchd.
    constexpr std::string_view skip_daemons[] = {
      "icloud.findmydeviced", "findmymac", "findmymacmessenger",
      "findmy.findmybeaconingd", "seld",
      "mdmclient.daemon",
      "devicemanagementclient.managedappsd",
      "devicemanagementclient.managedeventsd",
      "managedappdistributiond", "deviceconfigurationd",
      "symptomsd", "symptomsd-diag", "clocksyncd", "sysextd",
      "security.xprotectd", "XProtect.daemon.scan.startup",
      "XprotectFramework.PluginService", "alf.agent", "aslmanager",
      "diagnosticextensions.osx.spotlight.helper",
      "revisiond"
    };
    for (auto name : skip_daemons) if (file == name) return true;
    return false;
  }
  constexpr std::string_view skip_agents[] = {
    // Keep 26B131's dmd.agent visible. It is the only provider of
    // com.apple.dmd.policy, a lookup declared by Safari.
    "findmy.findmylocateagent", "dmd", "ManagedSettingsAgent",
    "assessmentagent", "apfsuseragent", "XProtect.agent.scan.startup",
    "metadata.mdbulkimport",
    "universalaccessd", "universalaccesscontrol",
    "sbd", "mdmclient.agent", "MENotificationAgent"
  };
  for (auto name : skip_agents) if (file == name) return true;
  return false;
}

// Compact 12 GB HarmonyOS tablet profile (10-14 GiB host RAM only).
// HongMeng HKIP caps system-wide MMU PageTables at ~2.7% of RAM (~320 MiB on
// 12 GB, ~150 MiB left for the entire macOS session). Hiding non-essential
// background telemetry, ML/Spotlight indexing, Photos/Store/Game/Bluetooth/P2P
// daemons saves ~35-45 processes (~45-55 MiB VmPTE) while keeping desktop,
// Finder, Dock, Safari, Wi-Fi, Audio, WeChat, and Apple Account sign-in intact.
constexpr bool omit_compact_12g_job(std::string_view file, bool daemon) {
  if (file.size() <= 16 || !file.starts_with("com.apple.") || !file.ends_with(".plist")) return false;
  file.remove_prefix(10);
  file.remove_suffix(6);
  if (daemon) {
    constexpr std::string_view skip_daemons[] = {
      "spindump", "SubmitDiagInfo", "tailspind", "powerdatad",
      "ecosystemanalyticsd", "audioanalyticsd", "wifianalyticsd", "wifivelocityd",
      "memory-maintenance", "deleted_helper",
      "locationd", "wifip2pd", "countryd", "BTServer.le", "accessoryd",
      "bridgeOSUpdateProxy", "cameraispd", "cameraispdarwinsimd",
      "liquiddetectiond", "griddatad", "lskdd", "oahd",
      "appstored", "installcoordinationd", "mobileassetd",
      "assetsubscriptiond", "fpassetmanagerd", "eligibilityd",
      "GameController.gamecontrollerd", "gamepolicyd",
      "GSSCred", "systemstatusd", "xpc.otherbsd", "otherbsd",
      "contextstored", "remotemanagementd",
      "watchdogd", "endpointsecurity.endpointsecurityd", "cryptexd", "security.cryptexd",
      "WiFiCloudAssets", "wifi.WiFiCloudAssets",
      "metadata.mds", "metadata.mds.index", "metadata.mds.index.readonly",
      "metadata.mds.scan", "metadata.mds.spindump",
      "perfpowermetricd", "PerfPowerTelemetryClient",
      "ctkd", "CryptoTokenKit.ahp", "adid", "fairplayd", "fairplaydeviceidentityd",
      "AppSSODaemon", "AppSSOAgent.login", "carboncore.csnameddata",
      "sbd", "SetStoreUpdateService", "NetAuthSysAgent", "languageassetd"
    };
    for (auto name : skip_daemons) if (file == name) return true;
    return false;
  }
  constexpr std::string_view skip_agents[] = {
    "spindump_agent", "ScreenTimeAgent", "ScreenTimeSettingsAgent",
    "UsageTrackingAgent", "FamilyControlsAgent",
    "diagnosticextensionsd", "diagnosticspushd", "dprivacyd", "metrickitd",
    "feedbackd", "betaenrollmentagent", "RemoteManagementAgent", "DeviceConfigurationAgent",
    "photolibraryd", "cloudphotod", "photoanalysisd",
    "corespotlightd", "spotlightknowledged", "spotlightknowledged.updater",
    "textunderstandingd", "assistantd", "intelligenceplatformd",
    "knowledgeconstructiond", "proactived", "sensingpredictd",
    "mlhostd", "mlruntimed", "privatecloudcomputed",
    "GenerativeFunctions.agentstored", "ModelCatalogAgent", "imageplaygroundd",
    "siriactionsd", "siriappintentsd", "linkd",
    "bluetoothuserd", "bluetoothUIServer",
    "GameController.gamecontrolleragentd", "GamePolicyAgent", "gamed",
    "WiFiCloudAssets", "wifi.WiFiCloudAssets",
    "SpacesTouchBarAgent", "controlstrip", "TMHelperAgent",
    "usbnotificationagent", "midiserver", "rcd",
    "remindd", "donotdisturbd", "calaccessd", "mobiletimerd",
    "coreservices.useractivityd", "usernotificationsd",
    "syncdefaultsd", "bird",
    "appstoreagent", "appstorecomponentsd", "storekitagent", "storelegacy",
    "backgroundassets.user", "jetpackassetd",
    "peopled", "stickersd", "tipsd", "weatherd", "newsd", "watchlistd",
    "homeenergyd", "financed", "passd", "bookdatastored", "voicebankingd",
    "asktod", "callverificationd", "facetimemessagestored", "imtransferagent",
    "email.maild", "Maps.mapssyncd", "Maps.pushdaemon",
    "AddressBook.SourceSync", "geoanalyticsd",
    "AMPArtworkAgent", "intelligentroutingd",
    "iCloudNotificationAgent", "iCloudUserNotifications",
    "icloudmailagent", "icloudwebd", "familynotificationd",
    "managedappdistributionagent", "mbproximityhelper", "companiond",
    "businessservicesd", "ciphermld", "cksharingmanagementd",
    "dataaccess.dataaccessd", "ensemble", "ndoagent", "seserviced",
    "swtransparencyd", "timezoneupdates.tznotify", "toolkitd",
    "SSInvitationAgent", "FeatureAccessAgent", "avatarsd",
    "languageassetd", "locationaccessstored",
    "xpc.otherbsd", "diagnostics_agent", "SoftwareUpdateNotificationManager",
    "ReportCrash", "CrashReporterSupportHelper", "askpermissiond",
    "familycircled", "transparencyd", "FolderActionsDispatcher",
    "helpd", "CoreLocationAgent", "quicklook.ThumbnailsAgent",
    "quicklook.ui.helper", "IMDPersistenceAgent",
    "SiriNCService", "siri.launcher", "Siri", "SiriUI", "ScriptMenuApp",
    "ctkd", "CryptoTokenKit.ahp.agent", "carboncore.csnameddata",
    "mbbackgrounduseragent", "pbs", "systemsettingsagent",
    "NetAuthSysAgent", "sbd", "SetStoreUpdateService"
  };
  for (auto name : skip_agents) if (file == name) return true;
  return false;
}

// Conservative 16 GB HarmonyOS foldable/laptop profile (14-20 GiB host RAM).
// Hides non-hardware, telemetry, Siri/ML, Spotlight indexing, idle sync/notification
// agents, and container-broken crash-loop jobs to save ~45-55 boot processes
// (~550-750 MiB MemAvailable) so login completes reliably even when HarmonyOS PC
// background apps leave ~2 GiB free, while preserving full PC desktop services
// (clipboard pbs, System Settings, App Store, Apple Account, FileProvider,
// QuickLook, Safari, Wi-Fi, Audio, WeChat).
constexpr bool omit_compact_16g_job(std::string_view file, bool daemon) {
  if (file.size() <= 16 || !file.starts_with("com.apple.") || !file.ends_with(".plist")) return false;
  file.remove_prefix(10);
  file.remove_suffix(6);
  if (daemon) {
    constexpr std::string_view skip_daemons[] = {
      "spindump", "SubmitDiagInfo", "tailspind", "powerdatad",
      "ecosystemanalyticsd", "audioanalyticsd", "wifianalyticsd", "wifivelocityd",
      "perfpowermetricd", "PerfPowerTelemetryClient", "watchdogd",
      "memory-maintenance", "deleted_helper",
      "locationd", "wifip2pd", "countryd", "BTServer.le", "accessoryd",
      "bridgeOSUpdateProxy", "cameraispd", "cameraispdarwinsimd",
      "liquiddetectiond", "griddatad", "lskdd", "oahd",
      "GameController.gamecontrollerd", "gamepolicyd",
      "GSSCred", "systemstatusd", "xpc.otherbsd", "otherbsd",
      "contextstored", "remotemanagementd",
      "endpointsecurity.endpointsecurityd",
      "cryptexd", "security.cryptexd",
      "WiFiCloudAssets", "wifi.WiFiCloudAssets", "languageassetd",
      "metadata.mds", "metadata.mds.index", "metadata.mds.index.readonly",
      "metadata.mds.scan", "metadata.mds.spindump"
    };
    for (auto name : skip_daemons) if (file == name) return true;
    return false;
  }
  constexpr std::string_view skip_agents[] = {
    "spindump_agent", "diagnostics_agent", "diagnosticextensionsd", "diagnosticspushd",
    "dprivacyd", "metrickitd", "feedbackd", "betaenrollmentagent",
    "ReportCrash", "CrashReporterSupportHelper",
    "ScreenTimeAgent", "ScreenTimeSettingsAgent", "UsageTrackingAgent", "FamilyControlsAgent",
    "RemoteManagementAgent", "DeviceConfigurationAgent", "SoftwareUpdateNotificationManager",
    "bluetoothuserd", "bluetoothUIServer",
    "SpacesTouchBarAgent", "controlstrip", "TMHelperAgent",
    "usbnotificationagent", "midiserver", "rcd",
    "GameController.gamecontrolleragentd", "GamePolicyAgent", "gamed",
    "WiFiCloudAssets", "wifi.WiFiCloudAssets",
    "mbproximityhelper", "companiond",
    "photolibraryd", "cloudphotod", "photoanalysisd",
    "corespotlightd", "spotlightknowledged", "spotlightknowledged.updater",
    "textunderstandingd", "assistantd", "intelligenceplatformd",
    "knowledgeconstructiond", "proactived", "sensingpredictd",
    "mlhostd", "mlruntimed", "privatecloudcomputed",
    "GenerativeFunctions.agentstored", "ModelCatalogAgent", "imageplaygroundd",
    "siriactionsd", "siriappintentsd", "SiriNCService", "siri.launcher", "Siri", "SiriUI",
    "linkd", "ciphermld", "intelligentroutingd",
    "remindd", "donotdisturbd", "calaccessd", "mobiletimerd",
    "coreservices.useractivityd", "usernotificationsd",
    "syncdefaultsd", "bird",
    "backgroundassets.user", "jetpackassetd",
    "tipsd", "weatherd", "newsd", "watchlistd",
    "homeenergyd", "financed", "passd", "bookdatastored", "voicebankingd",
    "stickersd", "peopled", "asktod", "callverificationd",
    "facetimemessagestored", "imtransferagent",
    "email.maild", "Maps.mapssyncd", "Maps.pushdaemon",
    "AddressBook.SourceSync", "geoanalyticsd", "AMPArtworkAgent",
    "businessservicesd", "cksharingmanagementd", "dataaccess.dataaccessd",
    "ensemble", "ndoagent", "seserviced",
    "swtransparencyd", "timezoneupdates.tznotify", "toolkitd",
    "SSInvitationAgent", "FeatureAccessAgent", "avatarsd",
    "languageassetd", "locationaccessstored", "xpc.otherbsd",
    "FolderActionsDispatcher", "helpd", "CoreLocationAgent", "IMDPersistenceAgent",
    "familycircled", "askpermissiond", "transparencyd",
    "familynotificationd", "iCloudNotificationAgent", "iCloudUserNotifications",
    "icloudmailagent", "icloudwebd", "managedappdistributionagent"
  };
  for (auto name : skip_agents) if (file == name) return true;
  return false;
}

// A job label is not necessarily a Mach service. Match only advertised
// client interfaces on 26B131, never APS delegates or cache maintenance.
// Discovery and scheduling use the same catalog. launchd retains the
// original plist, conditions, launch policy, credentials and retry clock.
enum Service : unsigned {
  Unknown, Cache, Manager, Messages, Cloud, MediaAccounts,
  Calendar, Reminders, Timers, Notifications, Focus, Activity,
  Contacts, Translation, ServicesMenu, Recents, AddressBook, Help,
  Thumbnails, SafariPlatform, AuthenticationAgent, StorageKit, CommunicationTrust,
  SetStoreUpdate, SpotlightIndex, DeviceCheck, ContentLinks, AdPrivacy, GeoUser, NamedData, Sysmond, MapsSync,
  ChessPolicy, ChessGame, CallHistory, GeoAnalytics, Count
};
struct Agent {
  std::string_view label;
  bool restore;
  std::string_view endpoints[5];
};
inline constexpr Agent catalog[Count] = {
  {},
  {"com.apple.cache_delete", false, {"com.apple.cache_delete", "com.apple.cache_delete.public"}},
  {"com.apple.StorageManagement.Service", false, {"com.apple.StorageManagement.Service"}},
  {"com.apple.StorageManagement.MessagesHelper", false, {"com.apple.StorageManagement.MessagesHelper"}},
  {"com.apple.StorageManagement.CloudStorageHelper", false, {"com.apple.StorageManagement.CloudStorageHelper"}},
  {"com.apple.amsaccountsd", false, {"com.apple.xpc.amsaccountsd", "com.apple.amsprivateidentifiers"}},
  {"com.apple.calaccessd", true, {"com.apple.CalendarAgent", "com.apple.calaccessd.xpc",
                                  "com.apple.CalendarExtensionSupport"}},
  {"com.apple.remindd", true, {"com.apple.remindd", "com.apple.remindd.userInteractive"}},
  {"com.apple.mobiletimerd", true, {"com.apple.MobileTimer.timerserver", "com.apple.MobileTimer.alarmserver",
                                    "com.apple.MobileTimer.stopwatchserver", "com.apple.MobileTimer.sessionserver",
                                    "com.apple.alarmkitservices"}},
  {"com.apple.usernotificationsd", true, {"com.apple.usernotifications.listener",
      "com.apple.usernotifications.coreservice", "com.apple.usernotifications.event-service.launching",
      "com.apple.usernotifications.subscriber-service.launching", "com.apple.usernotifications.settings-vendor"}},
  {"com.apple.donotdisturbd", true, {"com.apple.donotdisturb.service",
      "com.apple.donotdisturb.availability.service", "com.apple.donotdisturb.appconfiguration.service"}},
  {"com.apple.coreservices.useractivityd", true, {"com.apple.coreservices.lsuseractivitymanager.xpc",
      "com.apple.coreservices.lsuseractivityadministration.xpc"}},
  {"com.apple.contactsd", false, {"com.apple.contactsd.persistence", "com.apple.contactsd.support",
      "com.apple.AddressBook.ContactsAccountsService"}},
  {"com.apple.translationd", false, {"com.apple.translation.text", "com.apple.translationd"}},
  {"com.apple.pbs", false, {"com.apple.pbs.fetch_services"}},
  {"com.apple.recentsd", false, {"com.apple.corerecents.recentsd"}},
  {"com.apple.AddressBook.abd", false, {"com.apple.AddressBook.abd"}},
  {"com.apple.helpd", false, {"com.apple.helpd"}},
  {"com.apple.quicklook.ThumbnailsAgent", false, {"com.apple.quicklook.ThumbnailsAgent"}},
  // A per-client XPC helper. launchd instantiates it in the caller's PID
  // domain, never load it as a global agent or prewarm it at login.
  {"com.apple.SafariPlatformSupport.Helper", false, {"com.apple.SafariPlatformSupport.Helper"}},
  // Original user-domain agent. Do not include the system daemon,
  // its mechanisms, or change the evaluation of any request.
  {"com.apple.CoreAuthentication.agent", false, {"com.apple.CoreAuthentication.agent",
      "com.apple.CoreAuthentication.agent.libxpc", "com.apple.LocalAuthentication.ap2"}},
  {"com.apple.storagekitd", false, {"com.apple.storagekitd", "com.apple.storagekitd.dm"}},
  // Calendar blocks during launch on this user agent. Only the original
  // client service can sponsor it, never the analysis-history endpoint.
  {"com.apple.communicationtrustd", false, {"com.apple.communicationtrustd.service"}},
  // CascadeSets.framework supplies a separate XPC instance per caller.
  {"com.apple.SetStoreUpdateService", false, {"com.apple.SetStoreUpdateService"}},
  // Already in the image. Restrict sponsorship to indexing requests,
  // not searches, cache maintenance or MobileAsset traffic.
  {"com.apple.corespotlightd", false, {"com.apple.spotlight.IndexAgent"}},
  // Existing Aqua provider. Only observe requests to its public Mach port.
  {"com.apple.devicecheckd", false, {"com.apple.devicecheckd"}},
  // Existing 26B131 jobs only. Never sponsor pushes, analytics, or
  // background cache work. These requests still go to Apple's daemons.
  {"com.apple.synapse.contentlinkingd", false, {"com.apple.synapse.DocumentWorkflowsService",
      "com.apple.synapse.add-link-context-service", "com.apple.synapse.backlink-service",
      "com.apple.synapse.link-context-service"}},
  {"com.apple.ap.adprivacyd", false, {"com.apple.ap.adprivacyd.idmanager",
      "com.apple.ap.adprivacyd.attribution", "com.apple.ap.adprivacyd.opt-out"}},
  {"com.apple.geod", false, {"com.apple.geod"}},
  // CarbonCore publishes an implicit user-domain XPC endpoint.
  {"com.apple.carboncore.csnameddata", false, {"com.apple.carboncore.csnameddata"}},
  // Existing system job. Only budget a queued request from Activity Monitor.
  {"com.apple.sysmond", false, {"com.apple.sysmond"}},
  // Only the four Maps client interfaces, never the APS delegate.
  {"com.apple.Maps.mapssyncd", false, {"com.apple.Maps.MapsSync.cache",
      "com.apple.Maps.MapsSync.service", "com.apple.Maps.MapsSync.store",
      "com.apple.Maps.MapsSync.xpc"}},
  // Existing Aqua clients only. No Game Center push, notifications, call
  // control, camera or history sync endpoints are included.
  {"com.apple.GamePolicyAgent", false, {"com.apple.GamePolicyAgent.daemon"}},
  {"com.apple.gamed", false, {"com.apple.gamed"}},
  {"com.apple.CallHistoryPluginHelper", false, {"com.apple.CallHistoryPluginHelper"}},
  {"com.apple.geoanalyticsd", false, {"com.apple.geoanalyticsd"}}
};
constexpr bool game_or_call(Service kind) {
  return kind==ChessPolicy || kind==ChessGame || kind==CallHistory;
}
constexpr bool user_provider(Service kind) {
  return kind==ContentLinks || kind==AdPrivacy || kind==GeoUser || kind==MapsSync || kind==GeoAnalytics || game_or_call(kind);
}
constexpr bool queued_provider(Service kind) {
  return kind==Sysmond || user_provider(kind);
}
constexpr bool discover(std::string_view file) {
  if (!file.ends_with(".plist")) return false;
  file.remove_suffix(6);
  for (const auto& agent : catalog)
    if (agent.restore && agent.label==file) return true;
  return false;
}
constexpr bool app_service(Service kind) { return kind>=MediaAccounts && kind<Count && kind!=StorageKit; }
constexpr bool process_service(Service kind) { return kind==SafariPlatform || kind==SetStoreUpdate; }
// The Services menu and space-query agent are shared with Finder.
// Neither needs a new plist or a speculative launch at login.
constexpr bool desktop_service(Service kind) {
  return kind==Cache || (app_service(kind) && (catalog[kind].restore || kind==ServicesMenu));
}
constexpr Service job(std::string_view name) {
  for (unsigned i=1;i<Count;++i) if (name==catalog[i].label) return Service(i);
  return Unknown;
}
constexpr Service interface_name(std::string_view name) {
  if (!name.starts_with("com.apple.")) return Unknown;
  for (unsigned i=1;i<Count;++i) {
    for (auto endpoint : catalog[i].endpoints) {
      if (endpoint.empty()) break;
      if (name==endpoint) return Service(i);
    }
  }
  return Unknown;
}
} // namespace idroid::pane_dependency
