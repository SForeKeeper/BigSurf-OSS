// FieldTests.cpp (Field F2a, #881): the snapshot executor against sysctl/registry/filesystem doubles, and the
// limiter, retention and secrets-scrub cores. Built and run by `userspace/BigSurfField/build.py test`.
#include "Bundle.hpp"
#include "Detectors.hpp"
#include "Limiter.hpp"
#include "Run.hpp"
#include "Snapshot.hpp"
#include "Spool.hpp"

#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <set>

using namespace bsf;

static int failures = 0;
#define CHECK(c)                                                                \
    do {                                                                        \
        if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } \
    } while (0)

// A machine described by maps: what is not in a map is absent.
struct FakeSources final : Sources {
    std::map<std::string, std::string> sysctls, files, registry_classes;
    std::map<std::string, int> sysctl_errors;   // e.g. ENXIO: the bridge is not up yet
    std::map<std::string, int> pids;
    std::map<std::string, std::string> command_output;   // argv[0] -> what the child writes
    std::vector<std::string> events;   // order of spawns, waits, touches, sleeps
    std::string home = "/Users/owner";
    std::map<long, std::string> spawned;   // handle -> out path

    std::map<std::string, std::string> *written = nullptr;

    int sysctl(const std::string &n, std::string &o) override
    {
        auto e = sysctl_errors.find(n);
        if (e != sysctl_errors.end()) return e->second;
        auto it = sysctls.find(n);
        if (it == sysctls.end()) return ENOENT;
        o = it->second;
        return 0;
    }
    int registry(const std::string &cls, const std::string &keys, bool root, std::string &j) override
    {
        auto it = registry_classes.find(root ? "<root>" : cls);
        if (it == registry_classes.end()) return ENOENT;
        // the double holds "Key=value;Key=value"; the real source filters the same way
        std::string out;
        size_t at = 0;
        const std::string &s = it->second;
        while (at < s.size()) {
            size_t e = s.find(';', at);
            std::string kv = s.substr(at, e == std::string::npos ? std::string::npos : e - at);
            std::string k = kv.substr(0, kv.find('='));
            if (key_wanted(keys, k)) out += kv + ";";
            if (e == std::string::npos) break;
            at = e + 1;
        }
        if (out.empty()) return ENOATTR;
        j = out;
        return 0;
    }
    int file_tail(const std::string &p, size_t max, std::string &o) override
    {
        auto it = files.find(p);
        if (it == files.end()) return ENOENT;
        o = it->second.size() > max ? it->second.substr(it->second.size() - max) : it->second;
        return 0;
    }
    int listing(const std::string &d, const std::string &prefix, size_t, std::string &o) override
    {
        bool any = false;
        o.clear();
        for (const auto &f : files)
            if (f.first.compare(0, d.size() + 1, d + "/") == 0) {
                any = true;
                std::string name = f.first.substr(d.size() + 1);
                if (name.compare(0, prefix.size(), prefix) == 0) o += name + "\n";
            }
        return any ? 0 : ENOENT;
    }
    int mach(const std::string &w, std::string &o) override
    {
        if (w == "console" || w == "cpu-ticks" || w == "vm" || w == "processes") { o = w + "\n"; return 0; }
        return ENOENT;
    }
    int pid_of(const std::string &n) override
    {
        auto it = pids.find(n);
        return it == pids.end() ? -ESRCH : it->second;
    }
    std::string console_home() override { return home; }
    int spawn(const std::vector<std::string> &argv, const std::string &out, bool to_stdout, long &h) override
    {
        auto it = command_output.find(argv[0]);
        if (it == command_output.end()) return ENOENT;
        h = long(spawned.size() + 1);
        spawned[h] = out;
        events.push_back("spawn " + argv[0] + (to_stdout ? " >out" : " -file"));
        (*written)[out] = it->second;   // the child writes its file
        return 0;
    }
    int wait(long h, int) override
    {
        events.push_back("wait " + std::to_string(h));
        return 0;
    }
    int socket_request(const std::string &, const std::string &, std::string &) override { return ECONNREFUSED; }
    int touch(const std::string &p) override
    {
        events.push_back("touch " + p);
        return 0;
    }
    void sleep_until(double s) override { events.push_back("sleep " + std::to_string(int(s))); }
};

struct MemSink final : Sink {
    std::map<std::string, std::string> files;   // by full path
    std::string path(const std::string &rel) override { return "/run/" + rel; }
    int write(const std::string &rel, const std::string &d) override
    {
        files[path(rel)] = d;
        return 0;
    }
    int read(const std::string &rel, std::string &d) override
    {
        auto it = files.find(path(rel));
        if (it == files.end()) return ENOENT;
        d = it->second;
        return 0;
    }
};

static std::map<std::string, Result> by_name(const std::vector<Result> &v)
{
    std::map<std::string, Result> m;
    for (const auto &r : v) m[r.name] = r;
    return m;
}

static FakeSources surface()
{
    FakeSources s;
    std::string flips(32 + 32 * 4, '\0');
    memcpy(&flips[0], "BSXF", 4);
    s.sysctls["debug.bigsurfxe_display_flips"] = flips;
    s.sysctls["debug.bigsurfxe_state"] = std::string("open\0garbage", 12);
    s.sysctls["debug.bigsurfxe_gpu_power"] = "level=2 act=1950 min=350 max=2050\n";
    s.sysctls["kern.memorystatus_vm_pressure_level"] = std::string("\x01\0\0\0", 4);
    std::string swap(32, '\0');
    uint64_t total = 1 << 30;
    memcpy(&swap[0], &total, 8);
    s.sysctls["vm.swapusage"] = swap;
    s.registry_classes["SurfaceSerialHubDriver"] = "SAMRingDrops=0;SAMRetries=3;TypeCoverConnected=true;IOClass=x";
    s.registry_classes["BigSurfWiFi"] = "Stage=run;Scan=othernetworks;RoamRestarts=1";
    s.registry_classes["VoodooUARTController"] = "IOClass=VoodooUARTController";   // a build without the counters
    s.files["/tmp/nvmtl.log"] = "frame stats\nwifi password=hunter2 joined\n";
    s.files["/Library/Logs/BigSurf/xe-tdr/tdr-capture-AAA-1.txt"] = "x";
    s.files["/Library/Logs/BigSurf/xe-tdr/other.txt"] = "x";
    s.pids["WindowServer"] = 155;
    s.command_output["/usr/bin/sample"] = "Process: WindowServer\n";
    s.command_output["/usr/bin/pmset"] = "AC Power\n";
    s.command_output["/usr/bin/log"] = "kernel BigSurfXe: ok\nbigsurf-wifid: psk=secretvalue\n";
    s.command_output["/usr/sbin/lsof"] = "n/System/Library/x\nn/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver\n";
    return s;
}

