// WindowTests.cpp (Field F1 #872, F6 #877, F6c #909, #1041): the rolling window's sampler and the telemetry recorder
// against a Meter double, with per-sample operation budgets (one count per syscall or registry IPC, the style of
// drivers/Display/tests/BudgetTests.hpp), dark-standby edge polling without GPU BAR0 MMIO, the counter arithmetic, the
// period state machine, segment-starting events, foreground app class validation and socket routing, and the plans for
// the window's files and daily telemetry files. Built and run by `userspace/BigSurfField/build.py test`.
#include "Control.hpp"
#include "Telemetry.hpp"

#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>

using namespace bsf;

static int failures = 0;
#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } \
    } while (0)

static bool has(const std::string &s, const std::string &x) { return s.find(x) != std::string::npos; }

// A machine described by maps; every call is one operation.
struct FakeMeter final : Meter {
    std::map<std::string, std::string> sysctls;
    std::map<std::string, Props> classes;   // "" = registry root
    std::vector<Ticks> ticks;
    std::map<std::string, uint64_t> notes;
    std::map<std::string, ProcMemory> procs;
    unsigned ops = 0;
    std::vector<std::string> log;

    int sysctl(const std::string &name, std::string &out) override
    {
        ops++;
        log.push_back("sysctl " + name);
        auto it = sysctls.find(name);
        if (it == sysctls.end()) return ENOENT;
        out = it->second;
        return 0;
    }
    int property(const std::string &cls, const std::string &key, Props &into) override
    {
        ops++;
        log.push_back("prop " + cls + " " + key);
        auto it = classes.find(cls);
        if (it == classes.end()) return ENOENT;
        bool any = false;
        for (const auto &kv : it->second)
            if (kv.first == key || kv.first.compare(0, key.size() + 1, key + ".") == 0 ||
                kv.first.compare(0, key.size() + 1, key + "[") == 0) {
                into[kv.first] = kv.second;
                any = true;
            }
        return any ? 0 : ENOATTR;
    }
    int cpu_ticks(std::vector<Ticks> &out) override
    {
        ops++;
        log.push_back("ticks");
        if (ticks.empty()) return EIO;
        out = ticks;
        return 0;
    }
    int notify_state(const std::string &name, uint64_t &v) override
    {
        ops++;
        auto it = notes.find(name);
        if (it == notes.end()) return ENOENT;
        v = it->second;
        return 0;
    }
    int proc_memory(const std::string &name, ProcMemory &out) override
    {
        ops++;
        log.push_back("proc " + name);
        auto it = procs.find(name);
        if (it == procs.end()) return ESRCH;
        out = it->second;
        return 0;
    }
};

static Value N(double v) { Value x; x.is_num = true; x.num = v; return x; }
static Value S(const std::string &v) { Value x; x.str = v; return x; }
static std::string u32(uint32_t v) { return std::string(reinterpret_cast<const char *>(&v), 4); }
static std::string u64(uint64_t v) { return std::string(reinterpret_cast<const char *>(&v), 8); }

static std::string gpu_text(unsigned act, uint32_t rc6, uint32_t mc6)
{
    return "level=2 reason=boot-arg power-guard=0 boost=0 boosted=0 boosts=7 boost-ms=0 boost-fail=0 hold=0\n"
           "gt=0 media=0 slpc=1 state=3 ready=1 fallback=0 min=100 max=2250 act=" + std::to_string(act) +
           " c=" + (act ? "c0" : "c6") + " rpn=100 rpe=1100 rp0=2250 rpe-live=1100 rc6=" + std::to_string(rc6) +
           " limits=0x0\ngt=1 media=1 slpc=1 state=3 ready=1 fallback=0 min=100 max=1000 act=0 c=c6 rpn=100 rpe=500"
           " rp0=1000 rpe-live=500 mc6=" + std::to_string(mc6) + " limits=0x0\n";
}

static std::string power_sample(uint64_t aperf, uint64_t mperf, uint64_t tsc, uint64_t da, uint64_t dm, uint64_t dt)
{
    return "raw_valid=1 interval_valid=1 topology_valid=1 online=1 generation=4 apic=0 aperf=" + std::to_string(aperf) +
           " mperf=" + std::to_string(mperf) + " tsc=" + std::to_string(tsc) + " time_ns=1 delta_aperf=" +
           std::to_string(da) + " delta_mperf=" + std::to_string(dm) + " delta_tsc=" + std::to_string(dt) +
           " interval_ns=1000000000 aperf_mperf_ppm=1 aperf_tsc_ppm=1 linux_turbostat_busy_mhz_estimate=1"
           " estimate_valid=1 nominal_source=direct_cpuid16 base_mhz=2000 hardware_residency=separate_raw_properties"
           " age_ms=3";
}

static std::string flip_heads(uint32_t c0, uint32_t f0, uint32_t c1)
{
    std::string b = u32(c0) + u32(f0) + u64(1);
    b += u32(c1) + u32(0) + u64(0);
    for (int i = 2; i < 4; i++) b += u32(0) + u32(0) + u64(0);
    return b;
}

