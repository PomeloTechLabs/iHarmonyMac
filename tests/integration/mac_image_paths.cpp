// SPDX-License-Identifier: GPL-3.0-or-later
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>
#include "path.h"

int main() {
  namespace fs = std::filesystem;
  namespace path = idroid::path;
  char tmp[] = "/tmp/ihmac-images-XXXXXX";
  assert(mkdtemp(tmp));
  const fs::path root(tmp), cache = root/"cache", images = cache/"images";
  fs::create_directories(images);
  const std::string preboot = "/System/Volumes/Preboot/Cryptexes/OS";
  const std::string alias = "/usr/lib/libLaunchServicesSupport.dylib";
  const std::string original = preboot + alias;
  std::vector<std::string> names{"/sbin/launchd", "/usr/libexec/xpcproxy", "/usr/lib/dyld", original};
  for (int i = 0; i < 64; ++i)
    names.push_back("/System/Library/Frameworks/Foo.framework/Versions/A/Helpers/Service" + std::to_string(i));
  auto image = [&](size_t i) { return (images/("image" + std::to_string(i))).string(); };
  {
    std::ofstream manifest(images/"images.txt");
    manifest << names.size() << '\n';
    for (size_t i = 0; i < names.size(); ++i) {
      const fs::path source = root/names[i].substr(1);
      fs::create_directories(source.parent_path());
      std::ofstream(source) << "test";
      std::ofstream(image(i)) << "test";
      manifest << "4\t" << names[i] << '\n';
    }
    std::ofstream(root/alias.substr(1)) << "test";
  }
  path::set_root(tmp);
  path::configure_macos_images(cache.c_str());
  path::mount_cryptex("/System/Cryptexes/OS", preboot.c_str());
  // The manifest reader's mutable line and temporary host paths are gone.
  const char* canonical = path::image_guest_path(image(3).c_str());
  auto check = [&] {
    for (size_t i = 0; i < names.size(); ++i) {
      const char* host = path::image_host_path(names[i].c_str());
      assert(host && host == image(i));
      const char* guest = path::image_guest_path(host);
      assert(guest && !strcmp(guest, names[i].c_str()));
    }
    // Both public aliases map forward only. Reverse lookup keeps Preboot.
    for (const auto& name : {alias, "/System/Cryptexes/OS" + alias}) {
      const char* host = path::image_host_path(name.c_str());
      assert(host && host == image(3));
      assert(path::image_guest_path(host) == canonical);
    }
    assert(canonical && !strcmp(canonical, original.c_str()));
    assert(!path::image_guest_path((image(3) + ".old").c_str()));
    assert(path::directory_has_images("/usr/lib"));
  };
  check();
  pid_t pid = fork();
  if (!pid) { check(); _exit(0); }
  int status{};
  assert(pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
  check();
  fs::remove_all(root);
}