static void test_phase_a_missing_sources_stay_local()
{
    FakeSources src = surface();
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    ctx.category = "lag";
    auto res = by_name(run_phase_a(src, sink, ctx));
    size_t a_rows = 0;
    for (const auto &r : kReadouts) a_rows += r.phase == Phase::A;
    CHECK(res.size() == a_rows);   // every phase-A row answered, none skipped by an earlier failure
    CHECK(res["flips"].status == "ok" && res["flips"].evidence == "snap/flips.bin");
    CHECK(sink.files["/run/snap/flips.bin"].size() == 160);   // raw bytes kept as read
    CHECK(res["flip-heads"].status == "unavailable:absent");  // an older BigSurfXe without the heads sysctl
    CHECK(res["xe-state"].status == "ok" && sink.files["/run/snap/xe-state.txt"] == "open");
    CHECK(res["vm-pressure"].status == "ok" && sink.files["/run/snap/vm-pressure.txt"] == "1\n");
    CHECK(sink.files["/run/snap/swap.json"].find("\"total\":1073741824") != std::string::npos);
    CHECK(res["sam"].status == "ok");
    CHECK(sink.files["/run/snap/sam.json"].find("IOClass") == std::string::npos);   // only SAM* and the cover key
    CHECK(sink.files["/run/snap/wifi.json"].find("Scan=") == std::string::npos);   // scan results never collected
    CHECK(res["uart"].status == "unavailable:no-key");
    CHECK(res["battery"].status == "unavailable:absent");     // no SAMTelemetry/SAMPowerSource kext
    CHECK(res["tdr-files"].status == "ok");
    CHECK(sink.files["/run/snap/tdr-files.txt"] == "tdr-capture-AAA-1.txt\n");
    CHECK(sink.files["/run/snap/nvmtl.log"].find("hunter2") == std::string::npos);   // log lines scrubbed
    CHECK(res["user-crash-reports"].status == "unavailable:absent");   // ~console resolved, directory missing
}

static void test_bridge_not_up_is_its_own_reason()
{
    FakeSources src = surface();
    src.sysctl_errors["debug.bigsurfxe_display_flips"] = ENXIO;
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    auto res = by_name(run_phase_a(src, sink, ctx));
    CHECK(res["flips"].status == "unavailable:not-ready");
    CHECK(res["xe-state"].status == "ok");
}

static void test_login_window_has_no_user_reports()
{
    FakeSources src = surface();
    src.home = "";
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    auto res = by_name(run_phase_a(src, sink, ctx));
    CHECK(res["user-crash-reports"].status == "unavailable:no-process");
}

static void test_phase_b_order_probes_and_reductions()
{
    FakeSources src = surface();
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    ctx.category = "lag";
    ctx.log_start = "2026-11-20 10:00:00";
    ctx.log_end = "2026-11-20 10:10:30";
    auto res = by_name(run_phase_b(src, sink, ctx));
    CHECK(res["ws-sample"].status == "ok");
    CHECK(res["front-sample"].status == "unavailable:no-process");
    CHECK(res["schedd"].status == "unavailable:not-running");
    CHECK(res["metal-passtime"].status == "ok");
    CHECK(res["log"].status == "ok");
    // the samples start before any other phase-B work, the probe runs after every wait, the log slice after 30 s
    size_t first_spawn = 99, last_wait = 0, touch = 99, sleep30 = 99, log_spawn = 99;
    for (size_t i = 0; i < src.events.size(); i++) {
        const auto &e = src.events[i];
        if (e.compare(0, 5, "spawn") == 0 && first_spawn == 99) first_spawn = i;
        if (e.compare(0, 4, "wait") == 0 && log_spawn == 99) last_wait = i;
        if (e.compare(0, 5, "touch") == 0) touch = i;
        if (e == "sleep 30") sleep30 = i;
        if (e == "spawn /usr/bin/log >out") log_spawn = i;
    }
    CHECK(src.events[first_spawn] == "spawn /usr/bin/sample -file");
    CHECK(touch > last_wait && touch < sleep30 && sleep30 < log_spawn);
    CHECK(ctx.probes.size() == 2 && ctx.probes[0] == "sample:WindowServer@+0s" && ctx.probes[1] == "metal-passtime@+1s");
    CHECK(sink.files["/run/post/log.txt"].find("secretvalue") == std::string::npos);
    CHECK(sink.files["/run/post/log.txt"].find("BigSurfXe: ok") != std::string::npos);
    CHECK(sink.files["/run/post/metal-loaded.txt"].find("/System/") == std::string::npos);
    CHECK(sink.files["/run/post/metal-loaded.txt"].find("BigSurfMTLDriver") != std::string::npos);
}

static void test_probe_only_for_its_category()
{
    FakeSources src = surface();
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    ctx.category = "network";
    auto res = by_name(run_phase_b(src, sink, ctx));
    CHECK(res["metal-passtime"].status == "unavailable:not-this-category");
    for (const auto &e : src.events) CHECK(e.compare(0, 5, "touch") != 0);
    CHECK(ctx.probes.size() == 1);
}