// The Surface with every kext loaded: 8 CPUs, -bsp-telemetry, SAM, HID, Wi-Fi, Bluetooth, the display stack.
static FakeMeter surface()
{
    FakeMeter m;
    m.sysctls["debug.bigsurfxe_gpu_power"] = gpu_text(350, 1000, 0);
    m.sysctls["kern.memorystatus_vm_pressure_level"] = u32(1);
    m.sysctls["debug.bigsurfxe_display_flip_heads"] = flip_heads(1000, 0, 0);
    m.sysctls["kern.bigsurf_sched.energy"] =
        "time_ns=5 msr606=0xa0e03 msr611=0x100 msr639=0x80 msr641=0x40 msr64d=0x180";
    m.sysctls["kern.bigsurf_power.status"] = "state=running mode=balanced requested=balanced capped=0 cap_trip_c=95 "
                                             "cap_release_c=90 temp_c=61 temp_valid=1 prochot=0 power_limit=0 trips=0";
    m.sysctls["kern.waketime"] = u64(0) + u64(0);
    m.sysctls["kern.hibernatecount"] = u32(0);
    m.sysctls["kern.bigsurf_sched.stats"] = u32(4) + std::string(4, '\0') + u64(12345) + u64(0) + std::string(64, '\0');
    m.sysctls["kern.bigsurf_sched.status"] = "loaded=1 policy=daemon gen=3 mode=balanced overrides=0";
    for (int i = 0; i < 8; i++) {
        m.ticks.push_back({100, 50, 850, 0});
        m.classes[""]["BigSurfPowerSample" + std::to_string(i)] = S(power_sample(1000, 1000, 10000, 1500, 1000, 4000));
        m.classes[""]["BigSurfPowerThermal" + std::to_string(i)] =
            S("source=linux_coretemp apic=0 target_raw=0 therm_raw=0 read_ok=1 valid=1 celsius=" + std::to_string(50 + i) +
              " prochot=0 critical=0 power_limit=0");
    }
    m.classes[""]["BigSurfPowerPackage"] = S("source=x apic=0 package_therm_raw=0 valid=1 celsius=63 prochot=0 power_limit=0 "
                                             "rapl_unit_raw=0 pkg_power_limit_raw=0 energy_raw=5 power_valid=1 package_mw=4200");
    m.classes[""]["BigSurfPowerResidency0_4"] = S("source=x name=package_c6_3f9 raw=100 valid=1 delta=0 delta_valid=1 "
                                                  "generation=1 package_id=0 core_id=0 core_representative=1 package_representative=1");
    m.classes[""]["BigSurfPowerResidency0_5"] = S("source=x name=package_c10_632 raw=200 valid=1 delta=0 delta_valid=1 "
                                                  "generation=1 package_id=0 core_id=0 core_representative=1 package_representative=1");
    m.classes["SurfaceHIDDriver"] = {{"HIDInputLateReports", N(2)}, {"HIDReportCallLate", N(0)}, {"HIDInputDropped", N(0)}};
    m.classes["SurfaceSerialHubDriver"] = {{"SAMReceiveLateChunks", N(0)}, {"SAMACKSendLate", N(0)}, {"SAMRingDrops", N(0)},
                                           {"TypeCoverConnected", N(1)}};
    m.classes["BigSurfWiFi"] = {{"TxDataCompleted", N(10)}, {"TxDataFailed", N(0)}, {"RxDelivered", N(20)},
                                {"RecoveryRequests", N(0)}, {"IOLinkStatus", N(3)}, {"TxRateKbps", N(573500)},
                                {"RoamRestarts", N(0)}, {"ThermalHoldoff", N(0)}, {"TemperatureCelsius", N(44)},
                                {"RecoveryState", S("idle")}, {"FirmwarePowerSave", S("off")}};
    m.classes["MldTransport"] = {{"Stage", S("running")}};
    m.classes["BigSurfBluetooth"] = {{"FirmwarePowerState", S("D0")}};
    m.classes["IODisplayWrangler"] = {{"IOPowerManagement.CurrentPowerState", N(4)}};
    m.classes["SAMPowerSource"] = {{"SampleValid", N(1)}, {"ExternalConnected", N(0)}, {"IsCharging", N(0)},
                                   {"CurrentCapacity", N(3000)}, {"MaxCapacity", N(4000)}, {"Voltage", N(7600)},
                                   {"Amperage", N(-1400)}, {"CycleCount", N(88)}};
    m.classes["SAMTelemetry"] = {{"Telemetry.StatusValid", N(1)}, {"Telemetry.InformationValid", N(1)},
                                 {"Telemetry.CapacityUnit", S("mWh")}, {"Telemetry.RemainingCapacity", N(33120)},
                                 {"Telemetry.FullCapacity", N(44000)}, {"Telemetry.DesignCapacity", N(46500)},
                                 {"Telemetry.RateMagnitude", N(10640)}, {"Telemetry.StateBits", N(1)},
                                 {"Telemetry.Temperatures[0].MilliCelsius", S("41500")},
                                 {"Telemetry.Temperatures[1].MilliCelsius", S("-500")}};
    m.classes["IOFramebuffer"] = {{"BigSurfPanelTiming[0]", N(586598400)}, {"BigSurfPanelTiming[2]", N(2880 + 160)},
                                  {"BigSurfPanelTiming[6]", N(1608)}};
    m.classes["IODisplay"] = {{"IODisplayParameters.brightness.value", N(620)}, {"IODisplayParameters.brightness.max", N(1000)},
                              {"IODisplayParameters.brightness.min", N(0)}};
    m.classes["IOPMrootDomain"] = {{"AppleClamshellState", N(0)}};
    m.notes["com.apple.system.thermalpressurelevel"] = 0;
    // WindowServer and xe counters as read on the Surface 7 minutes after a boot (footprint(1), ioreg -c BigSurfXe,
    // macOS 25G241): 717 MB footprint, 3117 BOs of 3444338688 bytes, 741344 TTM pages
    m.procs["WindowServer"] = {201, 717ull << 20, 800ull << 20};
    m.classes["BigSurfXe"] = {{"BigSurfXeUapi.version", N(3)}, {"BigSurfXeUapi.bo-live", N(3117)},
                              {"BigSurfXeUapi.bo-bytes-live", N(3444338688.0)}, {"BigSurfXeUapi.ttm-pages-live", N(741344)},
                              {"BigSurfXeUapi.page-pool-live", N(755521)}, {"BigSurfXeUapi.umap-bytes-live", N(893841408)},
                              {"BigSurfXeUapi.xe-files-live", N(64)},
                              {"BigSurfXeUapi.malloc-inuse.nmxpage", N(143222384)},
                              {"BigSurfXeUapi.malloc-inuse.lkpikmalloc", N(35858955)}};
    m.sysctls["vm.page_free_count"] = u32(4036619);
    return m;
}

static void test_counter_arithmetic()
{
    CHECK(delta32(0xfffffff0u, 0x10) == 0x20);   // MSR 0x611 and RC6 wrap at 32 bits
    CHECK(delta32(5, 5) == 0);
    uint64_t d = 0;
    CHECK(delta64(10, 25, d) && d == 15);
    CHECK(!delta64(25, 10, d));                  // a reset (driver reload) has no delta
    CHECK(rapl_esu(0xa0e03) == 14);              // MSR 0x606 bits 12:8
    CHECK(std::fabs(rapl_uj(16384, 14) - 1e6) < 1e-6);
    int mhz = 0, c0 = 0;
    CHECK(cpu_rates(1500, 1000, 4000, 2000, mhz, c0) && mhz == 3000 && c0 == 250);
    CHECK(!cpu_rates(1, 0, 4000, 2000, mhz, c0));
    CHECK(load_permille({100, 50, 850, 0}, {150, 100, 900, 0}) == 667);
    CHECK(load_permille({1, 1, 1, 1}, {1, 1, 1, 1}) == -1);
}

