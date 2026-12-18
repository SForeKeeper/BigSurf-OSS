// Readouts.hpp (Field F2a, #881): the readout table of bigsurf-field. One row per readout: what it reads, when
// (phase A: in-process at the mark, inside the 1 s snap_ms target; phase B: background QoS after the reply, with the
// child-process readouts), what it costs, the issue that owns it and the named sets it belongs to (F8 requests name a
// set). `bigsurf-field readouts` prints it. A row whose kext, key or file is absent comes back
// `unavailable:<reason>` and never fails the snapshot.
//
// Every source below exists in this tree (sysctl declarations, setProperty sites, file paths), checked for #881:
//   debug.bigsurfxe_display_*      kexts/BigSurfXe/glue/xnu/display/bsxe_display_xnu.cpp:1330-1354
//   debug.bigsurfxe_* (service)    kexts/BigSurfXe/glue/xnu/service/ServiceSysctl.cpp:206-423
//   BigSurfXeDisplay               bsxe_display_xnu.cpp:961 (the display report; debug.bigsurfxe_display_report is
//                                  only the step integer, a write of 1 rewrites the property)
//   BigSurfPanelTiming             drivers/Display/BigSurfHeadFramebuffer.cpp, read by kexts/BigSurfAccel/src/AGDC.cpp:68
//   BigSurfFramebufferModes        drivers/Display/BigSurfFramebuffer.cpp:202
//   BigSurfAccelVRR, ...Requests   kexts/BigSurfAccel/src/Presentation.cpp:114,202 (on the head's framebuffer)
//   kern.bigsurf_power.status      kexts/BigSurfPower/BigSurfPower.cpp:689; BigSurfPower{Sample,Residency,Thermal}<n>
//                                  :446-462, BigSurfPowerPackage :472, BigSurfPowerEngine :725 (registry root)
//   kern.bigsurf_sched.*           kexts/BigSurfSched/BigSurfSched.cpp:1063-1083
//   kern.bigsurf_watchdog.*        kexts/BigSurfWatchdog/BigSurfWatchdog.cpp:893-898
//   UART* / SAM* / HID*            VoodooUARTController, SurfaceSerialHubDriver (SAMRecentEvents :2177,
//                                  TypeCoverConnected :1868), SurfaceHIDDriver (HIDInputLateReports :62)
//   TouchBridgeFrames              drivers/LPSS/HID/TrackpadTouch.cpp:24 (class BigSurfTouchBridge)
//   DeviceInterruptCount, ResetCompletionCount   drivers/LPSS/I2C/Qualification/BigSurfI2CQualification.cpp:85,96
//   BigSurfLPSS* / BigSurfI2C*     VoodooI2CPCIController.cpp, VoodooI2CControllerDriver.cpp, LPSS/HID/VoodooI2CHIDDevice.cpp
//   Wi-Fi                          BigSurfWiFi, ItlMld, MldTransport (kexts/BigSurfWiFi/src); Bluetooth: BigSurfBluetooth
//   SAMPowerSource, SAMTelemetry   drivers/SAMClients/SAMPowerSource.hpp:5, SAMTelemetry.cpp:317 ("Telemetry")
//   /tmp/nvmtl.log, /tmp/nvmtl-passtime-request   userspace/BigSurfMetal/plugin/nvmtl_log_open.h:1, nvmtl_vk.c:6123
//   shader store, spool, .nvmtl-fail.*            nvmtl_shader_store.h:21,26, nvmtl_route_fail.h:23
//   /Library/Logs/BigSurf/shaderfill.log          tools/stage-metal-plugin.py:44
//   /Library/Logs/BigSurf/xe-tdr/tdr-capture-*    userspace/BigSurfWatchdog/bigsurf-heartbeat.c:12, tdr_spool.h:24
//   /Library/GPUBundles/BigSurfMTLDriver.bundle   tools/provision.py:96 (GPU_BUNDLE)
// Left out: kern.bigsurf_sched.trace (per CPU only after a bss::TraceRequest write: F1 reads it), the frontmost app's
// bundle id (F2b's touch agent reports the frontmost app; a root daemon has no session to ask).
#pragma once

#include <cstddef>
#include <cstring>
#include <string>