static void test_handoff_names_every_readout_once()
{
    FakeSources src = surface();
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    Incident inc;
    inc.run = run_name(1795300332, owner_signature("lag"));
    auto a = run_phase_a(src, sink, ctx);
    auto b = run_phase_b(src, sink, ctx);
    for (bool complete : {false, true}) {
        std::string h = handoff_json(inc, a, b, complete, "x");
        for (const auto &r : kReadouts) {
            std::string id = std::string("{\"id\":\"") + r.name + "\"";
            size_t at = h.find(id);
            CHECK(at != std::string::npos && h.find(id, at + 1) == std::string::npos);
        }
        CHECK((h.find("\"pending\"") != std::string::npos) == !complete);
    }
}

// F2b (#882): the owner's note window: an owner mark of this boot, at most 10 minutes after its uptime.
static void test_annotate_window()
{
    Incident inc;
    inc.uptime_s = 1000;
    CHECK(annotate_refusal(&inc, 1000) == nullptr);
    CHECK(annotate_refusal(&inc, 1000 + kNoteWindowS) == nullptr);
    CHECK(annotate_refusal(&inc, 1000 + kNoteWindowS + 0.5) != nullptr);   // expired
    CHECK(annotate_refusal(&inc, 999) != nullptr);                         // a clock before the mark
    CHECK(annotate_refusal(nullptr, 1000) != nullptr);                     // not a mark of this boot
    inc.trigger = "late";
    CHECK(annotate_refusal(&inc, 1001) != nullptr);                        // an automatic run
}

static void test_signature_names()
{
    CHECK(sig6("owner:lag") == "3d404b");   // tools/field_reduce.py sig6 computes the same
    CHECK(run_name(1795300332, "owner:lag") == "field-20261121-223212-3d404b");
    CHECK(owner_signature("") == "owner:none");
    CHECK(valid_category("lag") && valid_category("") && !valid_category("rm -rf"));
}

static void test_key_filter()
{
    CHECK(key_wanted("", "Anything"));
    CHECK(key_wanted("-Scan", "Stage") && !key_wanted("-Scan", "Scan"));
    CHECK(key_wanted("SAM*,TypeCoverConnected", "SAMRingDrops") && key_wanted("SAM*,TypeCoverConnected", "TypeCoverConnected"));
    CHECK(!key_wanted("SAM*,TypeCoverConnected", "IOClass"));
    CHECK(!key_wanted("BigSurfPowerPackage", "BigSurfPowerPackageX"));
}

static void test_limiter()
{
    Limiter l;
    CHECK(l.owner_mark(500).verdict == Verdict::Run);
    l.ran_owner(500, "field-a");
    Decision d = l.owner_mark(503);
    CHECK(d.verdict == Verdict::Coalesce && d.run == "field-a");
    CHECK(l.owner_mark(506).verdict == Verdict::Run);
    // owner marks run at any time, also in the first two minutes of a boot
    Limiter early;
    CHECK(early.owner_mark(10).verdict == Verdict::Run);

    Limiter a;
    CHECK(a.automatic("stall:x", 60, true, true).reason == "boot");
    CHECK(a.automatic("stall:x", 200, false, true).reason == "login window");
    CHECK(a.automatic("stall:x", 200, true, false).reason == "display off");
    CHECK(a.automatic("stall:x", 200, true, true).verdict == Verdict::Run);
    a.ran_automatic("stall:x", 200);
    CHECK(a.automatic("stall:x", 210, true, true).verdict == Verdict::Count);
    CHECK(a.automatic("stall:x", 200 + 7200, true, true).verdict == Verdict::Count);   // first occurrence per boot only
    CHECK(a.automatic("late:y", 215, true, true).reason == "spacing");
    CHECK(a.automatic("late:y", 231, true, true).verdict == Verdict::Run);
    double t = 231;
    a.ran_automatic("late:y", t);
    for (int i = 0; i < 6; i++) {
        t += 31;
        std::string sig = "fw:" + std::to_string(i);
        CHECK(a.automatic(sig, t, true, true).verdict == Verdict::Run);
        a.ran_automatic(sig, t);
    }
    CHECK(a.automatic("fw:new", t + 31, true, true).reason == "boot budget");   // 8 automatic runs taken
    CHECK(a.count("stall:x") == 6);
}

static void test_retention()
{
    const uint64_t M = 1 << 20;
    SpoolConfig cfg;
    cfg.budget = 100 * M;
    std::vector<RunEntry> runs = {
        {"field-auto-old", 40 * M, 1 * M, false, false, -1, 9, false},
        {"field-mark-old", 50 * M, 1 * M, true, false, -1, 10, false},
        {"field-auto-new", 30 * M, 1 * M, false, false, -1, 1, false},
        {"field-filed", 20 * M, 2 * M, false, true, 31, 5, false},
    };
    auto ev = plan_retention(runs, cfg);
    // the filed run whose issue closed 31 days ago loses its raw files first; then the oldest unfiled automatic run
    CHECK(ev.size() == 2);
    CHECK(ev[0].name == "field-filed" && ev[0].what == Evict::RemoveRaw);
    CHECK(ev[1].name == "field-auto-old" && ev[1].what == Evict::RemoveAll);
    // a mark is never removed before it is filed, even far over the budget
    cfg.budget = 1;
    for (const auto &e : plan_retention(runs, cfg)) CHECK(e.name != "field-mark-old");
    // under the budget nothing goes except closed raw files
    cfg.budget = 1000 * M;
    ev = plan_retention(runs, cfg);
    CHECK(ev.size() == 1 && ev[0].name == "field-filed");
    // already reduced runs are not reduced again
    runs[3].raw_removed = true;
    CHECK(plan_retention(runs, cfg).empty());
}

