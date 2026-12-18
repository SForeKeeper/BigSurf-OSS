// D3.5: explicit provider, family get_config and the gated xe DEVICE_QUERY size probe.
#include <IOKit/IOKitLib.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../include/uapi/drm/drm.h"
#include "../include/uapi/drm/xe_drm.h"

int bsxe_headless_probe(void)
{
    io_service_t service = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("BigSurfAccel"));
    if (!service) { fprintf(stderr, "headless: BigSurfAccel absent\n"); return 3; }
    io_connect_t device = IO_OBJECT_NULL, drm = IO_OBJECT_NULL;
    uint8_t config[64] = {0};
    size_t size = sizeof(config);
    kern_return_t kr = IOServiceOpen(service, mach_task_self(), 5, &device);
    if (kr != KERN_SUCCESS) goto fail;
    kr = IOConnectCallStructMethod(device, 0, NULL, 0, config, &size);
    if (kr != KERN_SUCCESS || size != sizeof(config)) goto fail;
    kr = IOServiceOpen(service, mach_task_self(), 0x42535844u, &drm);
    if (kr != KERN_SUCCESS) goto fail;
    struct drm_xe_device_query query = {0};
    query.query = DRM_XE_DEVICE_QUERY_CONFIG;
    uint64_t cmd = DRM_IOCTL_XE_DEVICE_QUERY, error = 0;
    uint32_t count = 1;
    size_t query_size = sizeof(query);
    kr = IOConnectCallMethod(drm, 0, &cmd, 1, &query, sizeof(query), &error, &count, &query, &query_size);
    if (kr != KERN_SUCCESS || error || count != 1 || query_size != sizeof(query) || !query.size) goto fail;
    printf("{\"provider\":\"BigSurfAccel\",\"config\":\"");
    for (size_t i = 0; i < sizeof(config); ++i) printf("%02x", (unsigned int)config[i]);
    printf("\",\"query_size\":%u}\n", query.size);
    IOServiceClose(drm); IOServiceClose(device); IOObjectRelease(service);
    return 0;
fail:
    fprintf(stderr, "headless: failed kr=0x%x config_size=%zu\n", (unsigned int)kr, size);
    if (drm) IOServiceClose(drm);
    if (device) IOServiceClose(device);
    IOObjectRelease(service);
    return 3;
}
