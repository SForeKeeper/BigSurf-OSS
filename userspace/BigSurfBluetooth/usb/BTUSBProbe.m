// SPDX-License-Identifier: GPL-2.0-or-later
// bigsurf-btusb-probe: experiment E1a. Creates one IOUSBHostControllerInterface
// (one port, no device attached) through Apple's public IOUSBHost API, reports
// whether AppleUSBUserHCI accepted it, keeps it for a few seconds, then destroys
// it and exits. AppleUSBUserHCI accepts root clients when the system's SIP
// configuration permits it; this probe establishes whether that holds here.
#import <Foundation/Foundation.h>
#import <IOUSBHost/IOUSBHost.h>
#include <unistd.h>

int main(int argc, const char *argv[]) {
    @autoreleasepool {
        if (geteuid() != 0) { fprintf(stderr, "bigsurf-btusb-probe: must run as root\n"); return 2; }
        unsigned seconds = 5;
        if (argc == 2) seconds = (unsigned)strtoul(argv[1], NULL, 10);
        if (seconds < 1 || seconds > 30) { fprintf(stderr, "usage: bigsurf-btusb-probe [1..30 seconds]\n"); return 1; }
        const IOUSBHostCIMessage capabilities = {
            .control = (IOUSBHostCIMessageTypeControllerCapabilities << IOUSBHostCIMessageControlTypePhase)
                     | IOUSBHostCIMessageControlNoResponse | IOUSBHostCIMessageControlValid
                     | (1 << IOUSBHostCICapabilitiesMessageControlPortCountPhase),
            .data0 = (1 << IOUSBHostCICapabilitiesMessageData0CommandTimeoutThresholdPhase)
                   | (2 << IOUSBHostCICapabilitiesMessageData0ConnectionLatencyPhase),
            .data1 = 0};
        const IOUSBHostCIMessage port = {
            .control = (IOUSBHostCIMessageTypePortCapabilities << IOUSBHostCIMessageControlTypePhase)
                     | IOUSBHostCIMessageControlNoResponse | IOUSBHostCIMessageControlValid
                     | (1 << IOUSBHostCIPortCapabilitiesMessageControlPortNumberPhase),
            .data0 = ((500 / 8) << IOUSBHostCIPortCapabilitiesMessageData0MaxPowerPhase),
            .data1 = 0};
        NSMutableData *data = [NSMutableData dataWithBytes:&capabilities length:sizeof(capabilities)];
        [data appendBytes:&port length:sizeof(port)];
        __block unsigned commands = 0;
        NSError *error = nil;
        dispatch_queue_t queue = dispatch_queue_create("org.bigsurf.btusb.probe", DISPATCH_QUEUE_SERIAL);
        IOUSBHostControllerInterface *controller = [[IOUSBHostControllerInterface alloc]
            initWithCapabilities:data queue:queue interruptRateHz:0 error:&error
            commandHandler:^(IOUSBHostControllerInterface *c, IOUSBHostCIMessage command) {
                (void)c; ++commands;
                fprintf(stderr, "command type=%u\n",
                        (unsigned)((command.control & IOUSBHostCIMessageControlType) >> IOUSBHostCIMessageControlTypePhase));
            }
            doorbellHandler:^(IOUSBHostControllerInterface *c, IOUSBHostCIDoorbell *d, uint32_t n) { (void)c; (void)d; (void)n; }
            interestHandler:NULL];
        if (!controller) {
            printf("E1a result: refused domain=%s code=0x%lx (%s)\n", error.domain.UTF8String ?: "-",
                   (unsigned long)error.code, error.localizedDescription.UTF8String ?: "-");
            return 3;
        }
        printf("E1a result: created controller uuid=%s\n", controller.uuid.UUIDString.UTF8String ?: "-");
        fflush(stdout);
        sleep(seconds);
        __block unsigned seen = 0;
        dispatch_sync(queue, ^{ seen = commands; });
        [controller destroy];
        printf("E1a done: %u kernel commands received; controller destroyed\n", seen);
        return 0;
    }
}
