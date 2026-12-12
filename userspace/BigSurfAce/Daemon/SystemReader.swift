// SPDX-License-Identifier: BSD-3-Clause
// The non-driver sources of the status pane: string sysctls, NVRAM variables
// (IODeviceTree:/options, as `nvram` reads them), properties of the registry
// root, and one small file. LiveSystem is the real one; host tests use a
// double. Nothing here mounts or reads an ESP, and nothing reads an MSR: the
// CPU temperature comes from the power kext's sysctl or registry readout.
import Foundation
import IOKit
import IOKit.ps

public enum SysctlRead: Equatable {
    case text(String)
    case missing             // ENOENT: the kext that registers it is not loaded or not configured
    case failed(Int32)       // any other errno
}

public enum SysctlBytes: Equatable {
    case data(Data)
    case missing             // ENOENT: the kext that registers it is not loaded or not configured
    case failed(Int32)       // any other errno
}

/// Per-CPU XNU statclock tick counters returned by `host_processor_info(..., PROCESSOR_CPU_LOAD_INFO, ...)`.
public struct CpuCoreTicks: Equatable, Sendable {
    public var user: UInt32
    public var system: UInt32
    public var idle: UInt32
    public var nice: UInt32

    public init(user: UInt32, system: UInt32, idle: UInt32, nice: UInt32 = 0) {
        self.user = user
        self.system = system
        self.idle = idle
        self.nice = nice
    }
}

public protocol SystemReader: AnyObject {
    func sysctlText(_ name: String) -> SysctlRead
    /// Binary (`CTLTYPE_OPAQUE`) sysctl readout, preserving embedded zero bytes (`debug.bigsurfxe_display_flip_heads`).
    func sysctlData(_ name: String) -> SysctlBytes
    /// An NVRAM variable as text (`GUID:name`, or a bare name for the Apple GUID), nil when absent.
    func nvram(_ name: String) -> String?
    func registryRootProperty(_ key: String) -> Any?
    /// The file's contents when it exists and is at most `limit` bytes.
    func file(_ path: String, limit: Int) -> Data?
    func now() -> Double
    /// mach_absolute_time in ns, the clock of the drivers' ...Ns readouts (SAMTelemetry uptimeNs).
    func uptimeNs() -> UInt64
    /// the descriptions IOPSCopyPowerSourcesInfo lists (what `pmset -g batt` prints), in its order.
    func powerSources() -> [[String: Any]]
    /// Per-CPU user/system/idle/nice tick counters from `host_processor_info(PROCESSOR_CPU_LOAD_INFO)`.
    func cpuCoreTicks() -> [CpuCoreTicks]?
}

public final class LiveSystem: SystemReader {
    public init() {}

    public func sysctlText(_ name: String) -> SysctlRead {
        var size = 0
        if sysctlbyname(name, nil, &size, nil, 0) != 0 { return errno == ENOENT ? .missing : .failed(errno) }
        // The text can grow between the two calls (a new disk line).
        var buffer = [CChar](repeating: 0, count: size + 256)
        var length = buffer.count
        if sysctlbyname(name, &buffer, &length, nil, 0) != 0 { return errno == ENOENT ? .missing : .failed(errno) }
        let bytes = buffer.prefix(length).prefix { $0 != 0 }.map { UInt8(bitPattern: $0) }
        return .text(String(decoding: bytes, as: UTF8.self))
    }

    public func sysctlData(_ name: String) -> SysctlBytes {
        var size = 0
        if sysctlbyname(name, nil, &size, nil, 0) != 0 { return errno == ENOENT ? .missing : .failed(errno) }
        guard size > 0 else { return .data(Data()) }
        var buffer = [UInt8](repeating: 0, count: size + 64)
        var length = buffer.count
        if sysctlbyname(name, &buffer, &length, nil, 0) != 0 { return errno == ENOENT ? .missing : .failed(errno) }
        return .data(Data(buffer.prefix(length)))
    }

    public func nvram(_ name: String) -> String? {
        let options = IORegistryEntryFromPath(kIOMainPortDefault, "IODeviceTree:/options")
        guard options != 0 else { return nil }
        defer { IOObjectRelease(options) }
        let value = IORegistryEntryCreateCFProperty(options, name as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
        return Self.text(value)
    }

    public func registryRootProperty(_ key: String) -> Any? {
        let root = IORegistryGetRootEntry(kIOMainPortDefault)
        guard root != 0 else { return nil }
        defer { IOObjectRelease(root) }
        return IORegistryEntryCreateCFProperty(root, key as CFString, kCFAllocatorDefault, 0)?.takeRetainedValue()
    }

    public func file(_ path: String, limit: Int) -> Data? {
        guard let h = FileHandle(forReadingAtPath: path) else { return nil }
        defer { try? h.close() }
        guard let data = try? h.read(upToCount: limit + 1), data.count <= limit else { return nil }
        return data
    }

    public func now() -> Double { Date().timeIntervalSince1970 }

    public func uptimeNs() -> UInt64 { clock_gettime_nsec_np(CLOCK_UPTIME_RAW) }

    public func powerSources() -> [[String: Any]] {
        guard let info = IOPSCopyPowerSourcesInfo()?.takeRetainedValue(),
              let list = IOPSCopyPowerSourcesList(info)?.takeRetainedValue() as? [CFTypeRef] else { return [] }
        return list.compactMap { IOPSGetPowerSourceDescription(info, $0)?.takeUnretainedValue() as? [String: Any] }
    }

    public func cpuCoreTicks() -> [CpuCoreTicks]? {
        var cpuCount: natural_t = 0
        var infoArray: processor_info_array_t?
        var infoCount: mach_msg_type_number_t = 0
        let host = mach_host_self()
        // `mach_host_self()` allocates a send-right user reference in `mach_task_self_` on every call,
        // and `host_processor_info` returns an out-of-line VM page that the caller owns.
        defer { mach_port_deallocate(mach_task_self_, host) }
        let kr = host_processor_info(host, PROCESSOR_CPU_LOAD_INFO, &cpuCount, &infoArray, &infoCount)
        guard kr == KERN_SUCCESS, let base = infoArray else { return nil }
        defer {
            let bytes = vm_size_t(infoCount) * vm_size_t(MemoryLayout<integer_t>.stride)
            vm_deallocate(mach_task_self_, vm_address_t(bitPattern: base), bytes)
        }
        let stride = Int(CPU_STATE_MAX)
        let count = Int(cpuCount)
        guard count > 0, count * stride <= Int(infoCount) else { return nil }
        var out: [CpuCoreTicks] = []
        out.reserveCapacity(count)
        for core in 0..<count {
            let offset = core * stride
            out.append(CpuCoreTicks(
                user: UInt32(bitPattern: base[offset + Int(CPU_STATE_USER)]),
                system: UInt32(bitPattern: base[offset + Int(CPU_STATE_SYSTEM)]),
                idle: UInt32(bitPattern: base[offset + Int(CPU_STATE_IDLE)]),
                nice: UInt32(bitPattern: base[offset + Int(CPU_STATE_NICE)])
            ))
        }
        return out
    }

    /// NVRAM values are OSData (OpenCore's variables) or OSString; trailing NULs dropped.
    static func text(_ value: Any?) -> String? {
        if let s = value as? String { return s }
        guard let d = value as? Data else { return nil }
        let bytes = d.prefix { $0 != 0 }
        return String(bytes: bytes, encoding: .utf8)
    }
}
