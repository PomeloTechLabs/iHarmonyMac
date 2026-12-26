// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

namespace idroid::cache_data {
// One boot, one backing store for the freshly rebased, non-executable
// dyld data. Never snapshot a running task. Clean MAP_PRIVATE pages can
// now leave RAM without using host swap. No path survives publication.
class FileSnapshot {
  int writer=-1, reader=-1;
  uint64_t size{};
public:
  FileSnapshot()=default;
  FileSnapshot(const FileSnapshot&)=delete;
  FileSnapshot& operator=(const FileSnapshot&)=delete;
  ~FileSnapshot() {
    if (writer>=0) close(writer);
    if (reader>=0) close(reader);
  }
  bool create(const char* directory,uint64_t bytes) {
    if (writer>=0 || reader>=0 || !bytes || bytes>(1ull<<30)) return false;
    const int dir=open(directory,O_DIRECTORY|O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    if (dir<0) return false;
    struct statvfs space{};
    if (fstatvfs(dir,&space) || !space.f_frsize ||
        space.f_bavail<=(bytes+(2ull<<30))/space.f_frsize) {
      close(dir);
      return false;
    }
    // The private boot directory is outside the guest. Remove the
    // directory entry *before* writing even one byte of the snapshot.
    constexpr char name[]=".dyld-data";
    writer=openat(dir,name,O_RDWR|O_CREAT|O_EXCL|O_CLOEXEC|O_NOFOLLOW,0600);
    if (writer<0) { close(dir); return false; }
    reader=openat(dir,name,O_RDONLY|O_CLOEXEC|O_NOFOLLOW);
    const int removed=unlinkat(dir,name,0);
    close(dir);
    struct stat w{},r{};
    if (removed || reader<0 || fstat(writer,&w) || fstat(reader,&r) ||
        !S_ISREG(w.st_mode) || w.st_nlink || r.st_nlink ||
        w.st_dev!=r.st_dev || w.st_ino!=r.st_ino ||
        fchmod(writer,0) || ftruncate(writer,static_cast<off_t>(bytes))) return false;
    size=bytes;
    return true;
  }
  // pwrite can fail cleanly on a full volume. A writable mapping could
  // raise SIGBUS instead. Skip whole zero pages in the new sparse file.
  bool append(const uint8_t* source,uint64_t offset,size_t length,uint64_t& skipped) {
    if (writer<0 || !size || offset>size || length>size-offset) return false;
    static constexpr uint8_t zero[4096]{};
    for (size_t i=0;i<length;) {
      const size_t start=i;
      while (i<length && i-start < (4u<<20)) {
        if (length-i<sizeof zero) { i=length; break; }
        if (!memcmp(source+i,zero,sizeof zero)) break;
        i+=sizeof zero;
      }
      if (start==i) { skipped+=sizeof zero; i+=sizeof zero; continue; }
      for (size_t j=start;j<i;) {
        const auto written=pwrite(writer,source+j,i-j,static_cast<off_t>(offset+j));
        if (written<0 && errno==EINTR) continue;
        if (written<=0) return false;
        j+=static_cast<size_t>(written);
      }
    }
    return true;
  }
  int finish() {
    if (writer<0 || !size || fdatasync(writer)) return -1;
    const int fd=writer;
    writer=-1;
    if (close(fd)) return -1;
    // Advisory only, before the first MAP_PRIVATE view exists.
    (void)posix_fadvise(reader,0,0,POSIX_FADV_DONTNEED);
    return fcntl(reader,F_DUPFD_CLOEXEC,1024);
  }
};
} // namespace idroid::cache_data
