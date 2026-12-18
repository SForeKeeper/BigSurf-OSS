// Sampler.hpp (Field F1, #872): the rolling window's periodic readers. Every system access goes through Meter, one
// call per syscall or registry IPC, so the host tests count a sample's operations against its budget (the style of
// drivers/Display/tests/BudgetTests.hpp). While the display is on, the window thread (bigsurf-field.cpp) calls
// second() at 1 Hz and counters() every 5 s; while IODisplayWrangler reports the display off, it calls watch_edges()
// every 5 s instead so dark standby performs no GPU BAR0 MMIO (#1041). Nothing here runs on the frame path or in a kext.
#pragma once

#include "Window.hpp"

#include <cerrno>
#include <optional>

namespace bsf {

// A registry value flattened: numbers (booleans 1/0), strings; dictionaries as key.sub, arrays as key[i].
struct Value {
    bool is_num = false;
    double num = 0;
    std::string str;
};
using Props = std::map<std::string, Value>;

// One process's memory from proc_pid_rusage(RUSAGE_INFO_V4): phys_footprint is the figure Activity Monitor's Memory
// column and footprint(1) report, and the one the .spin and .ips reports of a watchdog timeout print. Bytes.
struct ProcMemory {
    int pid = 0;
    uint64_t footprint = 0, max_footprint = 0;   // ri_phys_footprint, ri_lifetime_max_phys_footprint
};

struct Meter {
    virtual ~Meter() = default;
    virtual int sysctl(const std::string &name, std::string &out) = 0;   // one sysctlbyname
    // One property of the first service of class `cls` ("" = the registry root), flattened into `into` under its
    // key: one IPC. ENOENT: no such service (the kext is not loaded); ENOATTR: no such key.
    virtual int property(const std::string &cls, const std::string &key, Props &into) = 0;
    virtual int cpu_ticks(std::vector<Ticks> &out) = 0;                    // one host_processor_info
    virtual int notify_state(const std::string &name, uint64_t &v) = 0;    // one notify_get_state
    // The memory of the process named `name` (another user's process needs root, which the recorder daemon has):
    // one proc_pid_rusage while the process found last time still runs, a process-table walk when it is gone (a
    // WindowServer restart). ESRCH: no such process.
    virtual int proc_memory(const std::string &name, ProcMemory &out) = 0;
};

inline std::optional<double> num(const Props &p, const std::string &k)
{
    auto it = p.find(k);
    if (it == p.end() || !it->second.is_num) return std::nullopt;
    return it->second.num;
}
inline std::string str(const Props &p, const std::string &k)
{
    auto it = p.find(k);
    return it == p.end() || it->second.is_num ? std::string() : it->second.str;
}

// The 5 s driver counters (late counters of #874's triggers, Wi-Fi traffic). Names checked against the drivers:
// SurfaceHIDDriver.cpp, SurfaceSerialHubDriver.cpp, kexts/BigSurfWiFi/src/ItlMld.cpp (set on the BigSurfWiFi
// controller).
struct CounterDef {
    const char *cls, *key, *name;
};
constexpr CounterDef kCounters[] = {
    {"SurfaceHIDDriver", "HIDInputLateReports", "hid_late"},
    {"SurfaceHIDDriver", "HIDReportCallLate", "hid_call_late"},
    {"SurfaceHIDDriver", "HIDInputDropped", "hid_dropped"},
    {"SurfaceSerialHubDriver", "SAMReceiveLateChunks", "sam_rx_late"},
    {"SurfaceSerialHubDriver", "SAMACKSendLate", "sam_ack_late"},
    {"SurfaceSerialHubDriver", "SAMRingDrops", "sam_ring_drops"},
    {"BigSurfWiFi", "TxDataCompleted", "wifi_tx"},
    {"BigSurfWiFi", "TxDataFailed", "wifi_tx_failed"},
    {"BigSurfWiFi", "RxDelivered", "wifi_rx"},
    {"BigSurfWiFi", "RecoveryRequests", "wifi_recovery"},
};
constexpr size_t kCounterCount = sizeof kCounters / sizeof kCounters[0];

inline std::optional<int> opt_int(const std::optional<double> &v)
{
    if (!v) return std::nullopt;
    return int(std::lround(*v));
}

class Sampler {
public:
    explicit Sampler(Meter &meter) : m(meter) {}