static void test_parsers()
{
    GpuPower g = parse_gpu_power(gpu_text(350, 1234, 99));
    CHECK(g.ok && g.level == 2 && g.boosts == 7 && g.gts.size() == 2);
    CHECK(g.gts[0].act == 350 && !g.gts[0].c6 && g.gts[0].residency == 1234 && !g.gts[0].media && g.gts[0].ok);
    CHECK(g.gts[1].media && g.gts[1].c6 && g.gts[1].residency == 99 && g.gts[1].max == 1000);
    GpuPower none = parse_gpu_power("level=0 reason=default power-guard=0 boost=0 boosted=0 boosts=0 boost-ms=0 "
                                    "boost-fail=0 gts=no-device\n");
    CHECK(none.ok && none.gts.empty());
    CHECK(!parse_gpu_power("").ok);
    CpuSample c = parse_power_sample(power_sample(11, 22, 33, 44, 55, 66));
    CHECK(c.valid && c.interval && c.aperf == 11 && c.mperf == 22 && c.tsc == 33 && c.d_aperf == 44 && c.d_mperf == 55 &&
          c.d_tsc == 66 && c.base_mhz == 2000 && c.generation == 4);
    FlipHeads h = parse_flip_heads(flip_heads(7, 1, 3));
    CHECK(h.ok && h.count[0] == 7 && h.failed[0] == 1 && h.count[1] == 3 && h.last[0] == 1);
    CHECK(!parse_flip_heads("short").ok);
}

// The 1 Hz sample (#872 budget): GPU power, 8 CPU samples, the ticks, the VM pressure: 3 + CPUs operations.
static void test_second_budget()
{
    FakeMeter m = surface();
    Sampler s(m);
    s.second(1000, 100);
    m.sysctls["debug.bigsurfxe_gpu_power"] = gpu_text(0, 1000 + 390625, 0);   // 0.5 s of RC6 in 1 s (1.28 us units)
    for (auto &t : m.ticks) t = {150, 100, 900, 0};
    m.ops = 0;
    Second sec = s.second(1001, 101);
    CHECK(m.ops <= 3 + 8);
    CHECK(sec.gt_mhz.size() == 2 && sec.gt_mhz[0] == 0 && sec.gt_rc6[0] == 500);
    CHECK(sec.mhz.size() == 8 && sec.mhz[3] == 3000 && sec.c0[3] == 250);
    CHECK(sec.load.size() == 8 && sec.load[0] == 667 && sec.mp == 1);
    CHECK(has(second_line(sec), "\"rc6\":[500,0]"));

    // without -bsp-telemetry only CPU 0 is asked, once a minute
    FakeMeter bare = surface();
    for (int i = 0; i < 8; i++) bare.classes[""].erase("BigSurfPowerSample" + std::to_string(i));
    Sampler b(bare);
    b.second(1000, 100);
    bare.ops = 0;
    Second x = b.second(1001, 101);
    CHECK(bare.ops == 3);
    CHECK(x.mhz.size() == 8 && x.mhz[0] == -1);
    bare.ops = 0;
    b.second(1060, 161);
    CHECK(bare.ops == 4);   // the minute's recheck
    CHECK(!has(second_line(x), "\"mhz\"") && has(second_line(x), "\"mp\":1"));
}

// The 5 s pass: flip heads, ten driver counters, display power and power source; an absent kext costs one call.
static void test_counters_budget()
{
    FakeMeter m = surface();
    Sampler s(m);
    s.counters(1000, 100);
    m.sysctls["debug.bigsurfxe_display_flip_heads"] = flip_heads(1600, 2, 5);
    m.classes["SurfaceHIDDriver"]["HIDInputLateReports"] = N(5);
    m.classes["BigSurfWiFi"]["TxDataCompleted"] = N(4);   // smaller: the controller restarted, no delta
    m.ops = 0;
    Counters c = s.counters(1005, 105);
    CHECK(m.ops <= 1 + kCounterCount + 2);
    CHECK(c.d["flips0"] == 600 && c.d["failed0"] == 2 && c.d["flips_ext"] == 5);
    CHECK(c.d["hid_late"] == 3 && c.d.count("wifi_tx") == 0 && c.d["wifi_rx"] == 0);
    CHECK(s.display_on && *s.display_on == 1 && s.ac && *s.ac == 0);

    FakeMeter bare;
    Sampler b(bare);
    b.counters(1000, 100);
    CHECK(bare.ops == 1 + 3 + 2);   // one call per absent class, not per key
}

// One telemetry period: battery, SAM telemetry, energy, package and core temperatures, engine status, residency,
// panel, Wi-Fi, Bluetooth, cover, lid, thermal pressure, wake; the GPU and CPU samples come from the 1 Hz read.
static void test_reading_budget_and_reuse()
{
    FakeMeter m = surface();
    Sampler s(m);
    s.second(1000, 100);
    s.counters(1000, 100);
    m.ops = 0;
    m.log.clear();
    Reading r = take_reading(m, s, 1000, 100, true);
    CHECK(m.ops <= 45);
    for (const auto &l : m.log) CHECK(l != "sysctl debug.bigsurfxe_gpu_power" && l.compare(0, 23, "prop  BigSurfPowerSampl") != 0);
    CHECK(r.ac && *r.ac == 0 && r.cur_mah && *r.cur_mah == 3000 && r.ma && *r.ma == -1400);
    CHECK(r.mwh && *r.mwh == 33120 && r.full_mwh && *r.full_mwh == 44000);
    CHECK(r.sam_c_max && std::fabs(*r.sam_c_max - 41.5) < 1e-9);
    CHECK(r.msr611 && *r.msr611 == 0x100 && r.msr639 && *r.msr639 == 0x80 && r.msr641 && *r.msr641 == 0x40 &&
          r.msr64d && *r.msr64d == 0x180);
    CHECK(r.pkg_mw && *r.pkg_mw == 4200 && r.pkg_c && *r.pkg_c == 63);
    CHECK(r.core_c_max && *r.core_c_max == 57 && r.trips && *r.trips == 0 && r.power_mode == "balanced");
    CHECK(r.pkgc6 && *r.pkgc6 == 100 && r.pkgc10 && *r.pkgc10 == 200);
    CHECK(r.hz && std::fabs(*r.hz - 120.0) < 0.05 && r.brightness && *r.brightness == 62);
    CHECK(r.wifi_link && *r.wifi_link == 1 && r.wifi_stage == "running" && r.wifi_ps == "off" && r.bt_power == "D0");
    CHECK(r.cover && *r.cover == 1 && r.clamshell && *r.clamshell == 0 && r.thermal_pressure && *r.thermal_pressure == 0);
    CHECK(r.sched_calls && *r.sched_calls == 12345 && r.sched_mode == "balanced");
    CHECK(r.gpu.ok && r.cpu.size() == 8 && r.display_on && *r.display_on == 1);

    // a failed battery poll (#713) is no battery reading at all, not an empty battery
    FakeMeter bad = surface();
    bad.classes["SAMPowerSource"]["SampleValid"] = N(0);
    bad.classes["SAMPowerSource"]["CurrentCapacity"] = N(0);
    Sampler bs(bad);
    bs.second(1000, 100);
    bad.ops = 0;
    Reading br = take_reading(bad, bs, 1000, 100, false);
    CHECK(!br.ac && !br.cur_mah && !br.mv);
    TelemetryState ts;
    std::string line = ts.step(br).back();
    CHECK(!has(line, "\"soc\"") && !has(line, "\"mah\"") && !has(line, "\"ac\""));

    // nothing loaded (this Mac): every field absent, the line still written, a bounded number of calls
    FakeMeter none;
    Sampler ns(none);
    ns.second(1000, 100);
    none.ops = 0;
    Reading nr = take_reading(none, ns, 1000, 100, true);
    CHECK(none.ops <= 21);
    CHECK(has(TelemetryState().step(nr).back(), "\"t\":1000"));
}

