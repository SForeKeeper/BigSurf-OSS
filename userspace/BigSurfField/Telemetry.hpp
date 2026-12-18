// Telemetry.hpp (Field F6, #877): the long-running recorder's pure parts. One compact JSON line per 30 s while the
// display is on and per 300 s while it is off, event lines for the changes that start a new segment, daily files
// gzipped at rotation and evicted oldest first past the budget. bigsurf-field.cpp reads (Sampler.hpp), writes and
// compresses; this file decides.
#pragma once

#include "Sampler.hpp"

#include <algorithm>
#include <array>

namespace bsf {

// What one telemetry period read. Unset optionals were not readable and stay out of the line: a failed battery
// poll (SampleValid false) is no battery reading, never an empty battery (#713).
struct Reading {
    double t = 0, up = 0;
    // SAMPowerSource (IOPMPowerSource keys, SAMPowerSource.cpp)
    std::optional<int> ac, charging, cur_mah, max_mah, mv, ma, cycles;
    // SAMTelemetry `Telemetry` (SAMTelemetry.cpp)
    std::optional<int> mwh, full_mwh, design_mwh, rate, state_bits, fan_rpm, posture;
    std::optional<double> sam_c_max;
    // kern.bigsurf_sched.energy (root): MSR 0x606 unit and 32-bit RAPL counters (0x611 package, 0x639 cores,
    // 0x641 GT, 0x64d PSys where non-zero, #907)
    std::optional<uint64_t> msr606, msr611, msr639, msr641, msr64d;
    // BigSurfPowerPackage / BigSurfPowerThermal<n> (registry root, -bsp-telemetry)
    std::optional<int> pkg_mw, pkg_c, core_c_max;
    // kern.bigsurf_power.status
    std::optional<int> capped, trips, engine_c;
    std::string power_mode;
    // BigSurfPowerSample<n> raw counters, from the latest 1 Hz read
    std::vector<CpuSample> cpu;
    // BigSurfPowerResidency0_4 / 0_5 raw (package C6 and C10, TSC rate), with CPU 0's TSC of the same publish
    std::optional<uint64_t> pkgc6, pkgc10;
    // debug.bigsurfxe_gpu_power, from the latest 1 Hz read
    GpuPower gpu;
    // display: BigSurfPanelTiming (IOFramebuffer), IODisplayParameters brightness (IODisplay), IODisplayWrangler
    // power state, flip heads (latest 5 s read)
    std::optional<double> hz;
    std::optional<int> brightness, display_on;
    FlipHeads heads;
    // Wi-Fi (BigSurfWiFi controller, MldTransport), Bluetooth (BigSurfBluetooth)
    std::optional<int> wifi_link, wifi_kbps, wifi_roams, wifi_hold, wifi_c;
    std::string wifi_stage, wifi_recovery, wifi_ps, bt_power;
    // cover, lid, thermal pressure, wake, hibernation
    std::optional<int> cover, clamshell, thermal_pressure, hibernations;
    std::optional<double> waketime;
    // scheduler (every 300 s): kern.bigsurf_sched.stats header, mode from .status
    std::optional<uint64_t> sched_calls, sched_violations;
    std::string sched_mode;
    // foreground app class from the touch agent socket (#909); empty when unknown (bundle ID never reaches here)
    std::string app;
    // memory growth (#1055): WindowServer's footprint, bytes, with its pid so a restart shows as a new pid
    std::optional<int> ws_pid;
    std::optional<uint64_t> ws_fp, ws_fp_max;
    // BigSurfXe's BigSurfXeUapi counters, for every xe client together: BOs live and their bytes, TTM pages
    // allocated (ttm_tt.c ttm_pages_allocated), NullMoth pool pages handed out, bytes of BOs mapped into processes,
    // NullMoth malloc bytes in use (all types), open xe files. Pages are 4 KiB.
    std::optional<uint64_t> xe_bo, xe_bo_bytes, xe_ttm_pages, xe_pool_pages, xe_umap_bytes, xe_kmalloc_bytes, xe_files;
    // free physical memory (vm.page_free_count, 4 KiB pages) and kern.memorystatus_vm_pressure_level (1 normal,
    // 2 warning, 4 critical)
    std::optional<uint64_t> free_pages;
    std::optional<int> vm_pressure;
};

// Exact foreground app classes accepted on `/var/run/bigsurf-field.sock` and recorded in telemetry (#909).
inline const char *const kAppClasses[] = {"browser", "dev", "media", "office", "terminal", "game", "system", "other"};

inline bool valid_app_class(const std::string &c)
{
    for (const char *k : kAppClasses)
        if (c == k) return true;
    return false;
}

// Package and per-domain RAPL counters from one kern.bigsurf_sched.energy read (#907). Optional domains
// (0x639 cores, 0x641 GT, 0x64d PSys) are kept only when non-zero in bits 31:0 (Linux rapl_check_domain).
inline void read_energy(Meter &m, Reading &r)
{
    std::string text;
    if (!m.sysctl("kern.bigsurf_sched.energy", text) && text.find("fault") == std::string::npos) {
        uint64_t a = 0, b = 0, v = 0;
        if (kv_u64(text, "msr606", a) && kv_u64(text, "msr611", b)) {
            r.msr606 = a;
            r.msr611 = b;
            if (kv_u64(text, "msr639", v) && uint32_t(v) != 0) r.msr639 = uint32_t(v);
            if (kv_u64(text, "msr641", v) && uint32_t(v) != 0) r.msr641 = uint32_t(v);
            if (kv_u64(text, "msr64d", v) && uint32_t(v) != 0) r.msr64d = uint32_t(v);
        }
    }
}

// Firmware power-save state from BigSurfWiFi's FirmwarePowerSave property (#908); empty when the kext is
// absent or predates the property.
inline void read_wifi_ps(Meter &m, Reading &r)
{
    Props wf;
    if (!m.property("BigSurfWiFi", "FirmwarePowerSave", wf)) r.wifi_ps = str(wf, "FirmwarePowerSave");
}

// Memory growth (#1055): WindowServer's footprint, the xe driver's buffer and page counters, free memory. 4 Meter
// operations, none of them GPU MMIO: proc_pid_rusage, one registry property the driver republishes when a counter
// changes (BigSurfXe uapiMonitorTick, 1 Hz while the userspace window is open), two sysctls. Safe while the display is
// off (#1041).
inline void read_memory(Meter &m, Reading &r)
{
    ProcMemory pm;
    if (!m.proc_memory("WindowServer", pm)) {
        r.ws_pid = pm.pid;
        r.ws_fp = pm.footprint;
        r.ws_fp_max = pm.max_footprint;
    }
    Props u;
    if (!m.property("BigSurfXe", "BigSurfXeUapi", u)) {
        auto get = [&](const char *k) -> std::optional<uint64_t> {
            auto v = num(u, std::string("BigSurfXeUapi.") + k);
            if (!v || *v < 0) return std::nullopt;
            return uint64_t(*v);
        };
        r.xe_bo = get("bo-live");
        r.xe_bo_bytes = get("bo-bytes-live");
        r.xe_ttm_pages = get("ttm-pages-live");
        r.xe_pool_pages = get("page-pool-live");
        r.xe_umap_bytes = get("umap-bytes-live");
        r.xe_files = get("xe-files-live");
        const std::string mk = "BigSurfXeUapi.malloc-inuse.";
        uint64_t sum = 0;
        bool any = false;
        for (auto it = u.lower_bound(mk); it != u.end() && it->first.compare(0, mk.size(), mk) == 0; ++it)
            if (it->second.is_num && it->second.num >= 0) {
                sum += uint64_t(it->second.num);
                any = true;
            }
        if (any) r.xe_kmalloc_bytes = sum;
    }
    std::string text;
    if (!m.sysctl("vm.page_free_count", text) && text.size() >= 4) {
        uint32_t v = 0;
        memcpy(&v, text.data(), 4);
        r.free_pages = v;
    }
    if (!m.sysctl("kern.memorystatus_vm_pressure_level", text) && text.size() >= 4) {
        int32_t v = 0;
        memcpy(&v, text.data(), 4);
        r.vm_pressure = v;
    }
}

// One telemetry period; `sched` adds the scheduler's counters (every 300 s). Reuses the window's latest 1 Hz GPU and
// CPU reads, flip heads and display state (Sampler) instead of reading them again. Budget: <= 45 Meter operations
// on an 8-CPU machine (tests/WindowTests.cpp test_reading_budget_and_reuse).
inline Reading take_reading(Meter &m, const Sampler &s, double t, double up, bool sched)
{
    Reading r;
    r.t = t;
    r.up = up;
    Props p;
    if (!m.property("SAMPowerSource", "SampleValid", p) && num(p, "SampleValid").value_or(0) != 0) {
        const char *keys[] = {"ExternalConnected", "IsCharging", "CurrentCapacity", "MaxCapacity", "Voltage",
                              "Amperage", "CycleCount"};
        for (const char *k : keys) m.property("SAMPowerSource", k, p);
        r.ac = opt_int(num(p, "ExternalConnected"));
        r.charging = opt_int(num(p, "IsCharging"));
        r.cur_mah = opt_int(num(p, "CurrentCapacity"));
        r.max_mah = opt_int(num(p, "MaxCapacity"));
        r.mv = opt_int(num(p, "Voltage"));
        r.ma = opt_int(num(p, "Amperage"));
        r.cycles = opt_int(num(p, "CycleCount"));
    }
    Props tl;
    if (!m.property("SAMTelemetry", "Telemetry", tl)) {
        if (num(tl, "Telemetry.StatusValid").value_or(0)) {
            if (str(tl, "Telemetry.CapacityUnit") == "mWh") r.mwh = opt_int(num(tl, "Telemetry.RemainingCapacity"));
            r.rate = opt_int(num(tl, "Telemetry.RateMagnitude"));
            r.state_bits = opt_int(num(tl, "Telemetry.StateBits"));
        }
        if (num(tl, "Telemetry.InformationValid").value_or(0) && str(tl, "Telemetry.CapacityUnit") == "mWh") {
            r.full_mwh = opt_int(num(tl, "Telemetry.FullCapacity"));
            r.design_mwh = opt_int(num(tl, "Telemetry.DesignCapacity"));
        }
        if (num(tl, "Telemetry.FanValid").value_or(0)) r.fan_rpm = opt_int(num(tl, "Telemetry.FanRPM"));
        if (num(tl, "Telemetry.PostureValid").value_or(0)) r.posture = opt_int(num(tl, "Telemetry.PostureState"));
        for (int i = 0; i < 16; i++) {
            // MilliCelsius is signed decimal text (SAMTelemetry.cpp)
            std::string mc = str(tl, "Telemetry.Temperatures[" + std::to_string(i) + "].MilliCelsius");
            if (mc.empty()) continue;
            double c = strtod(mc.c_str(), nullptr) / 1000.0;
            if (!r.sam_c_max || c > *r.sam_c_max) r.sam_c_max = c;
        }
    }
    read_energy(m, r);
    std::string text;
    Props root;
    if (!m.property("", "BigSurfPowerPackage", root)) {
        const std::string pk = str(root, "BigSurfPowerPackage");
        double v = 0;
        if (kv_num(pk, "power_valid", v) && v == 1 && kv_num(pk, "package_mw", v)) r.pkg_mw = int(v);
        if (kv_num(pk, "valid", v) && v == 1 && kv_num(pk, "celsius", v)) r.pkg_c = int(v);
        for (size_t i = 0; i < s.cpu.size(); i++) {
            const std::string key = "BigSurfPowerThermal" + std::to_string(i);
            if (m.property("", key, root)) break;
            const std::string th = str(root, key);
            if (kv_num(th, "valid", v) && v == 1 && kv_num(th, "celsius", v) && (!r.core_c_max || int(v) > *r.core_c_max))
                r.core_c_max = int(v);
        }
        // package C6/C10 residency of CPU 0 (BigSurfPowerResidency<cpu>_<j>, j 4 and 5); counts at TSC rate
        for (int j : {4, 5}) {
            const std::string key = "BigSurfPowerResidency0_" + std::to_string(j);
            if (m.property("", key, root)) break;
            const std::string rs = str(root, key);
            uint64_t raw = 0, valid = 0, rep = 0;
            if (kv_u64(rs, "valid", valid) && valid == 1 && kv_u64(rs, "package_representative", rep) && rep == 1 &&
                kv_u64(rs, "raw", raw))
                (j == 4 ? r.pkgc6 : r.pkgc10) = raw;
        }
    }
    if (!m.sysctl("kern.bigsurf_power.status", text)) {
        double v = 0;
        if (kv_num(text, "capped", v)) r.capped = int(v);
        if (kv_num(text, "trips", v)) r.trips = int(v);
        if (kv_num(text, "temp_valid", v) && v == 1 && kv_num(text, "temp_c", v)) r.engine_c = int(v);
        r.power_mode = kv_word(text, "mode");
    }
    r.cpu = s.cpu;
    r.gpu = s.gpu;
    r.heads = s.heads;
    Props fb;
    if (!m.property("IOFramebuffer", "BigSurfPanelTiming", fb)) {
        // PanelFacts.hpp order: PixelClockHz, HActive, HTotal, ..., VTotal (6)
        auto clk = num(fb, "BigSurfPanelTiming[0]"), ht = num(fb, "BigSurfPanelTiming[2]"), vt = num(fb, "BigSurfPanelTiming[6]");
        if (clk && ht && vt && *ht > 0 && *vt > 0) r.hz = std::round(*clk / (*ht * *vt) * 10) / 10;
    }
    Props dp;
    if (!m.property("IODisplay", "IODisplayParameters", dp)) {
        auto v = num(dp, "IODisplayParameters.brightness.value"), mx = num(dp, "IODisplayParameters.brightness.max"),
             mn = num(dp, "IODisplayParameters.brightness.min");
        if (v && mx && *mx > mn.value_or(0)) r.brightness = int(std::lround((*v - mn.value_or(0)) * 100 / (*mx - mn.value_or(0))));
    }
    r.display_on = s.display_on;
    Props wf;
    if (!m.property("BigSurfWiFi", "IOLinkStatus", wf)) {
        for (const char *k : {"TxRateKbps", "RoamRestarts", "ThermalHoldoff", "TemperatureCelsius", "RecoveryState",
                              "FirmwarePowerSave"})
            m.property("BigSurfWiFi", k, wf);
        // kIONetworkLinkValid 1, kIONetworkLinkActive 2
        if (auto v = num(wf, "IOLinkStatus")) r.wifi_link = (int(*v) & 3) == 3 ? 1 : 0;
        r.wifi_kbps = opt_int(num(wf, "TxRateKbps"));
        r.wifi_roams = opt_int(num(wf, "RoamRestarts"));
        r.wifi_hold = opt_int(num(wf, "ThermalHoldoff"));
        r.wifi_c = opt_int(num(wf, "TemperatureCelsius"));
        r.wifi_recovery = str(wf, "RecoveryState");
        r.wifi_ps = str(wf, "FirmwarePowerSave");
    }
    Props mt;
    if (!m.property("MldTransport", "Stage", mt)) r.wifi_stage = str(mt, "Stage");
    Props bt;
    if (!m.property("BigSurfBluetooth", "FirmwarePowerState", bt)) r.bt_power = str(bt, "FirmwarePowerState");
    Props cv;
    if (!m.property("SurfaceSerialHubDriver", "TypeCoverConnected", cv)) r.cover = opt_int(num(cv, "TypeCoverConnected"));
    Props pm;
    if (!m.property("IOPMrootDomain", "AppleClamshellState", pm)) r.clamshell = opt_int(num(pm, "AppleClamshellState"));
    uint64_t level = 0;
    if (!m.notify_state("com.apple.system.thermalpressurelevel", level)) r.thermal_pressure = int(level);
    if (!m.sysctl("kern.waketime", text) && text.size() >= 8) {
        int64_t sec = 0;
        memcpy(&sec, text.data(), 8);
        r.waketime = double(sec);
    }
    if (!m.sysctl("kern.hibernatecount", text) && text.size() >= 4) {
        uint32_t v = 0;
        memcpy(&v, text.data(), 4);
        r.hibernations = int(v);
    }
    if (sched) {
        // HookStats (kexts/BigSurfSched/Hook.hpp): u32 version, 4 x u8, u64 calls, u64 violations
        if (!m.sysctl("kern.bigsurf_sched.stats", text) && text.size() >= 24) {
            uint64_t calls = 0, viol = 0;
            memcpy(&calls, text.data() + 8, 8);
            memcpy(&viol, text.data() + 16, 8);
            r.sched_calls = calls;
            r.sched_violations = viol;
        }
        if (!m.sysctl("kern.bigsurf_sched.status", text)) r.sched_mode = kv_word(text, "mode");
    }
    read_memory(m, r);
    return r;
}


// ---- the sampling period ---------------------------------------------------------------------------------------

// 30 s with the display on (or its state unknown), 300 s with it off. A change of display state or power source
// takes a sample at once, so each segment starts with a reading of its own.
class Period {
public:
    Period(double on_s = 30, double off_s = 300) : on(on_s), off(off_s) {}
    double period(std::optional<int> display_on) const { return display_on.value_or(1) ? on : off; }
    bool due(double up, std::optional<int> display_on, std::optional<int> ac) const
    {
        if (!have) return true;
        if (display_on.value_or(1) != disp.value_or(1)) return true;
        if (ac && pwr && *ac != *pwr) return true;
        return up - last >= period(disp) - 0.5;   // the 1 s loop ticks at most half a second late
    }
    void taken(double up, std::optional<int> display_on, std::optional<int> ac)
    {
        have = true;
        last = up;
        disp = display_on;
        if (ac) pwr = ac;
    }

private:
    double on, off;
    bool have = false;
    double last = 0;
    std::optional<int> disp, pwr;
};

// ---- lines -----------------------------------------------------------------------------------------------------

struct Line {
    JObj o;
    template <class T> void opt(const char *k, const std::optional<T> &v)
    {
        if (v) o.num(k, double(*v));
    }
    void text(const char *k, const std::string &v)
    {
        if (!v.empty()) o.str(k, v);
    }
};

// Sources with no kext or agent publisher in the tree; core_uj/gt_uj (#907), wifi_ps (#908), and app (#909) are
// probed at recorder startup and listed in the boot event's absent array only when unavailable.
constexpr std::array<const char *, 0> kAbsent = {};

inline std::string app_event_line(double t, double up, const std::string &from, const std::string &to)
{
    JObj o = JObj().str("ev", "app").num("t", double(long(t))).num("up", double(long(up))).str("app", to);
    if (!from.empty()) o.str("from", from);
    return o.done();
}

class TelemetryState {
public:
    // The boot event, first line of a recorder start: the boot, the previous boot and whether it ended cleanly.
    // `restart`: the recorder started again within this boot (a reinstall, a crash of the recorder).
    // `have_core` / `have_gt`: whether MSR 0x639 / 0x641 read non-zero at startup (#907).
    // `have_app`: whether the foreground app class agent is available (#909).
    // `have_wifi_ps`: whether BigSurfWiFi publishes FirmwarePowerSave at startup (#908).
    std::string boot_line(double t, double up, const std::string &boot, const std::string &prev, int prev_clean,
                          bool restart, const std::string &recorder, bool have_core = true, bool have_gt = true,
                          bool have_app = true, bool have_wifi_ps = true) const
    {
        std::string absent = "[";
        auto add = [&](const char *name) { absent += (absent.size() > 1 ? "," : "") + jstr(name); };
        if (!have_core) add("core_uj");
        if (!have_gt) add("gt_uj");
        if (!have_app) add("app");
        if (!have_wifi_ps) add("wifi_ps");
        for (const char *a : kAbsent) add(a);
        JObj o;
        o.str("ev", "boot").num("t", double(long(t))).num("up", double(long(up))).str("boot", boot);
        if (restart) o.num("restart", 1);
        if (!prev.empty()) o.str("prev", prev).num("prev_clean", prev_clean);
        return o.str("recorder", recorder).raw("absent", absent + "]").done();
    }

