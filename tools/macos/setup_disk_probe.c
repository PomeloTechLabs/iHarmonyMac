/* SPDX-License-Identifier: MIT */
// Run only as the iKernel macos-full-abi guest on an isolated test boot.
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/disk.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { printf("setup test failed line %d errno %d\n", __LINE__, errno); return 1; } } while (0)
static io_service_t find_media(void) {
    return IOServiceGetMatchingService(kIOMainPortDefault, IOBSDNameMatching(kIOMainPortDefault, 0, "disk9"));
}
int main(void) {
    setvbuf(stdout, NULL, _IONBF, 0);
    struct stat st;
    CHECK(stat("/dev/disk9", &st) == -1 && errno == ENOENT);
    CHECK(!find_media());
    io_service_t c = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleDiskImagesController"));
    CHECK(c != IO_OBJECT_NULL);
    io_connect_t connection;
    CHECK(IOServiceOpen(c, mach_task_self(), 0, &connection) == KERN_SUCCESS);
    unsigned char request[2112] = {11}, result[12] = {0};
    uint32_t block = 512;
    uint64_t count = (512ull << 20) / block;
    size_t size = sizeof result;
    CHECK(IOConnectCallStructMethod(connection, 0, request, sizeof request, result, &size) != KERN_SUCCESS);
    CHECK(!find_media());
    memcpy(request + 8, &count, sizeof count);
    memcpy(request + 16, &block, sizeof block);
    request[40] = 1;
    size = sizeof result;
    CHECK(IOConnectCallStructMethod(connection, 0, request, sizeof request, result, &size) == KERN_SUCCESS);
    uint64_t id = 0;
    uint32_t created = 0;
    memcpy(&id, result, sizeof id);
    memcpy(&created, result + 8, sizeof created);
    CHECK(size == sizeof result && id > (1ull << 32) + 255 && created == 1);
    CHECK(IOConnectCallStructMethod(connection, 0, request, sizeof request, result, &size) == KERN_SUCCESS);
    memcpy(&created, result + 8, sizeof created);
    CHECK(size == sizeof result && !memcmp(result, &id, sizeof id) && created == 0);
    request[40] = 2;
    CHECK(IOConnectCallStructMethod(connection, 0, request, sizeof request, result, &size) != KERN_SUCCESS);
    io_service_t drive = IOServiceGetMatchingService(kIOMainPortDefault, IORegistryEntryIDMatching(id));
    CHECK(drive != IO_OBJECT_NULL);
    io_service_t dev = find_media();
    CHECK(dev != IO_OBJECT_NULL);
    uint64_t drive_id = 0, media_id = 0;
    CHECK(IORegistryEntryGetRegistryEntryID(drive, &drive_id) == KERN_SUCCESS && drive_id == id);
    CHECK(IORegistryEntryGetRegistryEntryID(dev, &media_id) == KERN_SUCCESS &&
          media_id > (1ull << 32) + 255 && media_id != drive_id);
    CHECK(!stat("/dev/disk9", &st) && S_ISBLK(st.st_mode));
    int fd = open("/dev/rdisk9", O_RDWR);
    CHECK(fd >= 0);
    CHECK(!fstat(fd, &st) && S_ISCHR(st.st_mode));
    uint32_t bs = 0;
    uint64_t blocks = 0;
    CHECK(!ioctl(fd, DKIOCGETBLOCKSIZE, &bs) && bs == block);
    CHECK(!ioctl(fd, DKIOCGETBLOCKCOUNT, &blocks) && blocks == count);
    printf("setup test media id %llu blocks %llu size %u\n", id, blocks, bs);
    const off_t offset = (off_t)(count - 1) * block;
    uint32_t value = 0x1234abcd;
    CHECK(pwrite(fd, &value, 4, offset) == 4);
    CHECK(pwrite(fd, &value, 4, offset + block) < 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int other = open("/dev/disk9", O_RDONLY);
        uint32_t readback;
        _exit(other < 0 || !find_media() || pread(other, &readback, 4, offset) != 4 || readback != value);
    }
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    printf("setup test child read ok\n");
#ifdef MINE_TEST_FORMAT
    // Only the newly attached disposable test medium. Verify the registry
    // name, raw node and original empty first block before running newfs.
    CFStringRef mediaName = IORegistryEntryCreateCFProperty(dev, CFSTR("BSD Name"), NULL, 0);
    CHECK(mediaName && CFEqual(mediaName, CFSTR("disk9")));
    CFRelease(mediaName);
    char label[128];
    CHECK(IORegistryEntryGetName(dev, label) == KERN_SUCCESS &&
          !strcmp(label, "Setup RAM Disk Media"));
    char magic[4] = {0};
    CHECK(pread(fd, magic, 4, 32) == 4 && !memcmp(magic, "\0\0\0\0", 4));
    child = fork();
    CHECK(child >= 0);
    if (!child) {
        execl("/sbin/newfs_apfs", "newfs_apfs", "-v", "SetupProbe", "/dev/rdisk9", (char *)NULL);
        _exit(126);
    }
    CHECK(waitpid(child, &status, 0) == child);
    int nx = pread(fd, magic, 4, 32) == 4 && !memcmp(magic, "NXSB", 4);
    printf("apfs probe status %d superblock %d\n", status, nx);
#endif
    CHECK(!ioctl(fd, DKIOCEJECT));
    CHECK(!find_media());
    CHECK(stat("/dev/rdisk9", &st) == -1 && errno == ENOENT);
    CHECK(pread(fd, &value, 4, offset) == 4 && value == 0);
    close(fd);
    IOObjectRelease(dev);
    IOObjectRelease(drive);
    IOServiceClose(connection);
    IOObjectRelease(c);
    puts("setup test ejected and cleared");
#ifdef MINE_TEST_FORMAT
    CHECK(!status && nx);
#endif
    return 0;
}
