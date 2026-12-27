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
          assert(!omitted("com.apple.locationd.plist", true));
          assert(!omitted("com.apple.CoreAuthentication.agent.plist"));
          assert(!omitted("com.apple.CoreAuthentication.daemon.plist", true));
          assert(!omitted("com.apple.biometrickitd.plist", true));
          assert(omitted("com.apple.routined.plist"));
          assert(omitted("com.apple.sociallayerd.plist"));
          assert(omitted("com.apple.apsd.plist", true) == !push);
          assert(omitted("com.apple.identityservicesd.plist") == (local && !push));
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
    }
  }
}