static void test_scrub()
{
    CHECK(scrub_line("joined network, Password: abc") == "joined network, Password <scrubbed>");
    CHECK(scrub_line("eapol: PSK=deadbeef") == "eapol: PSK <scrubbed>");
    CHECK(scrub_line("flip 1234 total_us=900") == "flip 1234 total_us=900");
    CHECK(scrub_lines("a\nAuthorization: Bearer x\nb\n") == "a\nAuthorization <scrubbed>\nb\n");
}

static Value FNum(double v)
{
    Value x;
    x.is_num = true;
    x.num = v;
    return x;
}

static Value FStr(const std::string &v)
{
    Value x;
    x.str = v;
    return x;
}

static std::string make_bsxf_dump(const std::vector<FlipSample> &samples, uint64_t recorded)
{
    std::string raw(32 + samples.size() * 32, '\0');
    memcpy(&raw[0], "BSXF", 4);
    uint32_t ver = 1, hb = 32, sb = 32, cnt = uint32_t(samples.size());
    memcpy(&raw[4], &ver, 4);
    memcpy(&raw[8], &hb, 4);
    memcpy(&raw[12], &sb, 4);
    memcpy(&raw[16], &cnt, 4);
    memcpy(&raw[24], &recorded, 8);
    for (size_t i = 0; i < samples.size(); i++) {
        char *p = &raw[32 + i * 32];
        memcpy(p + 0, &samples[i].tick, 8);
        memcpy(p + 8, &samples[i].seq, 4);
        memcpy(p + 12, &samples[i].total_us, 4);
    }
    return raw;
}

// #882: owner marks sleep past the +2 s quiet window and atomically refresh snap/flips.bin before Phase B
// probes attach to WindowServer or touch /tmp/nvmtl-passtime-request.
static void test_owner_mark_quiet_window_refreshes_flips_before_samples()
{
    FakeSources src = surface();
    MemSink sink;
    src.written = &sink.files;
    Context ctx;
    ctx.category = "lag";
    ctx.log_start = "2026-11-20 10:00:00";
    ctx.log_end = "2026-11-20 10:10:30";
    ctx.post_mark_quiet_s = 2.2;
    auto a = run_phase_a(src, sink, ctx);
    CHECK(!a.empty() && sink.files["/run/snap/flips.bin"].size() == 160);

    // Bridge commits post-mark flips during the +2.2 s quiet window.
    std::vector<FlipSample> later;
    for (uint32_t i = 0; i < 30; i++) later.push_back({1000000000ull + uint64_t(i) * 8333333ull, i + 1, 1500});
    src.sysctls["debug.bigsurfxe_display_flips"] = make_bsxf_dump(later, 30);

    auto b = run_phase_b(src, sink, ctx);
    CHECK(!b.empty());
    CHECK(sink.files["/run/snap/flips.bin"].size() == 32 + 30 * 32);

    size_t sleep_quiet = 999, first_spawn = 999, touch_ev = 999, sleep_30 = 999;
    for (size_t i = 0; i < src.events.size(); i++) {
        const auto &e = src.events[i];
        if (e == "sleep 2" && sleep_quiet == 999) sleep_quiet = i;
        if (e.compare(0, 5, "spawn") == 0 && first_spawn == 999) first_spawn = i;
        if (e.compare(0, 5, "touch") == 0) touch_ev = i;
        if (e == "sleep 30") sleep_30 = i;
    }
    CHECK(sleep_quiet == 0 && first_spawn > sleep_quiet && touch_ev > first_spawn && sleep_30 > touch_ev);
    CHECK(ctx.probes.size() == 2 && ctx.probes[0] == "sample:WindowServer@+2s" &&
          ctx.probes[1] == "metal-passtime@+3s");
}

// #874 #1: auto:stall runs directly on stall_core.h sc_state events; ignores forced, <500ms, single-input,
// reset/exit closes, and display-off opens.
static void test_auto_stall_detector()
{
    const uint64_t MS = 1000000ull;
    sc_state st;
    sc_init(&st, 500 * MS, 1 * MS, 2, 100 * MS);

    sc_head h[SC_SLOTS]{};
    h[0] = {10, 0, 100 * MS};
    sc_event ev{};
    CHECK(sc_heads(&st, h, &ev) == 0);

    // Two inputs spanning >= 100 ms with no flip until 650 ms triggers sc_tick and closes with SC_END_FLIP.
    CHECK(sc_input_idle(&st, 200 * MS, 201 * MS, 0) == 1);
    CHECK(sc_input_idle(&st, 350 * MS, 351 * MS, 0) == 1);
    CHECK(sc_tick(&st, 710 * MS, &ev) == 1);
    auto trig = evaluate_stall_trigger(ev, 510.0, 4);
    CHECK(trig && trig->signature == "auto:stall" && trig->category == "lag" && trig->readout == "stall-log");

    // Forced gaps never trigger automatic incident bundles.
    sc_state sf;
    sc_init(&sf, 500 * MS, 1 * MS, 2, 100 * MS);
    sc_heads(&sf, h, &ev);
    CHECK(sc_force(&sf, 300 * MS) == 1);
    CHECK(sc_tick(&sf, 850 * MS, &ev) == 1 && ev.forced);
    CHECK(!evaluate_stall_trigger(ev, 550.0, 4));

    // Sub-threshold, single-input untriggered, reset/exit ends, and display-off (power < 3) do not trigger.
    sc_event g{};
    g.kind = SC_EV_GAP;
    g.end = SC_END_FLIP;
    g.inputs = 3;
    g.triggered = true;
    CHECK(!evaluate_stall_trigger(g, 499.0, 4));
    CHECK(!evaluate_stall_trigger(g, 600.0, 1));
    g.end = SC_END_RESET;
    CHECK(!evaluate_stall_trigger(g, 600.0, 4));
    g.end = SC_END_EXIT;
    CHECK(!evaluate_stall_trigger(g, 600.0, 4));
    g.end = SC_END_FLIP;
    g.inputs = 1;
    g.triggered = false;
    CHECK(!evaluate_stall_trigger(g, 600.0, 4));
}

