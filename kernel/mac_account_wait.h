// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "mac_settings.h"

namespace idroid::account_wait {
// Only names registered by launchd. Keep the diagnostic job IDs aligned
// with account_probe, distinct from the process roles below. A service can
// have several endpoints. Do not infer a job from an arbitrary prefix.
constexpr unsigned endpoint(std::string_view name) {
  struct Entry { std::string_view endpoint; unsigned job; };
  constexpr Entry entries[]={
    {"com.apple.ak.auth.xpc",1}, {"com.apple.ak.anisette.xpc",1},
    {"com.apple.ak.authorizationservices.xpc",1}, {"com.apple.ak.signinwithapple.xpc",1},
    {"com.apple.aa.accountService.xpc",2}, {"com.apple.aa.daemon.xpc",2},
    {"com.apple.aa.identity.xpc",2}, {"com.apple.ak.auth.authKitUIMacService",3},
    {"com.apple.appleidsetup.xpc",4}, {"com.apple.appleidsetupd.setup.xpc",4},
    {"com.apple.cdp.daemon",5}, {"com.apple.xpc.amsaccountsd",6},
    {"com.apple.amsprivateidentifiers",6}, {"com.apple.amsaccountsd.multiuser",6},
    {"com.apple.adid",7}, {"com.apple.ctkd.token-client",8}, {"com.apple.ctkd.slot-client",8},
    {"com.apple.corefollowup.agent",9}, {"com.apple.biometrickitd",10},
    {"com.apple.SetStoreUpdateService",11}, {"com.apple.CoreAuthentication.agent",12},
    {"com.apple.CoreAuthentication.agent.libxpc",12}, {"com.apple.CoreAuthentication.daemon",13},
    {"com.apple.LocalAuthentication.UI",14}, {"com.apple.LocalAuthentication.userauthd",15},
    {"com.apple.mobileactivationd",16}, {"com.apple.identityservicesd.desktop.auth",17},
    {"com.apple.identityservicesd.nsxpc",17}, {"com.apple.identityservicesd.nsxpc.auth",17},
    {"com.apple.identityservicesd.xpc",17}, {"com.apple.imagent.desktop.auth",18},
    {"com.apple.apsd",19}, {"com.apple.applekeystored",20},
    {"com.apple.appleaccount.transparency",21}, {"com.apple.accountsd.accountmanager",22},
    {"com.apple.devicecheckd",23}, {"com.apple.xpc.amsengagementd",24},
    {"com.apple.xpc.amsserverdatacacheservice",24}, {"com.apple.xpc.amsmediacatalogsync",24},
    {"com.apple.xpc.amsuniversallinks",24}, {"com.apple.storeaccountd",25},
    {"com.apple.AuthenticationServicesCore.AuthenticationServicesAgent",26},
    {"com.apple.AppSSO.service-xpc",27}, {"com.apple.securityd.xpc",28},
    {"com.apple.securityd.general",28}, {"com.apple.security.octagon",28},
    {"com.apple.cloudd",29}, {"com.apple.trustd",30}, {"com.apple.ViewBridgeAuxiliary",31},
    {"com.apple.pluginkit.pkd",32}, {"com.apple.linkd.registry",33},
    {"com.apple.cfprefsd.agent",34}, {"com.apple.distributed_notifications@Uv3",35},
    // nsurlsessiond and nsurlsessiond_privileged share their Mach name.
    {"com.apple.trustd.agent",36},
    {"com.apple.PlatformSSO.daemon-xpc",38}, {"com.apple.family.ageRange.xpc",39},
    {"com.apple.family.notifier",39}, {"com.apple.family.sharing-client.com.apple.FamilyCircle",39},
    {"com.apple.familycircle.agent",39}, {"com.apple.familycircled.settings",39},
    {"com.apple.familycircled.sharing",39}, {"com.apple.itunescloudd.xpc",40},
    {"com.apple.storekitagent",41}, {"com.apple.storekit.configuration.xpc",41},
  };
  for (const auto& e:entries) if (e.endpoint==name) return e.job;
  return 0;
}

// launchd and dyld may use the framework root or its system symlinks.
constexpr bool system_image(std::string_view path,std::string_view image) {
  if (path==image) return true;
  constexpr std::string_view framework=".framework/";
  const auto pos=path.find(framework);
  if (pos==path.npos) return false;
  const auto n=pos+framework.size();
  if (!image.starts_with(path.substr(0,n))) return false;
  auto suffix=[](std::string_view s) {
    if (s.starts_with("Versions/A/")) s.remove_prefix(sizeof("Versions/A/")-1);
    else if (s.starts_with("Versions/Current/")) s.remove_prefix(sizeof("Versions/Current/")-1);
    return s;
  };
  return suffix(image.substr(n))==suffix(path.substr(n));
}

// Exact executable paths from 26B131. Numbers 1..10 match account_job().
// No arbitrary process name, path or PID is carried into a report.
constexpr unsigned role(std::string_view image) {
  constexpr std::string_view paths[] = {
    "/System/Library/PrivateFrameworks/AuthKit.framework/Versions/A/Support/akd",
    "/usr/libexec/appleaccountd",
    "/System/Library/PrivateFrameworks/AuthKitUI.framework/Versions/A/Resources/AuthKitUIMacService.app/Contents/MacOS/AuthKitUIMacService",
    "/usr/libexec/appleidsetupd",
    "/System/Library/PrivateFrameworks/CoreCDP.framework/Versions/A/Resources/cdpd",
    "/System/Library/PrivateFrameworks/AppleMediaServices.framework/Resources/amsaccountsd",
    "/System/Library/PrivateFrameworks/CoreADI.framework/adid",
    "/System/Library/Frameworks/CryptoTokenKit.framework/ctkd",
    "/System/Library/PrivateFrameworks/CoreFollowUp.framework/Versions/A/Support/followupd",
    "/usr/libexec/biometrickitd",
    system_jobs::settings_app, system_jobs::account_app,
    "/System/Library/Frameworks/Accounts.framework/Versions/A/Support/accountsd",
    "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreauthd",
    "/System/Library/Frameworks/LocalAuthentication.framework/Support/coreautha.bundle/Contents/MacOS/coreautha",
    "/System/Library/Frameworks/LocalAuthentication.framework/Support/userauthd",
    "/System/Library/Frameworks/Security.framework/Versions/A/XPCServices/authd.xpc/Contents/MacOS/authd",
    "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/SecurityAgent.bundle/Contents/MacOS/SecurityAgent",
    "/System/Library/Frameworks/Security.framework/Versions/A/MachServices/authorizationhost.bundle/Contents/MacOS/authorizationhost",
    "/System/Library/CoreServices/loginwindow.app/Contents/MacOS/loginwindow",
    "/System/Library/CoreServices/logind",
    "/usr/sbin/securityd", "/usr/libexec/trustd", "/usr/libexec/opendirectoryd",
    "/System/Cryptexes/App/usr/libexec/AuthenticationServicesAgent",
    "/System/Library/PrivateFrameworks/ApplePushService.framework/apsd",
    "/usr/libexec/nsurlsessiond",
    "/System/Library/PrivateFrameworks/DeviceCheckInternal.framework/devicecheckd",
    "/usr/libexec/mobileactivationd", "/sbin/launchd",
    "/System/Library/PrivateFrameworks/SkyLight.framework/Resources/WindowServer",
    "/System/Library/PrivateFrameworks/CascadeSets.framework/Versions/A/XPCServices/SetStoreUpdateService.xpc/Contents/MacOS/SetStoreUpdateService",
    "/System/Library/PrivateFrameworks/AppleMediaServicesUI.framework/amsengagementd",
    "/System/Library/PrivateFrameworks/IDS.framework/identityservicesd.app/Contents/MacOS/identityservicesd",
    "/System/Library/PrivateFrameworks/IMCore.framework/imagent.app/Contents/MacOS/imagent",
    "/System/Library/PrivateFrameworks/ViewBridge.framework/Versions/A/XPCServices/ViewBridgeAuxiliary.xpc/Contents/MacOS/ViewBridgeAuxiliary",
    "/usr/libexec/pkd", "/usr/libexec/linkd", "/usr/sbin/cfprefsd", "/usr/sbin/distnoted",
    "/System/Library/PrivateFrameworks/AppSSO.framework/Support/AppSSODaemon",
    "/System/Library/PrivateFrameworks/FamilyCircle.framework/Versions/A/Resources/familycircled",
    "/System/Library/PrivateFrameworks/iTunesCloud.framework/Support/itunescloudd",
    "/System/Library/Frameworks/StoreKit.framework/Support/storekitagent",
  };
  unsigned index=0;
  for (auto path:paths) {
    ++index;
    if (system_image(path,image)) return index;
  }
  return 0;
}

// Local authorization and desktop services are only peer categories.
constexpr bool observe(unsigned id) {
  return (id>=1 && id<=6) || id==9 || (id>=11 && id<=13) || id==33 || id==34 || id==42;
}
}  // namespace idroid::account_wait