static void test_period_machine()
{
    Period p;
    CHECK(p.due(100, 1, 0));            // the first sample at once
    p.taken(100, 1, 0);
    CHECK(!p.due(115, 1, 0));
    CHECK(p.due(129.6, 1, 0));          // 30 s with the display on (the loop may tick half a second early)
    p.taken(130, 0, 0);
    CHECK(!p.due(300, 0, 0));
    CHECK(p.due(430, 0, 0));            // 300 s with it off
    CHECK(p.due(200, 1, 0));            // display on: at once
    CHECK(p.due(200, 0, 1));            // power source change: at once
    p.taken(200, 0, 1);
    CHECK(!p.due(201, 0, 1));
    CHECK(p.period(std::nullopt) == 30 && p.period(0) == 300);
}

static Reading base_reading(double t, double up)
{
    Reading r;
    r.t = t;
    r.up = up;
    r.ac = 0;
    r.display_on = 1;
    r.power_mode = "balanced";
    r.trips = 0;
    r.hz = 120;
    r.waketime = 0;
    return r;
}

// Events start segments; package, core, GT and PSys energy accumulate across 32-bit wraps; per-period rates come
// from cumulative counters.
static void test_telemetry_lines()
{
    TelemetryState ts;
    Reading a = base_reading(1000, 100);
    a.msr606 = 0xa0e03;
    a.msr611 = 0xffffc000u;   // 16384 counts before the wrap
    a.msr639 = 0xffffe000u;   // 8192 counts before the wrap
    a.msr641 = 0xfffff000u;   // 4096 counts before the wrap
    a.msr64d = 0xffff8000u;   // 32768 counts before the wrap
    CpuSample c;
    c.valid = true;
    c.base_mhz = 2000;
    c.aperf = 1000;
    c.mperf = 1000;
    c.tsc = 10000;
    a.cpu = {c};
    a.pkgc10 = 0;
    GtPower g;
    g.ok = true;
    g.residency = 0xffffff00u;
    a.gpu.ok = true;
    a.gpu.gts = {g};
    auto l0 = ts.step(a);
    CHECK(l0.size() == 1 && has(l0[0], "\"pkg_uj\":0") && has(l0[0], "\"core_uj\":0") && has(l0[0], "\"gt_uj\":0") &&
          has(l0[0], "\"psys_uj\":0"));

    Reading b = base_reading(1030, 130);
    b.msr606 = 0xa0e03;
    b.msr611 = 0x4000;        // wrapped: 16384 + 16384 counts = 2 J
    b.msr639 = 0x2000;        // wrapped: 8192 + 8192 counts = 1 J
    b.msr641 = 0x1000;        // wrapped: 4096 + 4096 counts = 0.5 J (core + gt = 1.5 J <= pkg 2 J)
    b.msr64d = 0x4000;        // wrapped: 32768 + 16384 counts = 3 J
    c.aperf += 45000;
    c.mperf += 30000;
    c.tsc += 120000;
    b.cpu = {c};
    b.pkgc10 = 60000;
    g.residency = 0xffffff00u + 11718750u;   // 15 s of RC6 in 30 s
    g.act = 0;
    b.gpu.ok = true;
    b.gpu.gts = {g};
    b.ac = 1;
    b.display_on = 0;
    b.power_mode = "performance";
    b.trips = 1;
    b.engine_c = 96;
    b.hz = 60;
    b.waketime = 1795300000;
    auto l1 = ts.step(b);
    CHECK(l1.size() == 7);
    CHECK(has(l1[0], "\"ev\":\"power\"") && has(l1[0], "\"ac\":1"));
    CHECK(has(l1[1], "\"ev\":\"display\"") && has(l1[1], "\"on\":0"));
    CHECK(has(l1[2], "\"what\":\"power\"") && has(l1[2], "\"to\":\"performance\""));
    CHECK(has(l1[3], "\"what\":\"refresh\""));
    CHECK(has(l1[4], "\"ev\":\"thermal_trip\"") && has(l1[4], "\"temp_c\":96"));
    CHECK(has(l1[5], "\"ev\":\"wake\""));
    const std::string &s = l1[6];
    CHECK(has(s, "\"pkg_uj\":2000000"));
    CHECK(has(s, "\"core_uj\":1000000") && has(s, "\"gt_uj\":500000") && has(s, "\"psys_uj\":3000000"));
    CHECK(has(s, "\"c0\":[250]") && has(s, "\"mhz\":[3000]"));
    CHECK(has(s, "\"pkgc10\":500"));
    CHECK(has(s, "\"gt_rc6\":500"));
    CHECK(std::fabs(ts.pkg_uj() - 2e6) < 1 && std::fabs(ts.core_uj() - 1e6) < 1 &&
          std::fabs(ts.gt_uj() - 5e5) < 1 && std::fabs(ts.psys_uj() - 3e6) < 1);
    CHECK(ts.pkg_uj() >= ts.core_uj() + ts.gt_uj());

    // a counter that went backwards (the kext reloaded) gives no rate, not a huge one; a sample without PSys omits
    // psys_uj while keeping pkg_uj/core_uj/gt_uj
    Reading d = base_reading(1060, 160);
    d.msr606 = 0xa0e03;
    d.msr611 = 0x8000;
    d.msr639 = 0x4000;
    d.msr641 = 0x2000;
    c.aperf = 5;
    d.cpu = {c};
    d.ac = 1;
    d.display_on = 0;
    d.power_mode = "performance";
    d.trips = 1;
    d.hz = 60;
    d.waketime = 1795300000;
    auto l2 = ts.step(d);
    CHECK(l2.size() == 1 && !has(l2[0], "\"mhz\"") && has(l2[0], "\"pkg_uj\":3000000") &&
          has(l2[0], "\"core_uj\":1500000") && has(l2[0], "\"gt_uj\":750000") && !has(l2[0], "\"psys_uj\""));

    // An optional RAPL domain reading 0 in bits 31:0 (unwired board counter) is not treated as a measured 0 J.
    FakeMeter zero_psys;
    zero_psys.sysctls["kern.bigsurf_sched.energy"] = "time_ns=9 msr606=0xa0e03 msr611=0x100 msr639=0x80 msr64d=0x0";
    Reading zr;
    read_energy(zero_psys, zr);
    CHECK(zr.msr639 && !zr.msr641 && !zr.msr64d);

    std::string boot = ts.boot_line(1000, 20, "ABCD1234", "EFGH5678", 0, false, "c0ffee");
    CHECK(has(boot, "\"prev_clean\":0") && has(boot, "\"absent\":[]") && !has(boot, "\"wifi_ps\"") &&
          !has(boot, "\"app\"") && !has(boot, "restart") && !has(boot, "\"core_uj\"") && !has(boot, "\"gt_uj\""));
    std::string boot_no_wifi_ps = ts.boot_line(1000, 20, "ABCD1234", "EFGH5678", 0, false, "c0ffee", true, true, true, false);
    CHECK(has(boot_no_wifi_ps, "\"wifi_ps\"") && !has(boot_no_wifi_ps, "\"app\""));
    std::string boot_no_app = ts.boot_line(1000, 20, "ABCD1234", "EFGH5678", 0, false, "c0ffee", true, true, false, false);
    CHECK(has(boot_no_app, "\"wifi_ps\"") && has(boot_no_app, "\"app\""));
    std::string boot_partial = ts.boot_line(1000, 20, "ABCD1234", "EFGH5678", 0, false, "c0ffee",
                                            zr.msr639.has_value(), zr.msr641.has_value());
    CHECK(!has(boot_partial, "\"core_uj\"") && has(boot_partial, "\"gt_uj\"") && !has(boot_partial, "\"app\"") &&
          !has(boot_partial, "\"wifi_ps\""));
    std::string boot_bare = ts.boot_line(1000, 20, "ABCD1234", "EFGH5678", 0, false, "c0ffee", false, false, false, false);
    CHECK(has(boot_bare, "\"core_uj\"") && has(boot_bare, "\"gt_uj\"") && has(boot_bare, "\"app\"") &&
          has(boot_bare, "\"wifi_ps\""));
}