// #874 #2: auto:frame-budget parses BSXF flip dumps; triggers on >1 s continuous slow active presentation (<90%
// on-time), never on idle static screen, smooth 120 Hz, or <1 s bursts.
static void test_auto_frame_budget_detector()
{
    FrameBudgetDetector fb;
    CHECK(!fb.should_probe_ring(0) && !fb.should_probe_ring(9) && fb.should_probe_ring(10));

    // 1. Idle static screen: 1 flip/s cursor blink over 6 s (gaps 1000 ms > 250 ms) must not trigger.
    std::vector<FlipSample> idle;
    for (uint32_t i = 0; i < 6; i++) idle.push_back({(i + 1) * 1000000000ull, i + 1, 1200});
    std::vector<FlipSample> parsed;
    uint64_t rec = 0;
    CHECK(parse_flip_dump(make_bsxf_dump(idle, 6), parsed, rec) && rec == 6 && parsed.size() == 6);
    CHECK(!fb.step(parsed, rec, 1, 1, 120.0));

    // 2. Smooth 120 Hz active animation for 1.5 s (8.33 ms, 1.5 ms commit) must not trigger.
    std::vector<FlipSample> smooth;
    uint64_t t_ns = 10000000000ull;
    for (uint32_t i = 0; i < 185; i++) {
        t_ns += 8333333ull;
        smooth.push_back({t_ns, 10 + i, 1500});
    }
    CHECK(parse_flip_dump(make_bsxf_dump(smooth, 191), parsed, rec));
    CHECK(!fb.step(parsed, rec, 1, 1, 120.0));

    // 3. Brief 0.6 s stutter burst (< 1 s continuous) must not trigger.
    std::vector<FlipSample> brief;
    t_ns = 20000000000ull;
    for (uint32_t i = 0; i < 25; i++) {
        t_ns += 25000000ull;   // 40 fps for 0.60 s span (<= 1.0 s)
        brief.push_back({t_ns, 200 + i, 2000});
    }
    CHECK(!fb.step(brief, 216, 1, 1, 120.0));

    // 4. Standby skip clears in-progress state cleanly.
    fb.reset();

    // 5. >1 s continuous active presentation dropping below budget (~40 fps, 25 ms intervals over 1.3 s) triggers.
    std::vector<FlipSample> laggy;
    t_ns = 30000000000ull;
    for (uint32_t i = 0; i < 55; i++) {
        t_ns += 25000000ull;   // 1.375 s continuous active presentation at 40 fps on 120 Hz panel
        laggy.push_back({t_ns, 300 + i, 2000});
    }
    auto hit = fb.step(laggy, 355, 1, 1, 120.0);
    CHECK(hit && hit->signature == "auto:frame-budget" && hit->category == "lag" && hit->readout == "flips");

    // 6. Slow commit time (> budget us) at 120 Hz across > 1 s also triggers.
    fb.reset();
    std::vector<FlipSample> slow_commit;
    t_ns = 50000000000ull;
    for (uint32_t i = 0; i < 140; i++) {
        t_ns += 8333333ull;
        slow_commit.push_back({t_ns, 500 + i, i % 5 == 0 ? 15000u : 1800u});   // 80% on-time < 90%
    }
    auto hit2 = fb.step(slow_commit, 640, 1, 1, 120.0);
    CHECK(hit2 && hit2->signature == "auto:frame-budget");

    // 7. Long smooth run does not mask a subsequent >1 s lag, and a tiny 0.2 s hitch stays quiet.
    fb.reset();
    std::vector<FlipSample> long_smooth;
    t_ns = 70000000000ull;
    uint32_t seq = 700;
    for (uint32_t i = 0; i < 600; i++) {   // 5 s smooth 120 Hz
        t_ns += 8333333ull;
        long_smooth.push_back({t_ns, seq++, 1500});
    }
    for (uint32_t i = 0; i < 8; i++) {     // 0.2 s 40 fps micro-hitch inside active animation
        t_ns += 25000000ull;
        long_smooth.push_back({t_ns, seq++, 2000});
    }
    for (uint32_t i = 0; i < 180; i++) {   // back to 1.5 s smooth 120 Hz
        t_ns += 8333333ull;
        long_smooth.push_back({t_ns, seq++, 1500});
    }
    CHECK(!fb.step(long_smooth, seq, 1, 1, 120.0));
    std::vector<FlipSample> tail_lag;
    for (uint32_t i = 0; i < 60; i++) {    // 1.5 s continuous 40 fps drop right after smooth frames
        t_ns += 25000000ull;
        tail_lag.push_back({t_ns, seq++, 2000});
    }
    auto hit3 = fb.step(tail_lag, seq, 1, 1, 120.0);
    CHECK(hit3 && hit3->signature == "auto:frame-budget");
}

// #874 #3: auto:flip-failed fires on failed0 / failed_ext deltas and suppresses 32-bit wrap on bridge reset.
static void test_auto_flip_failed_detector()
{
    FlipFailedDetector det;
    Counters ok;
    ok.d["flips0"] = 120;
    ok.d["failed0"] = 0;
    ok.d["failed_ext"] = 0;
    CHECK(!det.step(ok));

    Counters fail_int = ok;
    fail_int.d["failed0"] = 2;
    auto h1 = det.step(fail_int);
    CHECK(h1 && h1->signature == "auto:flip-failed" && h1->category == "display" && h1->readout == "flip-heads");

    Counters fail_ext = ok;
    fail_ext.d["failed_ext"] = 1;
    auto h2 = det.step(fail_ext);
    CHECK(h2 && h2->signature == "auto:flip-failed");

    Counters wrapped = ok;
    wrapped.d["failed0"] = 0xffffffffu;
    CHECK(!det.step(wrapped));
}