namespace bsf {

enum class Kind {
    SysctlText,    // sysctlbyname, NUL-terminated text
    SysctlBin,     // sysctlbyname, raw bytes
    SysctlInt,     // sysctlbyname, an int
    SysctlSwap,    // vm.swapusage (struct xsw_usage)
    Registry,      // every service matching the class: its properties filtered by `keys`, as JSON
    RegistryRoot,  // the registry root's properties filtered by `keys`
    FileTail,      // the last `max` bytes of a file
    Listing,       // names, sizes and mtimes in a directory (`keys`: name prefix; `max` entries, newest first)
    Mach,          // an in-process Mach or libproc reading named by `source`
    Command,       // a child process: `source` is argv separated by '|', with placeholders
    Socket,        // one request to a local daemon socket: `source` is "path|request"
    Touch,         // a probe: update a file's mtime (the Metal pass timer's request)
};

enum class Phase { A, B };

struct Readout {
    const char *name;
    Kind kind;
    const char *source;
    const char *keys;      // Registry: "Key", "Prefix*", "-Excluded"; comma separated; "" all
    Phase phase;
    const char *cost;
    const char *issue;     // the issue that owns the readout (a trigger on it files under this issue)
    const char *sets;      // named sets, comma separated
    const char *out;       // file under snap/ (phase A) or post/ (phase B)
    const char *only;      // categories the readout runs for ("" every mark)
    size_t max;            // FileTail bytes, Listing entries, Command timeout s
    int delay_s;           // phase B: seconds after the mark tick before it runs
};

// Placeholders in Command sources: {pid:<process name>}, {pid:front}, {out} (the output file), {log_start} and
// {log_end} (local "YYYY-MM-DD HH:MM:SS", 600 s before and 30 s after the mark).
inline constexpr Readout kReadouts[] = {
    // display: flip timing from the kernel ring, frozen before any probe runs
    {"flips", Kind::SysctlBin, "debug.bigsurfxe_display_flips", "", Phase::A, "one 256 KiB copy", "#118",
     "core,lag,display", "flips.bin", "", 0, 0},
    {"flip-heads", Kind::SysctlBin, "debug.bigsurfxe_display_flip_heads", "", Phase::A, "64 B", "#705",
     "core,lag,display", "flip-heads.bin", "", 0, 0},
    {"cursor-times", Kind::SysctlBin, "debug.bigsurfxe_cursor_times", "", Phase::A, "one copy", "#763",
     "lag,display,input", "cursor-times.bin", "", 0, 0},
    {"vblanks", Kind::SysctlBin, "debug.bigsurfxe_display_vblanks", "", Phase::A, "one copy", "#41",
     "lag,display", "vblanks.bin", "", 0, 0},
    {"display-step", Kind::SysctlInt, "debug.bigsurfxe_display_report", "", Phase::A, "0", "#41", "display",
     "display-step.txt", "", 0, 0},
    {"display-report", Kind::Registry, "BigSurfXe", "BigSurfXeDisplay", Phase::A, "registry read", "#41",
     "core,display", "display-report.json", "", 0, 0},
    {"framebuffer", Kind::Registry, "IOFramebuffer", "BigSurf*,IOFBCurrentPixelClock,IOFBCurrentPixelCount",
     Phase::A, "registry read", "#41", "core,lag,display", "framebuffer.json", "", 0, 0},
    {"display-params", Kind::Registry, "IODisplay", "IODisplayParameters", Phase::A, "registry read", "#41",
     "display,battery", "display-params.json", "", 0, 0},
    {"display-power", Kind::Registry, "IODisplayWrangler", "IOPowerManagement", Phase::A, "registry read", "#41",
     "display,battery", "display-power.json", "", 0, 0},
    // GPU
    {"xe-state", Kind::SysctlText, "debug.bigsurfxe_state", "", Phase::A, "0", "#48", "core,lag,display,crash",
     "xe-state.txt", "", 0, 0},
    {"xe-summary", Kind::SysctlText, "debug.bigsurfxe_summary", "", Phase::A, "0", "#48", "core,lag,crash",
     "xe-summary.txt", "", 0, 0},
    {"xe-log", Kind::SysctlText, "debug.bigsurfxe_log", "", Phase::A, "one 256 KiB copy", "#704",
     "core,lag,display,crash", "xe-log.txt", "", 0, 0},
    {"xe-first-tdr", Kind::SysctlText, "debug.bigsurfxe_first_tdr", "", Phase::A, "0", "#48", "core,crash",
     "xe-first-tdr.txt", "", 0, 0},
    {"xe-tdr-capture", Kind::SysctlText, "debug.bigsurfxe_tdr_capture", "", Phase::A,
     "0 (read only; the heartbeat clears it)", "#48", "crash", "xe-tdr-capture.txt", "", 0, 0},
    {"xe-clients", Kind::SysctlText, "debug.bigsurfxe_clients", "", Phase::A, "0", "#48", "lag,crash",
     "xe-clients.txt", "", 0, 0},
    {"xe-uapi-stats", Kind::SysctlBin, "debug.bigsurfxe_uapi_stats", "", Phase::A, "0", "#48", "lag",
     "xe-uapi-stats.bin", "", 0, 0},
    {"xe-exec-phases", Kind::SysctlText, "debug.bigsurfxe_exec_phases", "", Phase::A, "0", "#48", "lag",
     "xe-exec-phases.txt", "", 0, 0},
    {"xe-stale-refs", Kind::SysctlText, "debug.bigsurfxe_stale_refs", "", Phase::A, "0", "#48", "crash",
     "xe-stale-refs.txt", "", 0, 0},
    {"gpu-power", Kind::SysctlText, "debug.bigsurfxe_gpu_power", "", Phase::A, "1 sysctl", "#48",
     "core,lag,battery", "gpu-power.txt", "", 0, 0},
    // Metal plugin and shader store
    {"nvmtl-log", Kind::FileTail, "/tmp/nvmtl.log", "", Phase::A, "file read", "#48", "core,lag,crash",
     "nvmtl.log", "", 262144, 0},
    {"shader-state", Kind::FileTail, "/Library/GPUBundles/BigSurfShaderStore/state.json", "", Phase::A,
     "file read", "#48", "core,lag", "shader-state.json", "", 65536, 0},
    {"shader-nir-state", Kind::FileTail, "/Library/GPUBundles/BigSurfShaderStore/nir-state.json", "", Phase::A,
     "file read", "#48", "core,lag", "shader-nir-state.json", "", 65536, 0},
    {"shader-store", Kind::Listing, "/Library/GPUBundles/BigSurfShaderStore", "", Phase::A, "listing", "#48",
     "lag", "shader-store.txt", "", 200, 0},
    {"shaderfill-log", Kind::FileTail, "/Library/Logs/BigSurf/shaderfill.log", "", Phase::A, "file read", "#48",
     "lag", "shaderfill.log", "", 32768, 0},
    {"nir-refusals", Kind::Listing, "/private/var/tmp/BigSurfShaderSpool", ".nvmtl-fail.", Phase::A, "listing",
     "#869", "crash,lag", "nir-refusals.txt", "", 50, 0},
    {"metal-plugin", Kind::Mach, "macho-uuid:/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver",
     "", Phase::A, "file header read", "#48", "core,lag,crash", "metal-plugin.txt", "", 0, 0},
    // stalls: the recorder's own log (the 50 ms loop of this daemon)
    {"stall-log", Kind::FileTail, "/var/log/bigsurf-stall/stall.log", "", Phase::A, "file read", "#502",
     "core,lag,input", "stall.log", "", 262144, 0},
    // Type Cover, SAM, UART (typecover-stall readouts of b10f157b)
    {"uart", Kind::Registry, "VoodooUARTController", "UART*", Phase::A, "registry read (counters computed at the read)",
     "#863", "input", "uart.json", "", 0, 0},
    {"sam", Kind::Registry, "SurfaceSerialHubDriver", "SAM*,TypeCoverConnected", Phase::A, "registry read", "#863",
     "core,input,battery", "sam.json", "", 0, 0},
    {"cover-hid", Kind::Registry, "SurfaceHIDDriver", "HID*", Phase::A, "registry read", "#863", "input",
     "cover-hid.json", "", 0, 0},
    // touch, pen, LPSS
    {"touch", Kind::Registry, "BigSurfTouchBridge", "TouchBridgeFrames,TouchBridgeTapClicks,TouchBridgeSystemTaps", Phase::A, "registry read", "#53", "input",
     "touch.json", "", 0, 0},
    {"i2c-qualification", Kind::Registry, "BigSurfI2CQualification",
     "DeviceInterruptCount,ResetCompletionCount,GPIOInterruptCount", Phase::A, "registry read", "#53", "input",
     "i2c-qualification.json", "", 0, 0},
    {"lpss", Kind::Registry, "VoodooI2CController", "BigSurfLPSS*,BigSurfI2C*", Phase::A, "registry read", "#53",
     "input", "lpss.json", "", 0, 0},
    {"i2c-hid", Kind::Registry, "BigSurfI2CHIDDevice", "BigSurfLPSS*,BigSurfI2C*", Phase::A, "registry read", "#53",
     "input", "i2c-hid.json", "", 0, 0},
    // Wi-Fi and Bluetooth: every property except scan results
    {"wifi", Kind::Registry, "BigSurfWiFi", "-Scan", Phase::A, "registry read", "#58", "core,network",
     "wifi.json", "", 0, 0},
    {"wifi-mld", Kind::Registry, "ItlMld", "-Scan", Phase::A, "registry read", "#58", "network", "wifi-mld.json", "",
     0, 0},
    {"wifi-transport", Kind::Registry, "MldTransport", "-Scan", Phase::A, "registry read", "#58", "network",
     "wifi-transport.json", "", 0, 0},
    {"bluetooth", Kind::Registry, "BigSurfBluetooth", "", Phase::A, "registry read", "#63", "core,network",
     "bluetooth.json", "", 0, 0},
    // CPU power and scheduler
    {"power-root", Kind::RegistryRoot, "",
     "BigSurfPowerSample*,BigSurfPowerThermal*,BigSurfPowerResidency*,BigSurfPowerPackage,BigSurfPowerEngine",
     Phase::A, "registry-root read", "#338", "core,lag,battery", "power-root.json", "", 0, 0},
    {"power-status", Kind::SysctlText, "kern.bigsurf_power.status", "", Phase::A, "0", "#38", "core,lag,battery",
     "power-status.txt", "", 0, 0},
    {"sched-status", Kind::SysctlText, "kern.bigsurf_sched.status", "", Phase::A, "0", "#116", "core,lag",
     "sched-status.txt", "", 0, 0},
    {"sched-guard", Kind::SysctlText, "kern.bigsurf_sched.guard", "", Phase::A, "0", "#116", "core,lag",
     "sched-guard.txt", "", 0, 0},
    {"sched-stats", Kind::SysctlBin, "kern.bigsurf_sched.stats", "", Phase::A, "0 (root)", "#116", "lag",
     "sched-stats.bin", "", 0, 0},
    {"sched-policy", Kind::SysctlBin, "kern.bigsurf_sched.policy", "", Phase::A, "0 (root)", "#116", "lag",
     "sched-policy.bin", "", 0, 0},
    {"cpu-ticks", Kind::Mach, "cpu-ticks", "", Phase::A, "host_processor_info", "#871", "core,lag,battery",
     "cpu-ticks.json", "", 0, 0},
    {"vm", Kind::Mach, "vm", "", Phase::A, "host_statistics64", "#871", "core,lag", "vm.json", "", 0, 0},
    {"vm-pressure", Kind::SysctlInt, "kern.memorystatus_vm_pressure_level", "", Phase::A, "0", "#871", "core,lag",
     "vm-pressure.txt", "", 0, 0},
    {"swap", Kind::SysctlSwap, "vm.swapusage", "", Phase::A, "0", "#871", "core,lag", "swap.json", "", 0, 0},
    // battery, AC, EC, posture
    {"battery", Kind::Registry, "SAMPowerSource", "", Phase::A, "registry read (no SAM traffic)", "#713",
     "core,battery", "battery.json", "", 0, 0},
    {"sam-telemetry", Kind::Registry, "SAMTelemetry", "", Phase::A, "registry read (no SAM traffic)", "#49",
     "core,battery", "sam-telemetry.json", "", 0, 0},
    // watchdog, crash and TDR files
    {"watchdog", Kind::SysctlText, "kern.bigsurf_watchdog.status", "", Phase::A, "0", "#34", "core,crash",
     "watchdog.txt", "", 0, 0},
    {"watchdog-disk", Kind::SysctlText, "kern.bigsurf_watchdog.disk", "", Phase::A, "0", "#34", "crash",
     "watchdog-disk.txt", "", 0, 0},
    {"tdr-files", Kind::Listing, "/Library/Logs/BigSurf/xe-tdr", "tdr-capture-", Phase::A, "listing", "#48",
     "crash", "tdr-files.txt", "", 50, 0},
    {"crash-reports", Kind::Listing, "/Library/Logs/DiagnosticReports", "", Phase::A, "listing", "#871", "crash",
     "crash-reports.txt", "", 100, 0},
    {"user-crash-reports", Kind::Listing, "~console/Library/Logs/DiagnosticReports", "", Phase::A, "listing",
     "#871", "crash", "user-crash-reports.txt", "", 100, 0},
    {"console", Kind::Mach, "console", "", Phase::A, "stat", "#871", "core", "console.txt", "", 0, 0},
    // phase B: background QoS, child processes
    {"ws-sample", Kind::Command, "/usr/bin/sample|{pid:WindowServer}|1|-mayDie|-file|{out}", "", Phase::B,
     "one 1 s sample", "#502", "core,lag,display", "ws.sample", "", 30, 0},
    {"front-sample", Kind::Command, "/usr/bin/sample|{pid:front}|1|-mayDie|-file|{out}", "", Phase::B,
     "one 1 s sample", "#871", "core,lag", "front.sample", "", 30, 0},
    {"processes", Kind::Mach, "processes", "", Phase::B, "2 proc_pid_rusage passes 1 s apart", "#871",
     "core,lag,battery", "processes.json", "", 0, 0},
    {"metal-loaded", Kind::Command, "/usr/sbin/lsof|-n|-P|-Fn|-p|{pid:WindowServer}", "BigSurfMTLDriver", Phase::B,
     "one lsof", "#48", "core,lag,crash", "metal-loaded.txt", "", 30, 0},
    {"schedd", Kind::Socket, "/var/run/bigsurf-schedd.sock|status", "", Phase::B, "one request", "#116",
     "core,lag", "schedd-status.txt", "", 5, 0},
    {"pmset", Kind::Command, "/usr/bin/pmset|-g", "", Phase::B, "one pmset", "#38", "core,battery", "pmset.txt", "",
     20, 0},
    {"pmset-batt", Kind::Command, "/usr/bin/pmset|-g|batt", "", Phase::B, "one pmset", "#38", "core,battery",
     "pmset-batt.txt", "", 20, 0},
    {"pmset-therm", Kind::Command, "/usr/bin/pmset|-g|therm", "", Phase::B, "one pmset", "#38", "core,lag,battery",
     "pmset-therm.txt", "", 20, 0},
    {"pmset-assertions", Kind::Command, "/usr/bin/pmset|-g|assertions", "", Phase::B, "one pmset", "#38",
     "battery", "pmset-assertions.txt", "", 20, 0},
    {"metal-passtime", Kind::Touch, "/tmp/nvmtl-passtime-request", "", Phase::B,
     "probe: arms the Metal pass timer for 400 passes", "#48", "lag", "metal-passtime.txt", "lag", 0, 0},
    {"log", Kind::Command,
     "/usr/bin/log|show|--style|compact|--start|{log_start}|--end|{log_end}|--predicate|subsystem BEGINSWITH "
     "\"org.bigsurf\" OR process BEGINSWITH \"bigsurf\" OR senderImagePath CONTAINS[c] \"bigsurf\"",
     "", Phase::B, "one log show (background QoS)", "#871", "core,lag,input,display,network,battery,audio,crash",
     "log.txt", "", 180, 30},
    {"nvmtl-log-after", Kind::FileTail, "/tmp/nvmtl.log", "", Phase::B, "file read", "#48", "lag",
     "nvmtl-after.log", "", 262144, 30},
};

inline constexpr size_t kReadoutCount = sizeof(kReadouts) / sizeof(kReadouts[0]);

inline const char *phase_name(Phase p) { return p == Phase::A ? "A" : "B"; }

inline const char *kind_name(Kind k)
{
    switch (k) {
    case Kind::SysctlText: return "sysctl";
    case Kind::SysctlBin: return "sysctl -b";
    case Kind::SysctlInt: return "sysctl int";
    case Kind::SysctlSwap: return "sysctl xsw_usage";
    case Kind::Registry: return "registry";
    case Kind::RegistryRoot: return "registry root";
    case Kind::FileTail: return "file";
    case Kind::Listing: return "listing";
    case Kind::Mach: return "in-process";
    case Kind::Command: return "child";
    case Kind::Socket: return "socket";
    case Kind::Touch: return "probe";
    }
    return "?";
}

// true when `set` is one of the readout's comma-separated sets
inline bool in_list(const char *list, const std::string &item)
{
    const char *p = list;
    while (*p) {
        const char *e = strchr(p, ',');
        size_t n = e ? size_t(e - p) : strlen(p);
        if (n == item.size() && !strncmp(p, item.data(), n)) return true;
        if (!e) break;
        p = e + 1;
    }
    return false;
}

}  // namespace bsf
