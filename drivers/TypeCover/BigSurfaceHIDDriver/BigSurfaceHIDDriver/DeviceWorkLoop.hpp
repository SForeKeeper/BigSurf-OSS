// SPDX-License-Identifier: GPL-2.0-or-later
// #790: which work loop a SurfaceHIDDevice reports from getWorkLoop().
//
// IOHIDLibUserClient runs every external method, including a client's
// synchronous Get/SetReport, inside a command gate on its provider's
// getWorkLoop() (IOHIDFamily IOHIDLibUserClient.cpp start/externalMethod),
// for the whole SAM request. Nothing from SurfaceHIDDevice up overrides
// getWorkLoop (SurfaceHIDDriver, SurfaceHIDNub and SurfaceSerialHubDriver keep
// their loops private; SSH's IOACPIPlatformDevice and AppleACPIPlatformExpert
// define none), so that gate is IOPlatformExpertDevice's loop, and the hub's
// commandSleep releases only the hub's own gate.
// AppleUSBUserHCIUserClient puts its command gate on the same loop (its
// provider AppleUSBUserHCIResources sits on IOResources, whose getWorkLoop is
// the platform's), and runs commandWrite/interruptWrite/commandRead in it. A
// Flex pairing-channel request that took 9-16 s therefore held bigsurf-btusb
// in the kernel, the kernel's controller commands timed out and the bridge
// stopped (exception 5). The reverse holds too: handleReport closes the same
// gate, so any slow holder of the platform loop delays every keyboard and
// touchpad report until it lets go, and the queued reports then arrive in a
// burst (#863, where the touchscreen, on a loop of its own, kept working). Linux delivers input
// under the HID device's own driver_input_lock (hid-core.c __hid_input_report).
// Every cover HID device therefore owns its loop: a request or a delivery
// closes only that device's gate.
#ifndef DeviceWorkLoop_hpp
#define DeviceWorkLoop_hpp

namespace TypeCover {

// own is null only before attach() creates it.
template<class Loop>
Loop* deviceWorkLoop(Loop* own, Loop* inherited) { return own ? own : inherited; }

}

#endif /* DeviceWorkLoop_hpp */