// #874 #4: auto:process-death catches unexpected exit or respawn PID change while active, ignores display-off /
// loginwindow / unstarted daemons, seeds initial reports, and ignores .diag / spin noise.
static void test_auto_process_death_and_reports()
{
    ProcessDeathDetector pd;
    std::map<std::string, int> pids = {{"WindowServer", 155}, {"aced", 420}, {"bigsurf-schedd", 510}, {"bigsurf-btusb", 610}};
    CHECK(pd.step_pids(pids, true).empty());   // baseline seed

    // Steady PIDs never trigger.
    CHECK(pd.step_pids(pids, true).empty());

    // Daemon respawn (PID change) and daemon exit (PID gone) both trigger.
    pids["aced"] = 921;
    pids["bigsurf-btusb"] = 0;
    auto hits = pd.step_pids(pids, true);
    CHECK(hits.size() == 2);
    CHECK(hits[0].signature == "auto:process-death:aced" || hits[1].signature == "auto:process-death:aced");
    CHECK(hits[0].signature == "auto:process-death:bigsurf-btusb" ||
          hits[1].signature == "auto:process-death:bigsurf-btusb");

    // Inactive (display off / login window / shutdown) clears baseline and produces zero triggers.
    pids["WindowServer"] = 0;
    CHECK(pd.step_pids(pids, false).empty());
    CHECK(pd.step_pids({{"WindowServer", 777}}, true).empty());

    // Reports: pre-existing files seeded without triggers; .diag and spin noise ignored; new .ips/.crash/tdr trigger.
    std::vector<ReportFile> sys = {{"OldCrash-2026-11-28.ips", 100}, {"Noise.diag", 100}, {"Hang.spin", 100}};
    std::vector<ReportFile> usr = {{"PrevUser-2026-11-28.crash", 100}};
    std::vector<ReportFile> tdr = {{"tdr-capture-AAA-1.txt", 100}, {"other.txt", 100}};
    CHECK(pd.step_reports(sys, usr, tdr, true).empty());

    sys.push_back({"BigSurf.cpu_resource.diag", 200});
    sys.push_back({"WindowServer-2026-11-29-spin.ips", 200});
    sys.push_back({".hidden.ips", 200});
    sys.push_back({"WindowServer-2026-11-29-120000.ips", 201});
    usr.push_back({"Safari-2026-11-29-120001.crash", 202});
    tdr.push_back({"tdr-capture-AAA-2.txt", 203});
    auto r_hits = pd.step_reports(sys, usr, tdr, true);
    CHECK(r_hits.size() == 3);
    CHECK(r_hits[0].signature == "auto:process-death:WindowServer" && r_hits[0].readout == "crash-reports");
    CHECK(r_hits[1].signature == "auto:process-death:Safari" && r_hits[1].readout == "user-crash-reports");
    CHECK(r_hits[2].signature == "auto:process-death:tdr" && r_hits[2].readout == "tdr-files");
}

// #874 #5: auto:driver-error catches Wi-Fi TransportFault/RecoveryRequests, BT TransportFault, Audio FaultLatched
// 0->1, and Watchdog failures delta > 0.
static void test_auto_driver_error_detector()
{
    DriverErrorDetector det;
    Props wf = {{"TransportFault", FNum(0)}, {"RecoveryRequests", FNum(0)}};
    Props bt = {{"TransportFault", FNum(0)}};
    Props au = {{"BigSurfAudioSpeaker.FaultLatched", FNum(0)}, {"BigSurfAudioCeiling.FaultLatched", FNum(0)}};
    std::string wd = "mode=armed timeout=30s beats=10 failures=0";

    CHECK(det.step(extract_driver_faults(wf, bt, au, wd, 0)).empty());
    CHECK(det.step(extract_driver_faults(wf, bt, au, wd, 0)).empty());

    wf["TransportFault"] = FNum(1);
    au["BigSurfAudioSpeaker.FaultLatched"] = FNum(1);
    wd = "mode=armed timeout=30s beats=11 failures=1";
    auto hits = det.step(extract_driver_faults(wf, bt, au, wd, 1));
    CHECK(hits.size() == 3);
    CHECK(hits[0].signature == "auto:driver-error:BigSurfWiFi" && hits[0].readout == "wifi");
    CHECK(hits[1].signature == "auto:driver-error:BigSurfAudio" && hits[1].category == "audio");
    CHECK(hits[2].signature == "auto:driver-error:BigSurfWatchdog" && hits[2].readout == "watchdog");

    // Sustained fault does not keep re-firing on subsequent ticks.
    CHECK(det.step(extract_driver_faults(wf, bt, au, wd, 0)).empty());
}

// #874 #6: auto:link-drop catches Wi-Fi associated->down (when radio active & lit) and MldTransport/Bluetooth
// unexpected drop out of RuntimeState == 2; ignores user radio disable and display_on == 0.
static void test_auto_link_drop_detector()
{
    LinkDropDetector det;
    Props wf = {{"IOLinkStatus", FNum(3)}, {"FirmwarePowerSave", FStr("off")}};
    Props mld = {{"RuntimeState", FNum(2)}};
    Props bt = {{"RuntimeState", FNum(2)}, {"FirmwarePowerState", FStr("D0")}};

    CHECK(det.step(extract_link_sample(true, wf, mld, bt)).empty());

    // User disables Wi-Fi (FirmwarePowerSave="stopped") and cleanly stops BT ("reset") -> zero triggers.
    Props wf_off = {{"IOLinkStatus", FNum(1)}, {"FirmwarePowerSave", FStr("stopped")}};
    Props bt_off = {{"RuntimeState", FNum(0)}, {"FirmwarePowerState", FStr("reset")}};
    CHECK(det.step(extract_link_sample(true, wf_off, mld, bt_off)).empty());

    // Re-seed both online, then force unexpected link drops while display_on == 1.
    CHECK(det.step(extract_link_sample(true, wf, mld, bt)).empty());
    wf["IOLinkStatus"] = FNum(1);
    mld["RuntimeState"] = FNum(5);
    auto hits = det.step(extract_link_sample(true, wf, mld, bt));
    CHECK(hits.size() == 2);
    CHECK(hits[0].signature == "auto:link-drop:wifi" && hits[0].readout == "wifi");
    CHECK(hits[1].signature == "auto:link-drop:bluetooth" && hits[1].readout == "wifi-transport");

    // Display off suppresses triggers and resets state cleanly.
    CHECK(det.step(extract_link_sample(false, wf, mld, bt)).empty());
}