// Wi-Fi power-save telemetry (#908): startup FirmwarePowerSave probe, periodic sample `wifi_ps`, and `ev:"mode"`
// with `what:"wifi_ps"` on every state transition.
// The memory-growth keys (#1055) from the Surface's readings: footprint and byte counters in whole MiB, pages of
// 4 KiB, the malloc types summed; a WindowServer restart (a new pid) is a mode event; without the driver or the
// process (this Mac) the keys stay out of the line.
static void test_memory_telemetry()
{
    FakeMeter m = surface();
    Sampler s(m);
    s.second(1000, 100);
    Reading r = take_reading(m, s, 1000, 100, false);
    CHECK(r.ws_pid && *r.ws_pid == 201 && r.xe_bo && *r.xe_bo == 3117 && r.vm_pressure && *r.vm_pressure == 1);
    TelemetryState ts;
    std::string line = ts.step(r).back();
    CHECK(has(line, "\"ws_pid\":201,\"ws_mb\":717,\"ws_max_mb\":800,\"xe_bo\":3117,\"xe_bo_mb\":3285,"
                    "\"xe_ttm_mb\":2896,\"xe_pool_mb\":2951,\"xe_umap_mb\":852,\"xe_kmalloc_mb\":171,\"xe_files\":64,"
                    "\"free_mb\":15768,\"vm_pressure\":1"));

    m.procs["WindowServer"] = {4321, 250ull << 20, 250ull << 20};
    Reading r2 = take_reading(m, s, 1030, 130, false);
    auto lines = ts.step(r2);
    CHECK(lines.size() == 2 && has(lines[0], "\"what\":\"ws_pid\"") && has(lines[0], "\"from\":\"201\"") &&
          has(lines[0], "\"to\":\"4321\"") && has(lines[1], "\"ws_mb\":250"));

    FakeMeter none;
    Sampler ns(none);
    Reading nr = take_reading(none, ns, 1000, 100, false);
    std::string bare = TelemetryState().step(nr).back();
    CHECK(!has(bare, "ws_") && !has(bare, "xe_") && !has(bare, "free_mb"));
}

static void test_wifi_ps_telemetry()
{
    FakeMeter present = surface();
    Reading init_ok;
    read_wifi_ps(present, init_ok);
    CHECK(init_ok.wifi_ps == "off");

    FakeMeter old_kext = surface();
    old_kext.classes["BigSurfWiFi"].erase("FirmwarePowerSave");
    Reading init_old;
    read_wifi_ps(old_kext, init_old);
    CHECK(init_old.wifi_ps.empty());

    FakeMeter no_wifi;
    Reading init_none;
    read_wifi_ps(no_wifi, init_none);
    CHECK(init_none.wifi_ps.empty());

    TelemetryState ts;
    CHECK(has(ts.boot_line(1000, 10, "BOOT0001", "", 0, false, "deadbeef", true, true, true, !init_ok.wifi_ps.empty()),
              "\"absent\":[]"));
    CHECK(has(ts.boot_line(1000, 10, "BOOT0001", "", 0, false, "deadbeef", true, true, true, !init_old.wifi_ps.empty()),
              "\"wifi_ps\""));

    Reading r0 = base_reading(3000, 10);
    r0.wifi_ps = "stopped";
    auto s0 = ts.step(r0);
    CHECK(s0.size() == 1 && has(s0[0], "\"wifi_ps\":\"stopped\"") && !has(s0[0], "\"ev\":\"mode\""));

    Reading r1 = base_reading(3030, 40);
    r1.wifi_ps = "off";
    auto s1 = ts.step(r1);
    CHECK(s1.size() == 2);
    CHECK(has(s1[0], "\"ev\":\"mode\"") && has(s1[0], "\"what\":\"wifi_ps\"") &&
          has(s1[0], "\"from\":\"stopped\"") && has(s1[0], "\"to\":\"off\""));
    CHECK(has(s1[1], "\"wifi_ps\":\"off\""));

    // Unchanged wifi_ps emits no duplicate mode event.
    Reading r2 = base_reading(3060, 70);
    r2.wifi_ps = "off";
    auto s2 = ts.step(r2);
    CHECK(s2.size() == 1 && has(s2[0], "\"wifi_ps\":\"off\""));

    // Missing reading in one sample omits wifi_ps without forgetting last_wifi_ps, so a subsequent transition to
    // suspended still emits the mode event from "off" to "suspended".
    Reading r3 = base_reading(3090, 100);
    auto s3 = ts.step(r3);
    CHECK(s3.size() == 1 && !has(s3[0], "\"wifi_ps\"") && !has(s3[0], "\"ev\":\"mode\""));

    Reading r4 = base_reading(3120, 130);
    r4.wifi_ps = "suspended";
    auto s4 = ts.step(r4);
    CHECK(s4.size() == 2);
    CHECK(has(s4[0], "\"ev\":\"mode\"") && has(s4[0], "\"what\":\"wifi_ps\"") &&
          has(s4[0], "\"from\":\"off\"") && has(s4[0], "\"to\":\"suspended\""));
    CHECK(has(s4[1], "\"wifi_ps\":\"suspended\""));
}