    // 1 Hz (#872): GPU power, the kext's per-CPU sample, host ticks, VM pressure. Budget: 3 + CPUs operations.
    Second second(double t, double up)
    {
        Second s;
        s.t = t;
        s.up = up;
        std::string text;
        gpu = m.sysctl("debug.bigsurfxe_gpu_power", text) ? GpuPower{} : parse_gpu_power(text);
        for (const auto &g : gpu.gts) {
            s.gt_mhz.push_back(g.ok ? int(g.act) : -1);
            int rc6 = -1;
            auto it = prev_res.find(g.gt);
            if (g.ok && it != prev_res.end() && up > prev_gpu_up) {
                const double us = double(delta32(it->second, g.residency)) * 1.28;
                rc6 = int(std::min(1000.0, us / ((up - prev_gpu_up) * 1e3)) + 0.5);
            }
            s.gt_rc6.push_back(rc6);
            if (g.ok) prev_res[g.gt] = g.residency;
        }
        prev_gpu_up = up;
        std::vector<Ticks> now;
        if (!m.cpu_ticks(now)) {
            for (size_t i = 0; i < now.size(); i++)
                s.load.push_back(i < ticks.size() ? load_permille(ticks[i], now[i]) : -1);
            ticks = now;
        }
        const size_t ncpu = ticks.size();
        cpu.assign(ncpu, CpuSample{});
        // BigSurfPowerSample<n>: absent without -bsp-telemetry; then only CPU 0 is asked, and again a minute later
        if (power_samples || up - power_checked >= 60) {
            power_checked = up;
            power_samples = false;
            for (size_t i = 0; i < ncpu; i++) {
                Props p;
                const std::string key = "BigSurfPowerSample" + std::to_string(i);
                if (m.property("", key, p)) break;
                power_samples = true;
                cpu[i] = parse_power_sample(str(p, key));
            }
        }
        for (size_t i = 0; i < ncpu; i++) {
            int mhz = -1, c0 = -1;
            if (!cpu[i].interval || !cpu_rates(cpu[i].d_aperf, cpu[i].d_mperf, cpu[i].d_tsc, cpu[i].base_mhz, mhz, c0))
                mhz = c0 = -1;
            s.mhz.push_back(mhz);
            s.c0.push_back(c0);
        }
        if (!m.sysctl("kern.memorystatus_vm_pressure_level", text) && text.size() >= 4) {
            int32_t v = 0;
            memcpy(&v, text.data(), 4);
            s.mp = v;
        }
        return s;
    }

    // 5 s (#872): the flip heads and the driver counters as deltas, and the two states that start a telemetry
    // sample early (display power, power source). A class that is absent is asked once per pass.
    Counters counters(double t, double up)
    {
        Counters c;
        c.t = t;
        c.up = up;
        std::string raw;
        FlipHeads h = m.sysctl("debug.bigsurfxe_display_flip_heads", raw) ? FlipHeads{} : parse_flip_heads(raw);
        if (h.ok && heads.ok) {
            c.d["flips0"] = delta32(heads.count[0], h.count[0]);
            c.d["failed0"] = delta32(heads.failed[0], h.failed[0]);
            uint64_t ext = 0, ext_failed = 0;
            for (int i = 1; i < 4; i++) { ext += delta32(heads.count[i], h.count[i]); ext_failed += delta32(heads.failed[i], h.failed[i]); }
            c.d["flips_ext"] = ext;
            c.d["failed_ext"] = ext_failed;
        }
        prev_heads = heads;
        heads = h;
        std::string absent;
        for (const auto &def : kCounters) {
            if (absent == def.cls) continue;
            Props p;
            int err = m.property(def.cls, def.key, p);
            if (err == ENOENT) { absent = def.cls; counter_prev.erase(def.name); continue; }
            auto v = num(p, def.key);
            if (err || !v || *v < 0) { counter_prev.erase(def.name); continue; }
            const uint64_t now = uint64_t(*v);
            auto it = counter_prev.find(def.name);
            uint64_t d = 0;
            if (it != counter_prev.end() && delta64(it->second, now, d)) c.d[def.name] = d;
            counter_prev[def.name] = now;
        }
        watch_edges();
        return c;
    }

    // 5 s dark-standby check: reads only display power and AC state from cached IORegistry entries (budget: <= 2 Meter
    // operations, tests/WindowTests.cpp test_standby_watch_edges). Not counters() or second(), because
    // debug.bigsurfxe_gpu_power reads 00:02.0 BAR0 MMIO (bsxe_sx_power) across the System Agent Fabric and holds
    // SAF_PLL, FABRIC_PLL and VNN_SOC_REQ awake (#1041).
    void watch_edges()
    {
        Props w;
        display_on = std::nullopt;
        if (!m.property("IODisplayWrangler", "IOPowerManagement", w))
            if (auto st = num(w, "IOPowerManagement.CurrentPowerState")) display_on = *st >= 3 ? 1 : 0;
        Props ps;
        ac = std::nullopt;
        if (!m.property("SAMPowerSource", "ExternalConnected", ps)) ac = opt_int(num(ps, "ExternalConnected"));
    }

    // Clears cached 1 Hz / 5 s snapshots and delta baselines when dark standby skips second() and counters(), so a
    // 300 s display-off take_reading() does not reuse stale lit GPU or flip state and the first lit pass after wake
    // seeds fresh baselines instead of wrapping the 32-bit RC6 counter after 5497 s (#1041). Keeps cpu.size() so
    // take_reading() still polls BigSurfPowerThermal<n> per core.
    void standby_skip()
    {
        gpu = GpuPower{};
        for (auto &c : cpu) c = CpuSample{};
        heads = prev_heads = FlipHeads{};
        ticks.clear();
        prev_res.clear();
        prev_gpu_up = 0;
        counter_prev.clear();
    }

    GpuPower gpu;
    std::vector<CpuSample> cpu;
    FlipHeads heads, prev_heads;
    std::optional<int> display_on, ac;   // from the latest counters() or watch_edges() pass

private:
    Meter &m;
    std::vector<Ticks> ticks;
    std::map<unsigned, uint64_t> prev_res;
    double prev_gpu_up = 0;
    bool power_samples = true;
    double power_checked = -1e9;
    std::map<std::string, uint64_t> counter_prev;
};

}  // namespace bsf