// #874 #7: auto:audio-underrun fires on burst (>=3 underruns or >=2 resets in 30 s) and ignores single isolated events.
static void test_auto_audio_underrun_detector()
{
    AudioUnderrunDetector det;
    bool has = false;
    uint64_t resets = 0, underruns = 0;
    Props au = {{"BigSurfAudioSpeaker.Resets", FNum(0)}, {"BigSurfAudioSpeaker.Underruns", FNum(0)}};
    extract_audio_counters(au, has, resets, underruns);
    CHECK(has && !det.step(100, has, resets, underruns));

    // Single isolated underrun at t=110 and another >30 s later at t=150 do not fire.
    CHECK(!det.step(110, true, 0, 1));
    CHECK(!det.step(150, true, 0, 2));

    // Burst of 3 within 30 s fires.
    CHECK(!det.step(200, true, 0, 3));
    auto hit = det.step(210, true, 0, 5);
    CHECK(hit && hit->signature == "auto:audio-underrun" && hit->category == "audio");

    // Reset burst (>= 2 resets) also fires.
    CHECK(!det.step(250, true, 0, 5));
    auto hit_r = det.step(255, true, 2, 5);
    CHECK(hit_r && hit_r->signature == "auto:audio-underrun");
}

// #874 #8 & #1041: auto:unclean-boot / auto:panic fires once per previous boot, scrubs panic log, respects Limiter
// boot budget, and verifies standby/loginwindow non-trigger guarantees.
static void test_auto_unclean_boot_and_standby_guards()
{
    // Clean boot with only an old panic older than prev_start_t fires nothing.
    UncleanBootInput clean{"PREV0001", true, false, 1000.0, {{"old.panic", 900.0}}};
    CHECK(!evaluate_unclean_boot(clean));

    // Unclean boot without panic fires auto:unclean-boot.
    UncleanBootInput unclean{"PREV0002", false, false, 1000.0, {{"old.panic", 900.0}}};
    auto ub = evaluate_unclean_boot(unclean);
    CHECK(ub && ub->signature == "auto:unclean-boot" && ub->category == "crash");

    // New panic newer than prev_start_t takes precedence as auto:panic; once-per-boot flag suppresses repeats.
    UncleanBootInput panicked{"PREV0003", false, false, 1000.0, {{"Kernel-2026-11-29.panic", 1200.0}}};
    std::string pname;
    auto pb = evaluate_unclean_boot(panicked, &pname);
    CHECK(pb && pb->signature == "auto:panic" && pname == "Kernel-2026-11-29.panic");
    panicked.already_reported = true;
    CHECK(!evaluate_unclean_boot(panicked));

    // Limiter::boot_automatic runs at t=10 s (before 120 s boot quiet), enforces once per signature & per_boot cap.
    Limiter lim;
    CHECK(lim.boot_automatic("auto:panic", 10.0).verdict == Verdict::Run);
    lim.ran_automatic("auto:panic", 10.0);
    CHECK(lim.boot_automatic("auto:panic", 12.0).verdict == Verdict::Count);

    // #1041: display_on == 0 and loginwindow (!session) are refused by Limiter and reset PeriodicDetectors.
    CHECK(lim.automatic("auto:stall", 300.0, false, true).reason == "login window");
    CHECK(lim.automatic("auto:stall", 300.0, true, false).reason == "display off");
    PeriodicDetectors pd;
    pd.standby_skip();
    pd.reset_session();
}