    // Immediate foreground app class change received on the socket (#909); updates `last_app` so step()
    // does not emit a duplicate event on the next periodic sample.
    std::optional<std::string> observe_app(double t, double up, const std::string &app)
    {
        if (!valid_app_class(app) || app == last_app) return std::nullopt;
        std::string line = app_event_line(t, up, last_app, app);
        last_app = app;
        return line;
    }

    // The lines of one period: events first (power source, display, mode, thermal trip, wake, app), then the sample.
    std::vector<std::string> step(const Reading &r)
    {
        std::vector<std::string> out;
        const double t = double(long(r.t)), up = double(long(r.up));
        auto ev = [&](const char *kind) { return JObj().str("ev", kind).num("t", t).num("up", up); };
        if (have) {
            if (r.ac && prev.ac && *r.ac != *prev.ac) out.push_back(ev("power").num("ac", *r.ac).done());
            if (r.display_on && prev.display_on && *r.display_on != *prev.display_on)
                out.push_back(ev("display").num("on", *r.display_on).done());
            auto mode = [&](const char *what, const std::string &a, const std::string &b) {
                if (!a.empty() && !b.empty() && a != b) out.push_back(ev("mode").str("what", what).str("from", a).str("to", b).done());
            };
            mode("power", prev.power_mode, r.power_mode);
            if (!r.sched_mode.empty()) {
                mode("sched", last_sched_mode, r.sched_mode);
            }
            if (r.hz && prev.hz && std::fabs(*r.hz - *prev.hz) >= 1) mode("refresh", fixed1(*prev.hz), fixed1(*r.hz));
            if (!r.wifi_ps.empty()) {
                mode("wifi_ps", last_wifi_ps, r.wifi_ps);
            }
            if (r.ws_pid && prev.ws_pid) mode("ws_pid", std::to_string(*prev.ws_pid), std::to_string(*r.ws_pid));
            if (r.trips && prev.trips && *r.trips > *prev.trips) {
                JObj o = ev("thermal_trip");
                o.num("trips", *r.trips);
                if (r.engine_c) o.num("temp_c", *r.engine_c);
                out.push_back(o.done());
            }
            if (r.waketime && prev.waketime && *r.waketime != *prev.waketime && *r.waketime > 0)
                out.push_back(ev("wake").num("waketime", *r.waketime).done());
            if (valid_app_class(r.app) && r.app != last_app)
                out.push_back(app_event_line(r.t, r.up, last_app, r.app));
        }
        if (!r.sched_mode.empty()) last_sched_mode = r.sched_mode;
        if (!r.wifi_ps.empty()) last_wifi_ps = r.wifi_ps;
        if (valid_app_class(r.app)) last_app = r.app;
        out.push_back(sample(r));
        prev = r;
        have = true;
        return out;
    }

