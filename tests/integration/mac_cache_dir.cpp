// SPDX-License-Identifier: GPL-3.0-or-later
// Exercise the real guest path resolver and Darwin owner/mode attributes.
#include <cassert>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <tuple>
#include "mac_cache_dir.h"

namespace idroid::loader { bool macos_profile() { return true; } }

int main() {
  namespace fs = std::filesystem;
  using namespace idroid;
  using namespace mac_cache;
  constexpr char ids[] =
      "/System/Library/PrivateFrameworks/IDS.framework/identityservicesd.app/Contents/MacOS/identityservicesd";
  constexpr char store[] =
      "/System/Library/PrivateFrameworks/AppStoreDaemon.framework/Support/appstoreagent";
  constexpr char session[] = "/usr/libexec/nsurlsessiond";
  constexpr char proxy[] = "/usr/libexec/networkserviceproxy";
  const std::string key = "a_/0123456789abcdefghijklmnopqrst";
  const std::string cache = "/var/folders/" + key + "/C";
  const std::string suffix = "/com.apple.identityservicesd/mds";
  const std::string alias = cache + suffix, name = "/private" + alias;
  const std::string session_dir = cache + "/com.apple.nsurlsessiond";
  const std::string store_mds = cache + "/com.apple.appstoreagent/mds";
  const std::string session_mds = session_dir + "/mds", proxy_mds = cache + "/mds";

  for (const auto& [program, dir, label] : {
           std::tuple{ids, alias, "identityservicesd:mds"},
           std::tuple{store, store_mds, "appstoreagent:mds"},
           std::tuple{session, session_mds, "nsurlsessiond:mds"},
           std::tuple{proxy, proxy_mds, "networkserviceproxy:mds"}}) {
    for (const auto& spelling : {dir, "/private" + dir}) {
      const char* actual = metadata_class(program, spelling.c_str());
      assert(actual && !strcmp(actual, label));
      for (const char* other : {ids, store, session, proxy})
        if (strcmp(program, other)) assert(!metadata_class(other, spelling.c_str()));
    }
  }
  assert(!metadata_class("/usr/libexec/identityservicesd", name.c_str()));
  assert(!metadata_class((std::string(ids) + ".old").c_str(), name.c_str()));
  for (const auto& bad : {cache + "/com.apple.identityservicesd", name + "/", name + "/db",
                          name + ".old", cache + "/.." + suffix, cache + "/" + suffix,
                          "/var/folders/" + key.substr(1) + "/C" + suffix,
                          "/var/folders/" + key.substr(0, key.size() - 1) + "/C" + suffix,
                          "/var/folders/" + key + "0/C" + suffix,
                          "/var/folders/" + key + "/T" + suffix,
                          "/System/Volumes/Data" + name})
    assert(!metadata_class(ids, bad.c_str()));

  char tmp[] = "/tmp/ihmac-cache-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp), data = root/"System/Volumes/Data/private";
  const auto base = data/cache.substr(1), parent = base/"com.apple.identityservicesd";
  const auto child = parent/"mds";
  constexpr uid_t owner = 502;
  auto make_dir = [](const fs::path& dir) {
    fs::create_directories(dir);
    darwin::set_owner(dir.c_str(), -1, owner, 20);
    assert(!darwin::set_guest_mode(dir.c_str(), -1, 0700));
  };
  make_dir(base);
  fs::create_directories(root/"usr/share");
  std::ofstream(root/"usr/share/firmlinks") << "/private\tprivate\n";
  fs::create_directory_symlink("private/var", root/"var");
  path::set_root(tmp);
  path::configure_macos_firmlinks();
  assert(path::has_macos_firmlinks());

  Identity pending{}, existing{}, other{};
  assert(!identify(ids, name.c_str(), owner, pending));  // Missing service directory.
  make_dir(parent);
  assert(identify(ids, name.c_str(), owner, pending) && !pending.child);
  assert(unchanged(pending, ids, alias.c_str(), owner));
  assert(!unchanged(pending, session, name.c_str(), owner));
  assert(!unchanged(pending, ids, name.c_str(), owner + 1));
  assert(!identify(ids, name.c_str(), 0, other));
  assert(!identify(ids, name.c_str(), uid_t(-1), other));
  make_dir(child);
  assert(unchanged(pending, ids, name.c_str(), owner));  // Creation is allowed.
  assert(identify(ids, alias.c_str(), owner, existing) && existing.child);
  assert(unchanged(existing, ids, name.c_str(), owner));

  for (const auto& dir : {base, parent, child}) {
    darwin::set_owner(dir.c_str(), -1, owner + 1, 20);
    assert(!unchanged(existing, ids, name.c_str(), owner));
    darwin::set_owner(dir.c_str(), -1, owner, 20);
    for (auto mode : {0770, 0702, 0500}) {
      assert(!darwin::set_guest_mode(dir.c_str(), -1, mode));
      assert(!identify(ids, name.c_str(), owner, other));
    }
    make_dir(dir);
    assert(unchanged(existing, ids, name.c_str(), owner));
  }

  fs::rename(child, parent/"original");
  assert(!unchanged(existing, ids, name.c_str(), owner));
  fs::create_directory_symlink("original", child);
  assert(!identify(ids, name.c_str(), owner, other));
  fs::remove(child);
  make_dir(child);
  assert(!unchanged(existing, ids, name.c_str(), owner));
  assert(identify(ids, name.c_str(), owner, existing));
  fs::rename(parent, base/"saved");
  fs::create_directory_symlink("saved", parent);
  assert(!identify(ids, name.c_str(), owner, other));
  fs::remove(parent);
  make_dir(parent);
  fs::rename(base/"saved/mds", child);  // Same child, different parent.
  assert(identify(ids, name.c_str(), owner, other) && other.child == existing.child);
  assert(!unchanged(existing, ids, name.c_str(), owner));
  assert(!unchanged(pending, ids, name.c_str(), owner));

  const auto store_dir = base/"com.apple.appstoreagent";
  assert(!identify(store, store_mds.c_str(), owner, other));
  make_dir(store_dir);
  assert(identify(store, store_mds.c_str(), owner, other));
  assert(!unchanged(other, ids, store_mds.c_str(), owner));
  assert(!unchanged(other, store, store_mds.c_str(), owner+1));
  make_dir(store_dir/"mds");
  assert(unchanged(other, store, store_mds.c_str(), owner));
  assert(!darwin::set_guest_mode(store_dir.c_str(), -1, 0770));
  assert(!unchanged(other, store, store_mds.c_str(), owner));

  make_dir(base/"com.apple.nsurlsessiond");
  assert(identify(session, session_mds.c_str(), owner, other));
  assert(unchanged(other, session, session_mds.c_str(), owner));
  assert(identify(proxy, proxy_mds.c_str(), owner, other));
  assert(unchanged(other, proxy, proxy_mds.c_str(), owner));
  fs::remove_all(root);
}