// Foreground app class (#909): validation, peer permission handling, `app` event emission on change, and
// periodic telemetry inclusion without leaking bundle identifiers.
static void test_app_class_telemetry_and_control()
{
    const char *expected_classes[] = {"browser", "dev", "media", "office", "terminal", "game", "system", "other"};
    for (const char *c : expected_classes) CHECK(valid_app_class(c));
    CHECK(!valid_app_class("") && !valid_app_class("unknown") && !valid_app_class("Browser") &&
          !valid_app_class("com.apple.Safari") && !valid_app_class("browser "));

    std::string parsed;
    for (const char *c : expected_classes) {
        CHECK(parse_app_request(std::string("app ") + c, parsed) == 1 && parsed == c);
        CHECK(parse_app_request(std::string("app\t") + c, parsed) == 1 && parsed == c);
    }
    for (const char *bad : {"app", "app ", "app\t", "app unknown", "app com.apple.Safari", "app browser extra",
                            "app\tbrowser\textra", "app browser\t", "app  browser"}) {
        CHECK(parse_app_request(bad, parsed) == 0 && parsed.empty());
    }
    for (const char *other : {"", "apple", "status", "mark\tcli\tlag\tx", "set\ttelemetry\ton"}) {
        CHECK(parse_app_request(other, parsed) == -1);
    }

    // Peer permissions: root daemon (0) accepts root (0) and console user (501), rejects other UIDs (502);
    // at loginwindow (console_uid == 0), non-root peers stay rejected; privileged actions stay root/daemon only.
    CHECK(peer_allowed(0, 0, 501));
    CHECK(peer_allowed(501, 0, 501));
    CHECK(!peer_allowed(502, 0, 501));
    CHECK(!peer_allowed(501, 0, 0));
    CHECK(peer_allowed(0, 0, 0));
    CHECK(peer_allowed(502, 502, 501) && !peer_allowed(503, 502, 501));
    CHECK(privileged_peer(0, 0) && !privileged_peer(501, 0) && privileged_peer(502, 502) && !privileged_peer(501, 502));

    // Real AF_UNIX socketpair getpeereid() resolves our own UID as allowed.
    int sv[2] = {-1, -1};
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    uid_t puid = 99999;
    gid_t pgid = 99999;
    CHECK(getpeereid(sv[0], &puid, &pgid) == 0 && puid == getuid() && peer_allowed(puid, getuid(), puid));
    close(sv[0]);
    close(sv[1]);

    struct StubHandler final : ControlHandler {
        std::vector<std::string> app_calls;
        std::vector<std::string> telemetry_calls;
        std::string dump(const std::string &l) override { return "ok dir=" + l; }
        std::string set_telemetry(const std::string &v) override { telemetry_calls.push_back(v); return "ok telemetry=" + v; }
        std::string mark(const std::string &, const std::string &, const std::string &) override { return "ok run=r"; }
        std::string add_note(const std::string &, const std::string &, const std::string &) override { return "ok"; }
        std::string annotate(const std::string &, const std::string &, const std::string &) override { return "ok"; }
        std::string set_app(const std::string &cls) override { app_calls.push_back(cls); return "ok app=" + cls; }
        std::string status() override { return "ok status"; }
    } h;
    // Console user (501) can report app class and query status, but cannot flip persistent telemetry setting.
    CHECK(route_request(h, "app browser", 501, 0) == "ok app=browser");
    CHECK(route_request(h, "app\tterminal", 501, 0) == "ok app=terminal");
    CHECK(route_request(h, "status", 501, 0) == "ok status");
    CHECK(route_request(h, "set\ttelemetry\toff", 501, 0) == "error: not allowed");
    CHECK(route_request(h, "set\ttelemetry\toff", 0, 0) == "ok telemetry=off");
    CHECK(route_request(h, "app com.apple.Safari", 501, 0).compare(0, 6, "error:") == 0);
    CHECK(route_request(h, "app", 501, 0).compare(0, 6, "error:") == 0);
    CHECK(h.app_calls.size() == 2 && h.app_calls[0] == "browser" && h.app_calls[1] == "terminal");
    CHECK(h.telemetry_calls.size() == 1 && h.telemetry_calls[0] == "off");

    // TelemetryState: unknown initially omits `app`; transition emits `ev:"app"` once and includes `app` in sample;
    // unchanged class emits no event; socket observe_app emits immediately and deduplicates the following periodic step.
    TelemetryState ts;
    Reading r0 = base_reading(2000, 10);
    auto s0 = ts.step(r0);
    CHECK(s0.size() == 1 && !has(s0[0], "\"app\"") && !has(s0[0], "\"ev\":\"app\""));

    Reading r1 = base_reading(2030, 40);
    r1.app = "browser";
    auto s1 = ts.step(r1);
    CHECK(s1.size() == 2);
    CHECK(has(s1[0], "\"ev\":\"app\"") && has(s1[0], "\"app\":\"browser\"") && !has(s1[0], "\"from\""));
    CHECK(has(s1[1], "\"app\":\"browser\"") && !has(s1[1], "\"ev\""));

    Reading r2 = base_reading(2060, 70);
    r2.app = "browser";
    auto s2 = ts.step(r2);
    CHECK(s2.size() == 1 && has(s2[0], "\"app\":\"browser\""));

    Reading r3 = base_reading(2090, 100);
    r3.app = "terminal";
    auto s3 = ts.step(r3);
    CHECK(s3.size() == 2);
    CHECK(has(s3[0], "\"ev\":\"app\"") && has(s3[0], "\"from\":\"browser\"") && has(s3[0], "\"app\":\"terminal\""));
    CHECK(has(s3[1], "\"app\":\"terminal\""));

    // Socket arrival between periods emits immediately and suppresses duplicate event in the next period.
    auto ev_dev = ts.observe_app(2105, 115, "dev");
    CHECK(ev_dev && has(*ev_dev, "\"ev\":\"app\"") && has(*ev_dev, "\"from\":\"terminal\"") &&
          has(*ev_dev, "\"app\":\"dev\"") && has(*ev_dev, "\"t\":2105"));
    CHECK(!ts.observe_app(2106, 116, "dev"));
    CHECK(!ts.observe_app(2107, 117, "com.apple.Safari"));

    Reading r4 = base_reading(2120, 130);
    r4.app = "dev";
    auto s4 = ts.step(r4);
    CHECK(s4.size() == 1 && has(s4[0], "\"app\":\"dev\""));

    // Invalid string in Reading::app is never emitted.
    Reading r_bad = base_reading(2150, 160);
    r_bad.app = "com.apple.Safari";
    auto s_bad = ts.step(r_bad);
    CHECK(s_bad.size() == 1 && !has(s_bad[0], "\"app\"") && !has(s_bad[0], "Safari"));
}

