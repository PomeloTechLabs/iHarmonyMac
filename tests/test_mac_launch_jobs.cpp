// SPDX-License-Identifier: GPL-3.0-or-later
#include "mac_launch_jobs.h"
#include "mac_apps.h"
#include <cassert>

using namespace idroid::pane_dependency;

int main() {
  {
    using namespace idroid::mac_apps;
    unsigned probes=0;
    const auto absent=[&] { ++probes; return true; };
    assert(!alternate_program(false,bluetooth_flat,absent));
    assert(!alternate_program(true,bluetooth_image,absent));
    assert(!alternate_program(true,"/Applications/BluetoothUIService.app/BluetoothUIService",absent));
    assert(!alternate_program(true,"/System/Library/CoreServices/BluetoothUIService.app/other",absent));
    assert(probes==0);
    assert(!alternate_program(true,bluetooth_flat,[] {return false;}));
    assert(alternate_program(true,bluetooth_flat,absent)==bluetooth_image && probes==1);
  }
  // Both domains are needed. One akd or cloudd is not a substitute for the other.
  for (bool local : {false, true}) {
    for (bool backdrop : {false, true}) {
      auto hidden = [=](std::string_view file, bool daemon = false) {
        return omit_desktop_job(file, daemon, local, backdrop);
      };
      for (bool daemon : {false, true}) {
        for (auto file : {"com.apple.akd.plist", "com.apple.cloudd.plist"})
          assert(!hidden(file, daemon));
        for (auto file : {"", "com.apple.plist", "com.apple..plist", "org.apple.apsd.plist",
                          "com.apple.apsd.plist.disabled", "com.apple.apsd.extra.plist",
                          "com.apple.sharingd", "com.apple.sharingd.plist.bak"})
          assert(!hidden(file, daemon));
      }
      for (auto file : {"com.apple.accountsd.plist", "com.apple.appleaccountd.plist",
                        "com.apple.appleidsetupd.plist", "com.apple.ak.auth.authKitUIMacService.plist",
                        "com.apple.AuthenticationServicesCore.AuthenticationServicesAgent.plist", "com.apple.swcd.plist",
                        "com.apple.bird.plist", "com.apple.syncdefaultsd.plist",
                        "com.apple.imagent.plist",
                        "com.apple.photolibraryd.plist", "com.apple.cloudphotod.plist",
                        "com.apple.amsaccountsd.plist", "com.apple.amsengagementd.plist",
                        "com.apple.appstoreagent.plist", "com.apple.appstorecomponentsd.plist"})
        assert(!hidden(file));
      assert(!hidden("com.apple.appstored.plist", true));
      assert(hidden("com.apple.apsd.plist", true) && !hidden("com.apple.apsd.plist"));
      assert(!omit_desktop_job("com.apple.apsd.plist", true, local, backdrop, true));
      assert(omit_desktop_job("com.apple.cameracaptured.plist", true, local, backdrop, true));
      assert(omit_desktop_job("com.apple.icloud.findmydeviced.plist", true, local, backdrop, true) == local);
      assert(hidden("com.apple.sharingd.plist") && !hidden("com.apple.sharingd.plist", true));
      assert(hidden("com.apple.wallpaper.plist") == (local && backdrop));
      assert(!hidden("com.apple.wallpaper.plist", true));
      assert(hidden("com.apple.iomfb_bics_daemon.plist",true)==local);
      assert(!hidden("com.apple.iomfb_bics_daemon.plist"));
      assert(!hidden("com.apple.iomfb_fdr_loader.plist",true));
      for (auto name : {"com.apple.apfsd.plist","com.apple.cloudtelemetryd.plist"}) {
        assert(hidden(name,true)==local && !hidden(name));
      }
      assert(hidden("com.apple.dmd.plist")==local);
      assert(!hidden("com.apple.dmd.agent.plist")); // Safari policy provider
      assert(!hidden("com.apple.dmd.agent.plist",true));
      assert(!hidden("com.apple.dmd.agent.extra.plist"));
      for (auto name : {"com.apple.diskarbitrationd.plist","com.apple.storagekitd.plist",
                        "com.apple.AirPlayXPCHelper.plist"})
        assert(!hidden(name,true));
      for (auto file : {"com.apple.softwareupdated.plist", "com.apple.icloud.findmydeviced.plist",
                        "com.apple.AssetCache.builtin.plist", "com.apple.seld.plist"}) {
        assert(hidden(file, true) == local);
        assert(!hidden(file));
      }
      assert(hidden("com.apple.findmy.findmylocateagent.plist") == local);
      for (auto file : {"com.apple.remindd.plist", "com.apple.mobiletimerd.plist"})
        assert(discover(file) && hidden(file) == !local);
      for (auto file : {"com.apple.calaccessd.plist", "com.apple.usernotificationsd.plist",
                        "com.apple.donotdisturbd.plist", "com.apple.coreservices.useractivityd.plist"})
        assert(discover(file) && !hidden(file));
      for (auto file : {"com.apple.webprivacyd.plist", "com.apple.linkd.plist",
                        "com.apple.siriactionsd.plist", "com.apple.siriappintentsd.plist",
                        "com.apple.intelligentroutingd.plist", "com.apple.AMPArtworkAgent.plist",
                        "com.apple.GameController.gamecontrolleragentd.plist", "com.apple.GamePolicyAgent.plist"})
        assert(!hidden(file));
      for (auto file : {"com.apple.GSSCred.plist", "com.apple.GameController.gamecontrollerd.plist",
                        "com.apple.gamepolicyd.plist"})
        assert(!hidden(file, true));
      for (bool push : {false, true}) {
        for (bool extra : {false, true}) {
          auto omitted = [=](std::string_view file, bool daemon = false) {
            return omit_desktop_job(file, daemon, local, backdrop, push, extra);
          };
          assert(!omitted("com.apple.CoreLocationAgent.plist"));
          assert(!omitted("com.apple.Maps.mapssyncd.plist"));
          assert(!omitted("com.apple.replayd.plist"));
          assert(omitted("com.apple.screensharing.agent.plist"));
          assert(omitted("com.apple.screensharing.plist", true));
          assert(!omitted("com.apple.locationd.plist", true));
          assert(!omitted("com.apple.CoreAuthentication.agent.plist"));
          assert(!omitted("com.apple.CoreAuthentication.daemon.plist", true));
          assert(!omitted("com.apple.biometrickitd.plist", true));
          assert(omitted("com.apple.routined.plist"));
          assert(omitted("com.apple.sociallayerd.plist"));
          assert(omitted("com.apple.apsd.plist", true) == !push);
          assert(!omitted("com.apple.identityservicesd.plist"));
          assert(!omitted("com.apple.identityservicesd.plist", true));
          assert(!omitted("com.apple.identityservicesd.extra.plist"));
          assert(!omitted("com.apple.identityservicesd.plist.disabled"));
          assert(!omitted("com.apple.imagent.plist"));
          assert(!omitted("com.apple.appleaccountd.plist"));
        }
        auto extended = [=](std::string_view file, bool daemon) {
          return omit_desktop_job(file, daemon, local, backdrop, push, true);
        };
        for (auto file : {"com.apple.dasd-OSX.plist", "com.apple.mediaremoted.plist"})
          assert(hidden(file, true) && !extended(file, true));
        assert(hidden("com.apple.revisiond.plist", true) == local);
        assert(!extended("com.apple.revisiond.plist", true));
        assert(hidden("com.apple.notificationcenterui.plist") && !extended("com.apple.notificationcenterui.plist", false));
        assert(extended("com.apple.apsd.plist", true) == !push);
        assert(extended("com.apple.sharingd.plist", false));
        assert(extended("com.apple.cameracaptured.plist", true));
        assert(extended("com.apple.wallpaper.plist", false) == (local && backdrop));
      }
      // Compact 12 GB profile trims non-essential background services while
      // preserving core desktop, Safari, Wi-Fi, Audio, and Apple Account jobs.
      auto compact = [=](std::string_view file, bool daemon = false) {
        return omit_desktop_job(file, daemon, local, backdrop, false, false, true, true);
      };
      for (std::string_view file : {"com.apple.spindump.plist", "com.apple.SubmitDiagInfo.plist",
                        "com.apple.locationd.plist", "com.apple.mobileassetd.plist",
                        "com.apple.appstored.plist", "com.apple.installcoordinationd.plist",
                        "com.apple.wifip2pd.plist", "com.apple.countryd.plist",
                        "com.apple.eligibilityd.plist", "com.apple.GameController.gamecontrollerd.plist",
                        "com.apple.gamepolicyd.plist", "com.apple.GSSCred.plist",
                        "com.apple.systemstatusd.plist", "com.apple.xpc.otherbsd.plist",
                        "com.apple.contextstored.plist", "com.apple.watchdogd.plist",
                        "com.apple.endpointsecurity.endpointsecurityd.plist",
                        "com.apple.cryptexd.plist", "com.apple.security.cryptexd.plist",
                        "com.apple.metadata.mds.plist", "com.apple.perfpowermetricd.plist",
                        "com.apple.ctkd.plist", "com.apple.CryptoTokenKit.ahp.plist",
                        "com.apple.adid.plist", "com.apple.AppSSODaemon.plist"}) {
        const bool always_omitted = file == "com.apple.contextstored.plist";
        assert(compact(file, true) == (local || always_omitted));
      }
      for (std::string_view file : {"com.apple.spindump_agent.plist", "com.apple.ScreenTimeAgent.plist",
                        "com.apple.photolibraryd.plist", "com.apple.corespotlightd.plist",
                        "com.apple.spotlightknowledged.plist", "com.apple.textunderstandingd.plist",
                        "com.apple.bluetoothuserd.plist", "com.apple.GameController.gamecontrolleragentd.plist",
                        "com.apple.remindd.plist", "com.apple.donotdisturbd.plist",
                        "com.apple.usernotificationsd.plist", "com.apple.syncdefaultsd.plist",
                        "com.apple.bird.plist", "com.apple.linkd.plist",
                        "com.apple.assistantd.plist", "com.apple.intelligenceplatformd.plist",
                        "com.apple.xpc.otherbsd.plist", "com.apple.diagnostics_agent.plist",
                        "com.apple.SoftwareUpdateNotificationManager.plist",
                        "com.apple.familycircled.plist", "com.apple.askpermissiond.plist",
                        "com.apple.CoreLocationAgent.plist", "com.apple.helpd.plist"}) {
        const bool always_omitted = file == "com.apple.remindd.plist" ||
                                    file == "com.apple.assistantd.plist" ||
                                    file == "com.apple.intelligenceplatformd.plist";
        assert(compact(file, false) == (local || always_omitted));
      }
      for (auto file : {"com.apple.WindowServer.plist", "com.apple.loginwindow.plist",
                        "com.apple.airportd.plist", "com.apple.mDNSResponder.plist",
                        "com.apple.biometrickitd.plist", "com.apple.akd.plist",
                        "com.apple.cloudd.plist", "com.apple.AirPlayXPCHelper.plist",
                        "com.apple.diskarbitrationd.plist", "com.apple.storagekitd.plist"}) {
        assert(!compact(file, true));
      }
      for (auto file : {"com.apple.Finder.plist", "com.apple.dock.plist",
                        "com.apple.FileProvider.plist", "com.apple.AppSSOAgent.plist",
                        "com.apple.accountsd.plist", "com.apple.akd.plist",
                        "com.apple.appleaccountd.plist", "com.apple.appleidsetupd.plist",
                        "com.apple.cloudd.plist", "com.apple.identityservicesd.plist",
                        "com.apple.dmd.agent.plist", "com.apple.swcd.plist",
                        "com.apple.webprivacyd.plist", "com.apple.Safari.SafeBrowsing.Service.plist",
                        "com.apple.AuthenticationServicesCore.AuthenticationServicesAgent.plist"}) {
        assert(!compact(file, false));
      }
      // Conservative 16 GB profile hides telemetry/ML/no-hardware/crash-loop
      // services while keeping PC desktop services (pbs, Settings, App Store,
      // Apple Account, iCloud, QuickLook, Safari, Audio, Wi-Fi) intact.
      auto compact16 = [=](std::string_view file, bool daemon = false) {
        return omit_desktop_job(file, daemon, local, backdrop, false, false, true, false, true);
      };
      for (std::string_view file : {"com.apple.spindump.plist", "com.apple.SubmitDiagInfo.plist",
                        "com.apple.locationd.plist", "com.apple.countryd.plist",
                        "com.apple.wifip2pd.plist", "com.apple.BTServer.le.plist",
                        "com.apple.oahd.plist", "com.apple.GameController.gamecontrollerd.plist",
                        "com.apple.GSSCred.plist", "com.apple.systemstatusd.plist",
                        "com.apple.cryptexd.plist", "com.apple.security.cryptexd.plist",
                        "com.apple.metadata.mds.plist", "com.apple.perfpowermetricd.plist"}) {
        assert(compact16(file, true) == local);
      }
      for (std::string_view file : {"com.apple.spindump_agent.plist", "com.apple.ScreenTimeAgent.plist",
                        "com.apple.photolibraryd.plist", "com.apple.corespotlightd.plist",
                        "com.apple.bluetoothuserd.plist", "com.apple.remindd.plist",
                        "com.apple.donotdisturbd.plist", "com.apple.usernotificationsd.plist",
                        "com.apple.syncdefaultsd.plist", "com.apple.bird.plist",
                        "com.apple.calaccessd.plist", "com.apple.helpd.plist",
                        "com.apple.assistantd.plist", "com.apple.intelligenceplatformd.plist",
                        "com.apple.ReportCrash.plist", "com.apple.tipsd.plist"}) {
        const bool always_omitted = file == "com.apple.remindd.plist" ||
                                    file == "com.apple.assistantd.plist" ||
                                    file == "com.apple.intelligenceplatformd.plist";
        assert(compact16(file, false) == (local || always_omitted));
      }
      for (auto file : {"com.apple.WindowServer.plist", "com.apple.loginwindow.plist",
                        "com.apple.appstored.plist", "com.apple.mobileassetd.plist",
                        "com.apple.installcoordinationd.plist", "com.apple.SetStoreUpdateService.plist",
                        "com.apple.AppSSODaemon.plist", "com.apple.ctkd.plist",
                        "com.apple.airportd.plist", "com.apple.mDNSResponder.plist",
                        "com.apple.biometrickitd.plist", "com.apple.akd.plist",
                        "com.apple.cloudd.plist"}) {
        assert(!compact16(file, true));
      }
      for (auto file : {"com.apple.Finder.plist", "com.apple.dock.plist",
                        "com.apple.pbs.plist", "com.apple.systemsettingsagent.plist",
                        "com.apple.mbbackgrounduseragent.plist", "com.apple.SetStoreUpdateService.plist",
                        "com.apple.appstoreagent.plist", "com.apple.appstorecomponentsd.plist",
                        "com.apple.FileProvider.plist",
                        "com.apple.quicklook.ThumbnailsAgent.plist",
                        "com.apple.AppSSOAgent.plist", "com.apple.accountsd.plist",
                        "com.apple.identityservicesd.plist", "com.apple.swcd.plist"}) {
        assert(!compact16(file, false));
      }
    }
  }
}
