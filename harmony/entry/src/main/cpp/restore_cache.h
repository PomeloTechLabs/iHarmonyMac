// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Shared by the UI's import status check and the native desktop entry.
constexpr char kImportedCache[] = "/macos-full-import/.mine-native-cache";

bool first_run_native_cache(const std::string& dir) {
  return access((dir + "/macos-full-import/.full-import-ready").c_str(), R_OK) == 0 &&
         access((dir + "/macos-full-import/.mine-desktop-v1").c_str(), R_OK) == 0 &&
         access((dir + kImportedCache + "/inputs.txt").c_str(), R_OK) == 0;
}

// Called under boot.lock, before any guest process runs. System executables
// have to present the same Mach-O to the loader and the desktop services.
// Only cache whole, unchanged slices from the verified private System tree.
// The guest's own files, including third-party applications, stay universal.
bool prepare_desktop_images(const std::string& root) {
  namespace fs = std::filesystem;
  namespace arch = idroid::mac_arch;
  const std::string cache = root + "/.mine-native-cache";
  const std::string dest = cache + "/images", work = cache + "/images.next";
  struct stat st{};
  if (lstat(cache.c_str(), &st) || !S_ISDIR(st.st_mode)) return false;
  if (!lstat(dest.c_str(), &st))
    return S_ISDIR(st.st_mode) && access((dest + "/images.txt").c_str(), R_OK) == 0;
  if (errno != ENOENT) return false;
  // A cancelled boot can only leave the unpublished cache in this directory.
  std::error_code err;
  fs::remove_all(work, err);
  if (err || mkdir(work.c_str(), 0700)) return false;
  struct Cleanup {
    const std::string& path;
    bool published{};
    ~Cleanup() { if (!published) { std::error_code ec; fs::remove_all(path, ec); } }
  } cleanup{work};
  std::ifstream names(root + "/.iharmony-executables");
  std::string name, manifest;
  std::vector<char> buf(256 * 1024);
  size_t count = 0;
  bool launchd = false, proxy = false, dyld = false;
  while (std::getline(names, name)) {
    if (!relative_name(name) || name.find_first_of("\t\r") != name.npos) return false;
    if (name.starts_with("System/Volumes/Data/") || name == "sbin/mount_bindfs" ||
        name.starts_with("System/Library/Audio/Plug-Ins/HAL/BTAudioHALPlugin.driver/")) continue;
    struct File {
      int fd;
      ~File() { if (fd >= 0) close(fd); }
    } source{open((root + "/" + name).c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC)};
    if (source.fd < 0 || fstat(source.fd, &st) || !S_ISREG(st.st_mode)) return false;
    if (st.st_size < 32) continue;
    uint8_t hdr[32];
    if (pread(source.fd, hdr, sizeof hdr, 0) != sizeof hdr) return false;
    // Thin files already have the desired identity. dyld is a required
    // entry in the native image manifest, even when it is already thin.
    if (arch::word(hdr) == 0xfeedfacf && name != "usr/lib/dyld") continue;
    arch::Slice slice{};
    if (arch::select_slice(source.fd, st.st_size, {}, hdr, slice, arch::Purpose::SystemCache)) continue;
    const auto file = work + "/image" + std::to_string(count);
    File target{open(file.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0700)};
    if (target.fd < 0) return false;
    for (uint64_t off = 0; off < slice.length;) {
      const size_t chunk = std::min<uint64_t>(slice.length - off, buf.size());
      const auto n = pread(source.fd, buf.data(), chunk, slice.base + off);
      if (n <= 0 || write(target.fd, buf.data(), n) != n) return false;
      off += n;
    }
    const int rc = close(target.fd);
    target.fd = -1;
    if (rc != 0) return false;
    manifest += std::to_string(slice.length) + "\t/" + name + "\n";
    launchd |= name == "sbin/launchd";
    proxy |= name == "usr/libexec/xpcproxy";
    dyld |= name == "usr/lib/dyld";
    ++count;
  }
  if (!names.eof() || names.bad() || !launchd || !proxy || !dyld || count > 65536) return false;
  std::ofstream out(work + "/images.txt");
  out << count << '\n' << manifest;
  out.close();
  if (!out || syscall(SYS_renameat2, AT_FDCWD, work.c_str(), AT_FDCWD, dest.c_str(), RENAME_NOREPLACE))
    return false;
  cleanup.published = true;
  printf("macOS local desktop: %zu native system images prepared\n", count);
  return true;
}

// A new home has no guest ownership metadata until its first boot. Never
// repeat this on an established user volume or follow a link out of it.
bool set_desktop_owner(const std::string& data) {
  namespace fs = std::filesystem;
  const uint32_t owner[] = {501, 20};
  const auto home = data + "/Users/mine-test";
  struct stat st{};
  if (lstat(home.c_str(), &st) || !S_ISDIR(st.st_mode) ||
      lsetxattr(home.c_str(), "user.idroid.owner", owner, sizeof owner, 0)) return false;
  std::error_code err;
  fs::recursive_directory_iterator it(home, err), end;
  while (!err && it != end) {
    if (lsetxattr(it->path().c_str(), "user.idroid.owner", owner, sizeof owner, 0)) return false;
    it.increment(err);
  }
  return !err;
}