static void test_minute_and_ring()
{
    Minute m;
    Second a, b;
    a.t = 60;
    a.gt_mhz = {300, 0};
    a.load = {100, -1};
    a.mp = 1;
    b.t = 61;
    b.gt_mhz = {500, 0};
    b.load = {300, -1};
    b.mp = 2;
    m.add(a);
    m.add(b);
    Counters c;
    c.d["flips0"] = 600;
    m.add(c);
    m.add(c);
    const std::string l = m.line();
    CHECK(has(l, "\"n\":2") && has(l, "\"gt\":[400,0]") && has(l, "\"gt_max\":500") && has(l, "\"load\":[200,null]"));
    CHECK(has(l, "\"mp_max\":2") && has(l, "\"flips0\":1200") && has(l, "\"t\":60.0"));

    Ring r(3);
    for (int i = 0; i < 5; i++) r.push(std::to_string(i));
    auto v = r.lines();
    CHECK(v.size() == 3 && v[0] == "2" && v[2] == "4");
    CHECK(r.text() == "2\n3\n4\n");
}

static void test_window_plan()
{
    const double now = 1795300000;
    std::vector<WindowFile> files = {
        {"AAAA0000-10.seg", now - 3600}, {"AAAA0000-11.seg", now - 3540},       // the previous boot
        {"BBBB1111-40.seg", now - 900},  {"BBBB1111-49.seg", now - 360}, {"BBBB1111-55.seg", now},
        {"AAAA0000.min", now - 3600},    {"CCCC2222.min", now - 90000}, {"BBBB1111.min", now - 100000},
        {"notes.txt", now - 99999},
    };
    WindowPlan start = plan_window(files, "BBBB1111", 55, now, true);
    CHECK(start.clear_prev && start.to_prev.size() == 2 && start.to_prev[0] == "AAAA0000-10.seg");
    CHECK(std::find(start.remove.begin(), start.remove.end(), "BBBB1111-40.seg") != start.remove.end());
    CHECK(std::find(start.remove.begin(), start.remove.end(), "BBBB1111-49.seg") == start.remove.end());   // within 10 min
    CHECK(std::find(start.remove.begin(), start.remove.end(), "CCCC2222.min") != start.remove.end());       // over 24 h
    CHECK(std::find(start.remove.begin(), start.remove.end(), "AAAA0000.min") == start.remove.end());
    CHECK(std::find(start.remove.begin(), start.remove.end(), "BBBB1111.min") == start.remove.end());       // this boot's
    CHECK(std::find(start.remove.begin(), start.remove.end(), "notes.txt") == start.remove.end());
    WindowPlan later = plan_window({{"BBBB1111-55.seg", now}, {"ZZZZ9999-3.seg", now}}, "BBBB1111", 56, now, false);
    CHECK(later.to_prev.empty() && !later.clear_prev && later.remove.size() == 1 && later.remove[0] == "ZZZZ9999-3.seg");
}

static void test_file_plan()
{
    const uint64_t MB = 1 << 20;
    // yesterday's plain file is compressed; today's is left; under budget nothing goes
    FilePlan p = plan_files({{"2026-11-19.jsonl", 2 * MB}, {"2026-11-20.jsonl", MB}, {"2026-11-18.jsonl.gz", MB / 8}},
                            "2026-11-20", 200 * MB);
    CHECK(p.compress.size() == 1 && p.compress[0] == "2026-11-19.jsonl" && p.remove.empty());
    // over budget: the oldest go first, and a file to be removed is not compressed first
    std::vector<DayFile> many;
    for (int d = 1; d <= 9; d++) many.push_back({"2026-10-0" + std::to_string(d) + ".jsonl.gz", 30 * MB});
    many.push_back({"2026-10-10.jsonl", 100 * MB});
    many.push_back({"2026-11-20.jsonl", 90 * MB});
    p = plan_files(many, "2026-11-20", 200 * MB);
    CHECK(!p.remove.empty() && p.remove[0] == "2026-10-01.jsonl.gz");
    uint64_t left = 0;
    for (const auto &f : many)
        if (std::find(p.remove.begin(), p.remove.end(), f.name) == p.remove.end())
            left += f.name == "2026-10-10.jsonl" ? 15 * MB : f.bytes;
    CHECK(left <= 200 * MB);
    CHECK(std::find(p.remove.begin(), p.remove.end(), "2026-11-20.jsonl") == p.remove.end());
    // today alone over the budget: never removed
    p = plan_files({{"2026-11-20.jsonl", 300 * MB}}, "2026-11-20", 200 * MB);
    CHECK(p.remove.empty() && p.compress.empty());
    // other names are not ours
    p = plan_files({{"notes.txt", 999 * MB}, {"2026-11-1x.jsonl", MB}}, "2026-11-20", MB);
    CHECK(p.remove.empty() && p.compress.empty());
}

static void test_rusage_budget_flag()
{
    CHECK(has(rusage_line(0, 0, 0.004 * 3600e9, 0, 3600, 3600), "\"within\":1"));   // 0.4 % of a core
    CHECK(has(rusage_line(0, 0, 0.006 * 3600e9, 0, 3600, 3600), "\"within\":0"));
}

