#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#import <Metal/Metal.h>
#import <dlfcn.h>
#include <stdio.h>

@protocol AcceleratorDevice <MTLDevice>
- (nullable instancetype)initWithAcceleratorPort:(mach_port_t)port;
@end

static id<MTLDevice> probe_metal_device(void) {
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device) {
        puts("macOS Metal probe: system device enumerated");
        return device;
    }

    // The clear test can exercise the backend independently of Metal's bundle discovery.
    puts("macOS Metal probe: system enumeration returned no device, testing the driver directly");
    const char *executable = "/Library/GPUBundles/reims-graphics.bundle/Contents/MacOS/reims-graphics";
    if (!dlopen(executable, RTLD_NOW | RTLD_LOCAL)) {
        printf("macOS Metal probe: plugin load failed: %s\n", dlerror());
        return nil;
    }
    Class renderer = NSClassFromString(@"RgfxMetalDevice");
    if (!renderer) {
        puts("macOS Metal probe: no RgfxMetalDevice class");
        return nil;
    }
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault,
                                                       IOServiceMatching("IOAccelerator"));
    if (!service) {
        puts("macOS Metal probe: no IOAccelerator service");
        return nil;
    }
    printf("macOS Metal probe: direct accelerator port %#x\n", service);
    device = [(id<AcceleratorDevice>)[renderer alloc] initWithAcceleratorPort:service];
    IOObjectRelease(service);
    return device;
}

#define MTLCreateSystemDefaultDevice probe_metal_device
#include "metalclear.m"
