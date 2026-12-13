// Run in the single-program macos-full-abi session with a clean restore
// slice in /Library. Test startup before relying on a full launchd domain.
#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

int main(void) {
    const char *tool = "/Library/restore-slice-diskutil";
    if (chmod(tool, 0755)) return 2;
    // Exercise the Swift image command parser without creating a disk.
    execl(tool, "diskutil", "image", "attach", "--help", (char *)0);
    printf("diskutil exec error %d\n", errno);
    return 3;
}