// While IODisplayWrangler reports CurrentPowerState < 3, Sampler::watch_edges() polls display and AC edges in <= 2
// Meter operations with zero GPU BAR0 MMIO or flip-head sysctls, standby_skip() prevents stale lit GPU/flip state on
// 300 s off-readings and 32-bit RC6 wrap across > 5497 s of standby, and CurrentPowerState 4 resumes lit 1 Hz / 5 s
// sampling cleanly (#1041).
static void test_standby_watch_edges()
{
    FakeMeter m = surface();
    Sampler s(m);
    Period p;
    TelemetryState ts;

    s.second(1000, 100);
    s.counters(1000, 100);
    CHECK(s.display_on && *s.display_on == 1 && s.ac && *s.ac == 0);
    Reading r0 = take_reading(m, s, 1000, 100, false);
    ts.step(r0);
    p.taken(100, r0.display_on, r0.ac);

    // Panel powers off (CurrentPowerState 1): closing lit pass captures final RC6 and emits ev:"display" on:0.
    m.classes["IODisplayWrangler"]["IOPowerManagement.CurrentPowerState"] = N(1);
    m.sysctls["debug.bigsurfxe_gpu_power"] = gpu_text(0, 1000 + 390625 * 5, 0);
    s.second(1005, 105);
    s.counters(1005, 105);
    CHECK(s.display_on && *s.display_on == 0 && p.due(105, s.display_on, s.ac));
    Reading r_off = take_reading(m, s, 1005, 105, false);
    auto off_lines = ts.step(r_off);
    p.taken(105, r_off.display_on, r_off.ac);
    CHECK(has(off_lines[0], "\"ev\":\"display\"") && has(off_lines[0], "\"on\":0") && has(off_lines.back(), "\"gt_rc6\":500"));

    // Standby steady state: watch_edges() costs <= 2 registry reads and performs zero sysctls.
    s.standby_skip();
    m.ops = 0;
    m.log.clear();
    s.watch_edges();
    CHECK(m.ops <= 2);
    for (const auto &l : m.log)
        CHECK(l != "sysctl debug.bigsurfxe_gpu_power" && l != "sysctl debug.bigsurfxe_display_flip_heads" &&
              l.compare(0, 7, "sysctl ") != 0);
    CHECK(s.display_on && *s.display_on == 0 && s.ac && *s.ac == 0 && !p.due(110, s.display_on, s.ac));

    // AC transition while dark is caught in <= 2 ops and wakes Period::due immediately.
    m.classes["SAMPowerSource"]["ExternalConnected"] = N(1);
    m.ops = 0;
    m.log.clear();
    s.watch_edges();
    CHECK(m.ops <= 2);
    for (const auto &l : m.log)
        CHECK(l != "sysctl debug.bigsurfxe_gpu_power" && l != "sysctl debug.bigsurfxe_display_flip_heads");
    CHECK(s.display_on && *s.display_on == 0 && s.ac && *s.ac == 1 && p.due(115, s.display_on, s.ac));
    p.taken(115, s.display_on, s.ac);

    // 300 s dark telemetry reading: zero GPU/flip sysctls, per-core thermals still read, no stale lit GPU/flips emitted.
    m.ops = 0;
    m.log.clear();
    Reading r_dark = take_reading(m, s, 1315, 415, true);
    CHECK(m.ops <= 45);
    // no BigSurfXe sysctl at all in the dark: the memory counters come from the BigSurfXeUapi property
    for (const auto &l : m.log) CHECK(l.compare(0, 20, "sysctl debug.bigsurf") != 0);
    CHECK(r_dark.core_c_max && *r_dark.core_c_max == 57 && !r_dark.gpu.ok && !r_dark.heads.ok);
    CHECK(r_dark.ws_fp && r_dark.xe_ttm_pages && *r_dark.xe_ttm_pages == 741344);
    auto dark_lines = ts.step(r_dark);
    CHECK(!has(dark_lines.back(), "\"gt_mhz\"") && !has(dark_lines.back(), "\"gt_rc6\"") && !has(dark_lines.back(), "\"flips\""));
    p.taken(415, r_dark.display_on, r_dark.ac);

    // Panel wakes (CurrentPowerState 4) after > 5497 s (32-bit RC6 wrap): watch_edges() transitions back to 1 in <= 2
    // ops, seeds fresh 1 Hz / 5 s baselines on the wake tick, and measures exact 1 s RC6 on the following tick.
    m.classes["IODisplayWrangler"]["IOPowerManagement.CurrentPowerState"] = N(4);
    m.sysctls["debug.bigsurfxe_gpu_power"] = gpu_text(350, 0x1234, 0);
    m.classes["BigSurfWiFi"]["TxDataCompleted"] = N(900);
    m.ops = 0;
    m.log.clear();
    s.watch_edges();
    CHECK(m.ops <= 2);
    for (const auto &l : m.log)
        CHECK(l != "sysctl debug.bigsurfxe_gpu_power" && l != "sysctl debug.bigsurfxe_display_flip_heads");
    CHECK(s.display_on && *s.display_on == 1 && s.ac && *s.ac == 1 && p.due(6415, s.display_on, s.ac));

    Second wake_sec = s.second(7315, 6415);
    Counters wake_c = s.counters(7315, 6415);
    CHECK(wake_sec.gt_rc6.size() == 2 && wake_sec.gt_rc6[0] == -1 && wake_sec.load[0] == -1);
    CHECK(wake_c.d.empty());
    m.sysctls["debug.bigsurfxe_gpu_power"] = gpu_text(0, 0x1234 + 390625, 0);
    Second next_sec = s.second(7316, 6416);
    CHECK(next_sec.gt_rc6[0] == 500);

    FakeMeter bare;
    Sampler bs(bare);
    bs.watch_edges();
    CHECK(bare.ops <= 2 && !bs.display_on && !bs.ac);
}

int main()
{
    test_counter_arithmetic();
    test_parsers();
    test_second_budget();
    test_counters_budget();
    test_standby_watch_edges();
    test_reading_budget_and_reuse();
    test_period_machine();
    test_telemetry_lines();
    test_minute_and_ring();
    test_window_plan();
    test_file_plan();
    test_rusage_budget_flag();
    test_wifi_ps_telemetry();
    test_memory_telemetry();
    test_app_class_telemetry_and_control();
    if (failures) {
        fprintf(stderr, "WindowTests: %d failures\n", failures);
        return 1;
    }
    puts("WindowTests OK");
    return 0;
}