    // Cumulative RAPL energy since this recorder started, across 32-bit wraps of MSR 0x611/0x639/0x641/0x64d (#907).
    double pkg_uj() const { return pkg_energy.uj; }
    double core_uj() const { return core_energy.uj; }
    double gt_uj() const { return gt_energy.uj; }
    double psys_uj() const { return psys_energy.uj; }

private:
    struct RaplCounter {
        bool have = false;
        uint64_t last = 0;
        double uj = 0;
        void step(Line &l, const char *key, const std::optional<uint64_t> &raw, unsigned esu)
        {
            if (!raw) return;
            if (have) uj += rapl_uj(delta32(last, *raw), esu);
            have = true;
            last = *raw;
            l.o.num(key, double(uint64_t(uj)));
        }
    };

    std::string sample(const Reading &r)
    {
        Line l;
        l.o.num("t", double(long(r.t))).num("up", double(long(r.up)));
        l.opt("ac", r.ac);
        l.opt("chg", r.charging);
        if (r.cur_mah && r.max_mah && *r.max_mah > 0) l.o.num("soc", double(std::lround(*r.cur_mah * 100.0 / *r.max_mah)));
        l.opt("mah", r.cur_mah);
        l.opt("mv", r.mv);
        l.opt("ma", r.ma);
        l.opt("cyc", r.cycles);
        l.opt("mwh", r.mwh);
        l.opt("full_mwh", r.full_mwh);
        l.opt("design_mwh", r.design_mwh);
        l.opt("rate", r.rate);
        l.opt("sbits", r.state_bits);
        if (r.msr606 && r.msr611) {
            const unsigned esu = rapl_esu(*r.msr606);
            pkg_energy.step(l, "pkg_uj", r.msr611, esu);
            core_energy.step(l, "core_uj", r.msr639, esu);
            gt_energy.step(l, "gt_uj", r.msr641, esu);
            psys_energy.step(l, "psys_uj", r.msr64d, esu);
        }
        l.opt("pkg_mw", r.pkg_mw);
        l.opt("pkg_c", r.pkg_c);
        l.opt("core_c", r.core_c_max);
        l.opt("capped", r.capped);
        l.opt("trips", r.trips);
        l.text("mode", r.power_mode);
        // per-CPU busy MHz and C0 permille over this period, from the kext's cumulative APERF/MPERF/TSC
        std::vector<int> mhz, c0;
        bool any = false;
        for (size_t i = 0; i < r.cpu.size(); i++) {
            int f = -1, c = -1;
            const CpuSample &now = r.cpu[i];
            if (now.valid && i < prev.cpu.size() && prev.cpu[i].valid) {
                uint64_t da = 0, dm = 0, dt = 0;
                if (delta64(prev.cpu[i].aperf, now.aperf, da) && delta64(prev.cpu[i].mperf, now.mperf, dm) &&
                    delta64(prev.cpu[i].tsc, now.tsc, dt) && cpu_rates(da, dm, dt, now.base_mhz, f, c))
                    any = true;
                else f = c = -1;
            }
            mhz.push_back(f);
            c0.push_back(c);
        }
        if (any) l.o.raw("c0", int_array(c0)).raw("mhz", int_array(mhz));
        // package C6/C10 permille: residency counters tick at TSC rate; CPU 0's TSC spans the same publishes
        if (!r.cpu.empty() && r.cpu[0].valid && !prev.cpu.empty() && prev.cpu[0].valid) {
            uint64_t dt = 0, d = 0;
            if (delta64(prev.cpu[0].tsc, r.cpu[0].tsc, dt) && dt) {
                if (r.pkgc6 && prev.pkgc6 && delta64(*prev.pkgc6, *r.pkgc6, d))
                    l.o.num("pkgc6", double(std::min<uint64_t>(1000, (d * 1000 + dt / 2) / dt)));
                if (r.pkgc10 && prev.pkgc10 && delta64(*prev.pkgc10, *r.pkgc10, d))
                    l.o.num("pkgc10", double(std::min<uint64_t>(1000, (d * 1000 + dt / 2) / dt)));
            }
        }
        // GT 0 (render) and the media GT: act MHz now, RC6/MC6 permille over the period
        if (r.gpu.ok) {
            if (r.gpu.level >= 0) l.o.num("gt_level", r.gpu.level);
            for (const auto &g : r.gpu.gts) {
                if (!g.ok) continue;
                const std::string tag = g.media ? "media" : "gt";
                l.o.num(tag + "_mhz", g.act);
                for (const auto &pg : prev.gpu.gts)
                    if (pg.ok && pg.gt == g.gt && r.up > prev.up) {
                        const double us = double(delta32(pg.residency, g.residency)) * 1.28;
                        // a 32-bit RC6 counter wraps after 5497 s: a longer period has no residency
                        if (r.up - prev.up < 5400)
                            l.o.num(tag + "_rc6", double(std::lround(std::min(1000.0, us / ((r.up - prev.up) * 1e3)))));
                    }
            }
        }
        if (r.hz) l.o.raw("hz", fixed1(*r.hz));
        l.opt("bl", r.brightness);
        l.opt("disp", r.display_on);
        if (r.heads.ok && prev.heads.ok) {
            l.o.num("flips", double(delta32(prev.heads.count[0], r.heads.count[0])));
            int ext = 0;
            for (int i = 1; i < 4; i++) ext += delta32(prev.heads.count[i], r.heads.count[i]) ? 1 : 0;
            l.o.num("ext", ext);
        }
        l.opt("wifi", r.wifi_link);
        l.opt("wifi_kbps", r.wifi_kbps);
        l.opt("roams", r.wifi_roams);
        l.opt("wifi_hold", r.wifi_hold);
        l.opt("wifi_c", r.wifi_c);
        l.text("wifi_stage", r.wifi_stage);
        l.text("wifi_recovery", r.wifi_recovery);
        l.text("wifi_ps", r.wifi_ps);
        l.text("bt", r.bt_power);
        l.opt("cover", r.cover);
        l.opt("post", r.posture);
        l.opt("lid", r.clamshell);
        l.opt("tp", r.thermal_pressure);
        l.opt("fan", r.fan_rpm);
        if (r.sam_c_max) l.o.raw("sam_c", fixed1(*r.sam_c_max));
        l.opt("hib", r.hibernations);
        if (r.sched_calls) {
            l.o.num("sched_calls", double(*r.sched_calls));
            l.opt("sched_viol", r.sched_violations);
        }
        l.text("sched_mode", r.sched_mode);
        if (valid_app_class(r.app)) l.text("app", r.app);
        // memory in whole MiB (pages are 4 KiB): growth over hours is what these lines are read for (#1055)
        auto mib = [&](const char *k, const std::optional<uint64_t> &bytes) {
            if (bytes) l.o.num(k, double((*bytes + (1u << 19)) >> 20));
        };
        auto mib_pages = [&](const char *k, const std::optional<uint64_t> &pages) {
            if (pages) mib(k, *pages << 12);
        };
        l.opt("ws_pid", r.ws_pid);
        mib("ws_mb", r.ws_fp);
        mib("ws_max_mb", r.ws_fp_max);
        l.opt("xe_bo", r.xe_bo);
        mib("xe_bo_mb", r.xe_bo_bytes);
        mib_pages("xe_ttm_mb", r.xe_ttm_pages);
        mib_pages("xe_pool_mb", r.xe_pool_pages);
        mib("xe_umap_mb", r.xe_umap_bytes);
        mib("xe_kmalloc_mb", r.xe_kmalloc_bytes);
        l.opt("xe_files", r.xe_files);
        mib_pages("free_mb", r.free_pages);
        l.opt("vm_pressure", r.vm_pressure);
        return l.o.done();
    }