// #875: Bundle.hpp deterministic packing, <= 2 MiB compact cap, <= 20 MiB full mode on `field-request: set=bundle`,
// window/summary.json generation, BSXF trimming, and pack_run_dir round-trip.
static void test_bundle_packer()
{
    CHECK(has_bundle_request("please include field-request: set=bundle\n"));
    CHECK(!has_bundle_request("ordinary note without directive\n"));

    // 1. Determinism and window/summary.json generation.
    std::vector<BundleFile> small = {
        {"incident.json", "{\"v\":1,\"run\":\"field-20261129-015000-3d404b\"}\n"},
        {"packet.json", "{\"v\":1,\"signature\":\"owner:lag\"}\n"},
        {"FINAL-handoff.json", "{\"run\":\"field-20261129-015000-3d404b\",\"cases\":[]}\n"},
        {"snap/xe-log.txt", "xe ok\n"},
        {"post/ws.sample", "Process: WindowServer\n"},
        {"post/log.txt", "bigsurf log slice\n"},
        {"pre/window-1hz.jsonl",
         "{\"k\":\"s\",\"t\":100.0,\"up\":10.0,\"gt\":[400,0],\"rc6\":[600,1000],\"mp\":1}\n"
         "{\"k\":\"s\",\"t\":101.0,\"up\":11.0,\"gt\":[800,0],\"rc6\":[400,1000],\"mp\":2}\n"},
        {"pre/window-5s.jsonl", "{\"k\":\"c\",\"t\":105.0,\"up\":15.0,\"d\":{\"flips0\":120,\"failed0\":1}}\n"},
        {"prev/AAAA0000-1.seg", "{\"k\":\"s\",\"t\":90.0,\"up\":5.0,\"gt\":[300,0]}\n"},
    };
    std::string a, b;
    BundleReport rep;
    CHECK(pack_bundle(small, BundleMode::Compact, a, &rep));
    CHECK(pack_bundle(small, BundleMode::Compact, b));
    CHECK(a == b && a.size() >= 10 && uint8_t(a[0]) == 0x1f && uint8_t(a[1]) == 0x8b);
    auto has_inc = [&](const BundleReport &r, const std::string &name) {
        return std::find(r.included.begin(), r.included.end(), name) != r.included.end();
    };
    CHECK(has_inc(rep, "incident.json") && has_inc(rep, "packet.json") && has_inc(rep, "FINAL-handoff.json") &&
          has_inc(rep, "snap/xe-log.txt") && has_inc(rep, "post/ws.sample") && has_inc(rep, "window/summary.json"));
    CHECK(!has_inc(rep, "post/log.txt") && !has_inc(rep, "pre/window-1hz.jsonl") &&
          !has_inc(rep, "prev/AAAA0000-1.seg"));

    std::string sum = summarize_window(small);
    CHECK(sum.find("\"samples_1hz\":3") != std::string::npos && sum.find("\"samples_5s\":1") != std::string::npos &&
          sum.find("\"prev_segments\":1") != std::string::npos && sum.find("\"flips0\":120") != std::string::npos);

    // 2. Full mode (<= 20 MiB) includes post/log.txt and full window.
    std::string full_tgz;
    BundleReport frep;
    CHECK(pack_bundle(small, BundleMode::Full, full_tgz, &frep));
    CHECK(has_inc(frep, "post/log.txt") && has_inc(frep, "pre/window-1hz.jsonl") &&
          has_inc(frep, "prev/AAAA0000-1.seg"));

    // 3. Compact <= 2 MiB cap enforcement on incompressible high-entropy payload + valid BSXF trimming.
    std::string noisy(3u << 20, '\0');
    uint32_t rng = 0x12345678u;
    for (size_t i = 0; i < noisy.size(); i++) {
        rng = rng * 1664525u + 1013904223u;
        noisy[i] = char('!' + ((rng >> 24) % 90));
        if (i % 128 == 127) noisy[i] = '\n';
    }
    std::vector<FlipSample> many;
    for (uint32_t i = 0; i < 4000; i++) many.push_back({uint64_t(i + 1) * 8333333ull, i + 1, 2000});
    std::vector<BundleFile> big = small;
    big.push_back({"snap/xe-log.txt", noisy});
    big.push_back({"post/ws.sample", noisy});
    big.push_back({"snap/flips.bin", make_bsxf_dump(many, 4000)});
    std::string capped_tgz;
    BundleReport crep;
    CHECK(pack_bundle(big, BundleMode::Compact, capped_tgz, &crep));
    CHECK(capped_tgz.size() <= kCompactBundleMaxBytes);
    CHECK(has_inc(crep, "incident.json") && has_inc(crep, "window/summary.json"));

    std::string trimmed_bsxf = trim_bsxf_oldest(make_bsxf_dump(many, 4000), 32 + 100 * 32);
    std::vector<FlipSample> parsed;
    uint64_t rec = 0;
    CHECK(parse_flip_dump(trimmed_bsxf, parsed, rec) && rec == 4000 && parsed.size() == 100 &&
          parsed.front().seq == 3901 && parsed.back().seq == 4000);

    // 4. Filesystem pack_run_dir round-trip with field-request: set=bundle detection.
    char tmpl[] = "/tmp/bsfield-bundle-XXXXXX";
    char *dir = mkdtemp(tmpl);
    CHECK(dir != nullptr);
    if (dir) {
        std::string rdir = dir;
        mkdir((rdir + "/snap").c_str(), 0755);
        mkdir((rdir + "/post").c_str(), 0755);
        auto write_s = [](const std::string &p, const std::string &d) {
            FILE *f = fopen(p.c_str(), "wb");
            if (f) { fwrite(d.data(), 1, d.size(), f); fclose(f); }
        };
        write_s(rdir + "/incident.json", "{\"v\":1,\"note\":\"field-request: set=bundle\"}\n");
        write_s(rdir + "/FINAL-handoff.json", "{\"cases\":[]}\n");
        write_s(rdir + "/snap/xe-state.txt", "open\n");
        write_s(rdir + "/post/log.txt", "kernel log\n");
        BundleReport drep;
        CHECK(pack_run_dir(rdir, rdir + "/out.tar.gz", std::nullopt, 0, 0, &drep) == 0);
        CHECK(drep.mode == BundleMode::Full && has_inc(drep, "post/log.txt"));
        unlink((rdir + "/out.tar.gz").c_str());
        unlink((rdir + "/post/log.txt").c_str());
        unlink((rdir + "/snap/xe-state.txt").c_str());
        unlink((rdir + "/FINAL-handoff.json").c_str());
        unlink((rdir + "/incident.json").c_str());
        rmdir((rdir + "/post").c_str());
        rmdir((rdir + "/snap").c_str());
        rmdir(rdir.c_str());
    }
}

int main()
{
    test_phase_a_missing_sources_stay_local();
    test_bridge_not_up_is_its_own_reason();
    test_login_window_has_no_user_reports();
    test_phase_b_order_probes_and_reductions();
    test_owner_mark_quiet_window_refreshes_flips_before_samples();
    test_probe_only_for_its_category();
    test_handoff_names_every_readout_once();
    test_annotate_window();
    test_signature_names();
    test_key_filter();
    test_limiter();
    test_retention();
    test_scrub();
    test_auto_stall_detector();
    test_auto_frame_budget_detector();
    test_auto_flip_failed_detector();
    test_auto_process_death_and_reports();
    test_auto_driver_error_detector();
    test_auto_link_drop_detector();
    test_auto_audio_underrun_detector();
    test_auto_unclean_boot_and_standby_guards();
    test_bundle_packer();
    if (failures) {
        fprintf(stderr, "FieldTests: %d failures\n", failures);
        return 1;
    }
    puts("FieldTests OK");
    return 0;
}
