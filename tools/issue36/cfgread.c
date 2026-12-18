/*
 * Periodic hardware PCI configuration reads of one device through IOPCIFamily's
 * diagnostics user client (#36). Each read calls the host bridge's
 * configRead16/32 directly (IOPCIDiagnosticsClient::externalMethod ->
 * owner->configReadNN, IOPCIBridge.cpp), the same AppleACPIPCI entry point as
 * AppleGPUWrangler's reads, which ends in ml_phys_read_data on the ECAM page.
 * Needs root and a nonzero debug boot-arg (PE_i_can_has_debugger).
 *
 * Reads only: vendor/device (0x00, 32 bit), device ID (0x02, 16 bit),
 * revision/class (0x08) and subsystem (0x2c): the registers GPUWrangler read
 * when it stalled. No config writes.
 *
 * usage: cfgread BUS DEV FN PERIOD_S DURATION_S
 * Output: "start <uptime_ns> wall_us <epoch_us> ...", then one line per read,
 * "read <uptime_ns> <offset> <width> <value> <latency_ns>",
 * then "summary reads=N max_ns=M over1ms=K".
 *
 * cc -arch x86_64 -mmacosx-version-min=26.0 -O2 -Wall cfgread.c -o cfgread -framework IOKit
 */
#include <IOKit/IOKitLib.h>
#include <mach/mach_time.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

/* IOPCIFamily IOKit/pci/IOPCIPrivate.h and IOPCIDevice.h (not in the public SDK). */
enum { kDiagClientType = 0x99000001, kDiagMethodRead = 0, kConfigSpace = 0 };
struct DiagParams {
    uint32_t options, spaceType, bitWidth, resv;
    uint64_t value;
    union {
        uint64_t addr64;
        struct {
            unsigned int offset : 16, function : 3, device : 5, bus : 8, segment : 16, reserved : 16;
        } pci;
    } address;
};
_Static_assert(sizeof(struct DiagParams) == 32, "IOPCIDiagnosticsParameters layout");

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int config_read(io_connect_t c, unsigned bus, unsigned dev, unsigned fn, unsigned off, unsigned width,
                       uint64_t *value)
{
    struct DiagParams p = {0};
    size_t out = sizeof(p);
    p.spaceType = kConfigSpace;
    p.bitWidth = width;
    p.address.pci.offset = off;
    p.address.pci.function = fn;
    p.address.pci.device = dev;
    p.address.pci.bus = bus;
    p.value = ~0ULL;
    kern_return_t kr = IOConnectCallStructMethod(c, kDiagMethodRead, &p, sizeof(p), &p, &out);
    *value = p.value;
    return kr;
}

int main(int argc, char **argv)
{
    if (argc != 6) {
        fprintf(stderr, "usage: %s BUS DEV FN PERIOD_S DURATION_S\n", argv[0]);
        return 2;
    }
    unsigned bus = strtoul(argv[1], 0, 0), dev = strtoul(argv[2], 0, 0), fn = strtoul(argv[3], 0, 0);
    double period = atof(argv[4]), duration = atof(argv[5]);
    io_service_t host = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleACPIPCI"));
    if (!host) {
        fprintf(stderr, "no AppleACPIPCI host bridge\n");
        return 1;
    }
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(host, mach_task_self(), kDiagClientType, &c);
    IOObjectRelease(host);
    if (kr) {
        fprintf(stderr, "IOServiceOpen diagnostics client: 0x%x (root and debug boot-arg needed)\n", kr);
        return 1;
    }
    static const struct { unsigned off, width; } regs[] = {{0x00, 32}, {0x02, 16}, {0x08, 32}, {0x2c, 32}};
    uint64_t start = now_ns(), end = start + (uint64_t)(duration * 1e9), reads = 0, over = 0, max = 0;
    struct timeval tv;
    gettimeofday(&tv, 0);
    printf("start %llu wall_us %llu pid %d target %02x:%02x.%x period_s %g duration_s %g\n", start, (unsigned long long)tv.tv_sec * 1000000ULL + tv.tv_usec, getpid(), bus, dev, fn,
           period, duration);
    for (uint64_t next = start; now_ns() < end; next += (uint64_t)(period * 1e9)) {
        for (unsigned i = 0; i < sizeof(regs) / sizeof(regs[0]); i++) {
            uint64_t value, t0 = now_ns();
            kr = config_read(c, bus, dev, fn, regs[i].off, regs[i].width, &value);
            uint64_t lat = now_ns() - t0;
            if (kr) {
                printf("error %llu 0x%02x %u 0x%x\n", t0, regs[i].off, regs[i].width, kr);
                continue;
            }
            reads++;
            over += lat > 1000000;
            if (lat > max) max = lat;
            printf("read %llu 0x%02x %u 0x%llx %llu\n", t0, regs[i].off, regs[i].width, value, lat);
        }
        fflush(stdout);
        uint64_t t = now_ns();
        if (next + (uint64_t)(period * 1e9) > t) usleep((useconds_t)((next + (uint64_t)(period * 1e9) - t) / 1000));
    }
    printf("summary reads=%llu max_ns=%llu over1ms=%llu\n", reads, max, over);
    IOServiceClose(c);
    return 0;
}