    bool have = false;
    Reading prev;
    RaplCounter pkg_energy, core_energy, gt_energy, psys_energy;
    std::string last_sched_mode, last_wifi_ps, last_app;
};

// ---- daily files, rotation and eviction -------------------------------------------------------------------------
// telemetry/<YYYY-MM-DD>.jsonl (today, appended), telemetry/<YYYY-MM-DD>.jsonl.gz (earlier days)

struct DayFile {
    std::string name;
    uint64_t bytes = 0;
};
struct FilePlan {
    std::vector<std::string> compress;   // .jsonl of an earlier day: gzip, then remove the plain file
    std::vector<std::string> remove;     // oldest first, until the total fits the budget; never today's file
};

inline bool day_of(const std::string &name, std::string &day, bool &gz)
{
    if (name.size() < 16 || name[4] != '-' || name[7] != '-') return false;
    day = name.substr(0, 10);
    const std::string rest = name.substr(10);
    if (rest == ".jsonl") gz = false;
    else if (rest == ".jsonl.gz") gz = true;
    else return false;
    for (size_t i : {0, 1, 2, 3, 5, 6, 8, 9})
        if (day[i] < '0' || day[i] > '9') return false;
    return true;
}

// `compressed_ratio` estimates a plain file's size after gzip, so the eviction counts what will remain.
inline FilePlan plan_files(std::vector<DayFile> files, const std::string &today, uint64_t budget,
                           double compressed_ratio = 0.15)
{
    FilePlan p;
    std::sort(files.begin(), files.end(), [](const DayFile &a, const DayFile &b) { return a.name < b.name; });
    struct Row { std::string name, day; uint64_t bytes; };
    std::vector<Row> rows;
    uint64_t total = 0;
    for (const auto &f : files) {
        std::string day;
        bool gz = false;
        if (!day_of(f.name, day, gz)) continue;
        uint64_t b = f.bytes;
        if (!gz && day != today) {
            p.compress.push_back(f.name);
            b = uint64_t(double(b) * compressed_ratio);
        }
        rows.push_back({f.name, day, b});
        total += b;
    }
    for (const auto &r : rows) {
        if (total <= budget) break;
        if (r.day >= today) continue;
        p.remove.push_back(r.name);
        p.compress.erase(std::remove(p.compress.begin(), p.compress.end(), r.name), p.compress.end());
        total -= r.bytes;
    }
    return p;
}

}  // namespace bsf
