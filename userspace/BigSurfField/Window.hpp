// Window.hpp (Field F1, #872): the rolling window's pure parts. Parsers for what the kexts publish (the GPU power
// text, BigSurfPowerSample<n>, the flip heads), the counter arithmetic, the 1 Hz and 5 s lines, the reduced minute
// tier, the in-memory rings and the plan for the window's files on disk. No system calls: Sampler.hpp reads through
// Meter, and bigsurf-field.cpp does the file work this file plans.
//
// The GPU power readout (debug.bigsurfxe_gpu_power) is sampled at 1 Hz: its handler (BigSurfXe::gpuPowerText,
// stagePowerText, bsxe_sx_power) takes no forcewake, sends no H2G and never sleeps, so it never wakes the GT; in
// RC6 the GT's act MHz reads 0.
#pragma once

#include "Json.hpp"

#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace bsf {

// ---- counter arithmetic --------------------------------------------------------------------------------------

// A 32-bit hardware counter (RAPL MSR 0x611/0x639/0x641/0x64d, GT_GFX_RC6) between two reads: it wraps, so the
// difference is modular.
inline uint64_t delta32(uint64_t prev, uint64_t now) { return uint32_t(uint32_t(now) - uint32_t(prev)); }

// A 64-bit software counter: a smaller value is a reset (driver reload, new boot), which has no delta.
inline bool delta64(uint64_t prev, uint64_t now, uint64_t &d)
{
    if (now < prev) return false;
    d = now - prev;
    return true;
}

// MSR 0x606 bits 12:8: energy status units, 1/2^ESU J per count.
inline unsigned rapl_esu(uint64_t msr606) { return unsigned((msr606 >> 8) & 0x1f); }
inline double rapl_uj(uint64_t counts, unsigned esu) { return double(counts) * 1e6 / double(1ull << esu); }

// ---- key=value text ------------------------------------------------------------------------------------------

// `key=<number>` as a whole token of [from, to) (start of text or after whitespace). Hex with 0x.
inline bool kv_num(const std::string &text, const char *key, double &v, size_t from = 0, size_t to = std::string::npos)
{
    const size_t kl = strlen(key);
    if (to > text.size()) to = text.size();
    for (size_t p = text.find(key, from); p != std::string::npos && p < to; p = text.find(key, p + 1)) {
        if (p + kl >= to || text[p + kl] != '=') continue;
        if (p > from && text[p - 1] != ' ' && text[p - 1] != '\n' && text[p - 1] != '\t') continue;
        const char *s = text.c_str() + p + kl + 1;
        char *e = nullptr;
        v = (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? double(strtoull(s, &e, 16)) : strtod(s, &e);
        return e != s;
    }
    return false;
}
inline bool kv_u64(const std::string &text, const char *key, uint64_t &v, size_t from = 0, size_t to = std::string::npos)
{
    const size_t kl = strlen(key);
    if (to > text.size()) to = text.size();
    for (size_t p = text.find(key, from); p != std::string::npos && p < to; p = text.find(key, p + 1)) {
        if (p + kl >= to || text[p + kl] != '=') continue;
        if (p > from && text[p - 1] != ' ' && text[p - 1] != '\n' && text[p - 1] != '\t') continue;
        const char *s = text.c_str() + p + kl + 1;
        char *e = nullptr;
        v = strtoull(s, &e, (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) ? 16 : 10);
        return e != s;
    }
    return false;
}
inline std::string kv_word(const std::string &text, const char *key, size_t from = 0, size_t to = std::string::npos)
{
    const size_t kl = strlen(key);
    if (to > text.size()) to = text.size();
    for (size_t p = text.find(key, from); p != std::string::npos && p < to; p = text.find(key, p + 1)) {
        if (p + kl >= to || text[p + kl] != '=') continue;
        if (p > from && text[p - 1] != ' ' && text[p - 1] != '\n' && text[p - 1] != '\t') continue;
        size_t s = p + kl + 1, e = s;
        while (e < to && text[e] != ' ' && text[e] != '\n' && text[e] != '\t' && text[e] != '\0') e++;
        return text.substr(s, e - s);
    }
    return "";
}

// ---- debug.bigsurfxe_gpu_power -------------------------------------------------------------------------------

struct GtPower {
    unsigned gt = 0;
    bool media = false, c6 = false;
    unsigned act = 0, min = 0, max = 0;
    uint64_t residency = 0;   // rc6= or mc6=, 1.28 us units, 32 bits
    bool ok = false;
};
struct GpuPower {
    bool ok = false;       // the sysctl answered
    int level = -1;
    uint64_t boosts = 0;
    std::vector<GtPower> gts;   // empty with gts=no-device or gts=stage-running
};

inline GpuPower parse_gpu_power(const std::string &text)
{
    GpuPower g;
    if (text.compare(0, 6, "level=")) return g;
    g.ok = true;
    double v = 0;
    size_t first = text.find('\n');
    if (kv_num(text, "level", v, 0, first)) g.level = int(v);
    kv_u64(text, "boosts", g.boosts, 0, first);
    for (size_t at = first; at != std::string::npos && at < text.size();) {
        size_t s = at + 1, e = text.find('\n', s);
        size_t end = e == std::string::npos ? text.size() : e;
        if (text.compare(s, 3, "gt=") == 0) {
            GtPower p;
            uint64_t u = 0;
            if (kv_u64(text, "gt", u, s, end)) p.gt = unsigned(u);
            p.ok = text.find(" err=", s) == std::string::npos || text.find(" err=", s) >= end;
            if (kv_u64(text, "media", u, s, end)) p.media = u != 0;
            if (kv_u64(text, "act", u, s, end)) p.act = unsigned(u);
            if (kv_u64(text, "min", u, s, end)) p.min = unsigned(u);
            if (kv_u64(text, "max", u, s, end)) p.max = unsigned(u);
            p.c6 = kv_word(text, "c", s, end) == "c6";
            if (!kv_u64(text, p.media ? "mc6" : "rc6", p.residency, s, end)) p.ok = false;
            g.gts.push_back(p);
        }
        at = e;
    }
    return g;
}

// ---- BigSurfPowerSample<n> (registry root, -bsp-telemetry; BigSurfPower.cpp report()) --------------------------

struct CpuSample {
    bool valid = false;            // raw_valid=1
    bool interval = false;         // interval_valid=1: the kext's own 1 s deltas are usable
    uint64_t aperf = 0, mperf = 0, tsc = 0;
    uint64_t d_aperf = 0, d_mperf = 0, d_tsc = 0;
    unsigned base_mhz = 0, generation = 0;
};

inline CpuSample parse_power_sample(const std::string &text)
{
    CpuSample c;
    uint64_t u = 0;
    c.valid = kv_u64(text, "raw_valid", u) && u == 1;
    c.interval = kv_u64(text, "interval_valid", u) && u == 1;
    kv_u64(text, "aperf", c.aperf);
    kv_u64(text, "mperf", c.mperf);
    kv_u64(text, "tsc", c.tsc);
    kv_u64(text, "delta_aperf", c.d_aperf);
    kv_u64(text, "delta_mperf", c.d_mperf);
    kv_u64(text, "delta_tsc", c.d_tsc);
    if (kv_u64(text, "base_mhz", u)) c.base_mhz = unsigned(u);
    if (kv_u64(text, "generation", u)) c.generation = unsigned(u);
    return c;
}

// Busy MHz and C0 permille of one interval (turbostat: base * APERF/MPERF, MPERF/TSC); false when unusable.
inline bool cpu_rates(uint64_t d_aperf, uint64_t d_mperf, uint64_t d_tsc, unsigned base_mhz, int &mhz, int &c0)
{
    if (!d_mperf || !d_tsc || !base_mhz) return false;
    mhz = int(double(base_mhz) * double(d_aperf) / double(d_mperf) + 0.5);
    c0 = int(1000.0 * double(d_mperf) / double(d_tsc) + 0.5);
    if (c0 > 1000) c0 = 1000;
    return true;
}

// ---- host_processor_info ticks ---------------------------------------------------------------------------------

struct Ticks {
    uint64_t user = 0, system = 0, idle = 0, nice = 0;
};
// Busy permille between two readings of one CPU; -1 without a tick in between.
inline int load_permille(const Ticks &a, const Ticks &b)
{
    const uint64_t busy = delta32(a.user, b.user) + delta32(a.system, b.system) + delta32(a.nice, b.nice);
    const uint64_t all = busy + delta32(a.idle, b.idle);
    return all ? int((busy * 1000 + all / 2) / all) : -1;
}

// ---- debug.bigsurfxe_display_flip_heads (bsxe_display_xnu.cpp FlipHeads: 4 x {u32 count, u32 failed, u64 tick}) --

struct FlipHeads {
    bool ok = false;
    uint32_t count[4] = {}, failed[4] = {};
    uint64_t last[4] = {};
};
inline FlipHeads parse_flip_heads(const std::string &raw)
{
    FlipHeads h;
    if (raw.size() < 64) return h;
    h.ok = true;
    for (int i = 0; i < 4; i++) {
        memcpy(&h.count[i], raw.data() + 16 * i, 4);
        memcpy(&h.failed[i], raw.data() + 16 * i + 4, 4);
        memcpy(&h.last[i], raw.data() + 16 * i + 8, 8);
    }
    return h;
}

// ---- lines ---------------------------------------------------------------------------------------------------

inline std::string fixed1(double v)
{
    char b[32];
    snprintf(b, sizeof b, "%.1f", v);
    return b;
}
inline std::string int_array(const std::vector<int> &v)
{
    std::string out = "[";
    for (size_t i = 0; i < v.size(); i++) out += (i ? "," : "") + (v[i] < 0 ? std::string("null") : std::to_string(v[i]));
    return out + "]";
}
// ,"key":[...] when any element was read; nothing when none was (a kext not loaded costs no bytes per line)
inline std::string opt_array(const char *key, const std::vector<int> &v)
{
    for (int x : v)
        if (x >= 0) return std::string(",\"") + key + "\":" + int_array(v);
    return "";
}

// One 1 Hz sample: GT act MHz and RC6 permille per GT, per-CPU busy MHz and C0 permille (the kext's 1 s deltas),
// per-CPU load permille (host ticks), the VM pressure level. -1 is "not read" (null in the line).
struct Second {
    double t = 0, up = 0;
    std::vector<int> gt_mhz, gt_rc6, mhz, c0, load;
    int mp = -1;
};
inline std::string second_line(const Second &s)
{
    return "{\"k\":\"s\",\"t\":" + fixed1(s.t) + ",\"up\":" + fixed1(s.up) + opt_array("gt", s.gt_mhz) +
           opt_array("rc6", s.gt_rc6) + opt_array("mhz", s.mhz) + opt_array("c0", s.c0) + opt_array("load", s.load) +
           (s.mp < 0 ? std::string() : ",\"mp\":" + std::to_string(s.mp)) + "}";
}

// One 5 s line of driver counter deltas (only the counters read twice in a row).
struct Counters {
    double t = 0, up = 0;
    std::map<std::string, uint64_t> d;
};
inline std::string counters_line(const Counters &c)
{
    std::string d = "{";
    for (const auto &kv : c.d) d += (d.size() > 1 ? "," : "") + jstr(kv.first) + ":" + jint(kv.second);
    return "{\"k\":\"c\",\"t\":" + fixed1(c.t) + ",\"up\":" + fixed1(c.up) + ",\"d\":" + d + "}}";
}

// The reduced tier: one line per minute, means of the 1 Hz values and sums of the counter deltas.
class Minute {
public:
    void add(const Second &s)
    {
        if (!n) t0 = s.t;
        n++;
        acc(gt, s.gt_mhz);
        acc(rc6, s.gt_rc6);
        acc(mhz, s.mhz);
        acc(c0, s.c0);
        acc(load, s.load);
        for (size_t i = 0; i < s.gt_mhz.size() && i < 1; i++)
            if (s.gt_mhz[i] > gt_max) gt_max = s.gt_mhz[i];
        if (s.mp > mp) mp = s.mp;
    }
    void add(const Counters &c)
    {
        for (const auto &kv : c.d) d[kv.first] += kv.second;
    }
    bool empty() const { return n == 0; }
    std::string line() const
    {
        std::string ds = "{";
        for (const auto &kv : d) ds += (ds.size() > 1 ? "," : "") + jstr(kv.first) + ":" + jint(kv.second);
        return "{\"k\":\"m\",\"t\":" + fixed1(t0) + ",\"n\":" + std::to_string(n) + opt_array("gt", means(gt)) +
               (gt_max < 0 ? std::string() : ",\"gt_max\":" + std::to_string(gt_max)) + opt_array("rc6", means(rc6)) +
               opt_array("mhz", means(mhz)) + opt_array("c0", means(c0)) + opt_array("load", means(load)) +
               (mp < 0 ? std::string() : ",\"mp_max\":" + std::to_string(mp)) + ",\"d\":" + ds + "}}";
    }

private:
    struct Acc { double sum = 0; unsigned n = 0; };
    static void acc(std::vector<Acc> &a, const std::vector<int> &v)
    {
        if (a.size() < v.size()) a.resize(v.size());
        for (size_t i = 0; i < v.size(); i++)
            if (v[i] >= 0) { a[i].sum += v[i]; a[i].n++; }
    }
    static std::vector<int> means(const std::vector<Acc> &a)
    {
        std::vector<int> v;
        for (const auto &x : a) v.push_back(x.n ? int(x.sum / x.n + 0.5) : -1);
        return v;
    }
    double t0 = 0;
    unsigned n = 0;
    std::vector<Acc> gt, rc6, mhz, c0, load;
    int gt_max = -1, mp = -1;
    std::map<std::string, uint64_t> d;
};

// A fixed-capacity ring of lines, oldest first.
class Ring {
public:
    explicit Ring(size_t capacity) : cap(capacity) {}
    void push(std::string s)
    {
        if (v.size() < cap) v.push_back(std::move(s));
        else { v[head] = std::move(s); head = (head + 1) % cap; }
    }
    std::vector<std::string> lines() const
    {
        std::vector<std::string> out;
        out.reserve(v.size());
        for (size_t i = 0; i < v.size(); i++) out.push_back(v[(head + i) % v.size()]);
        return out;
    }
    std::string text() const
    {
        std::string out;
        for (const auto &l : lines()) out += l + "\n";
        return out;
    }
    size_t size() const { return v.size(); }

private:
    size_t cap, head = 0;
    std::vector<std::string> v;
};

// Sizes of the window (#872): 10 minutes at 1 Hz, the 5 s counter lines of the same 10 minutes, 24 h of minutes.
constexpr size_t kSecondLines = 600, kCounterLines = 120, kMinuteLines = 1440;
constexpr double kFlushS = 60;   // the window goes to disk every minute, so an unclean shutdown keeps all but <= 60 s

// ---- the window's files ------------------------------------------------------------------------------------------
// window/<boot8>-<minute>.seg   one minute of 1 Hz and 5 s lines (written once, at the minute's flush)
// window/<boot8>.min            the reduced tier of a boot, one line appended per minute
// window/prev/                  the previous boot's segments, moved there at start (an unclean shutdown's window)

struct WindowFile {
    std::string name;
    double mtime = 0;
};
struct WindowPlan {
    std::vector<std::string> remove;        // names in window/
    std::vector<std::string> to_prev;       // names moved into window/prev/ (which is emptied first when non-empty)
    bool clear_prev = false;
};

inline bool parse_seg(const std::string &name, std::string &boot, long &minute)
{
    size_t dash = name.find('-');
    if (dash == std::string::npos || name.size() < 5 || name.compare(name.size() - 4, 4, ".seg")) return false;
    boot = name.substr(0, dash);
    char *e = nullptr;
    minute = strtol(name.c_str() + dash + 1, &e, 10);
    return e && strcmp(e, ".seg") == 0;
}

// At start (`starting`): the other boots' segments go to prev/; at every flush: this boot's segments older than the
// window, and minute files older than 24 h, go.
inline WindowPlan plan_window(const std::vector<WindowFile> &files, const std::string &boot, long now_minute,
                              double now, bool starting)
{
    WindowPlan p;
    for (const auto &f : files) {
        std::string b;
        long m = 0;
        if (parse_seg(f.name, b, m)) {
            if (b != boot) {
                if (starting) p.to_prev.push_back(f.name);
                else p.remove.push_back(f.name);
            } else if (m < now_minute - long(kSecondLines / 60)) p.remove.push_back(f.name);
        } else if (f.name.size() > 4 && f.name.compare(f.name.size() - 4, 4, ".min") == 0 &&
                   f.name.compare(0, boot.size(), boot) != 0 && now - f.mtime > 86400) {
            p.remove.push_back(f.name);
        }
    }
    p.clear_prev = !p.to_prev.empty();
    return p;
}

// ---- the daemon's own cost ----------------------------------------------------------------------------------------

// One hourly line from two rusage readings (CPU ns) and the wall time between them. Budget (#872): 0.5 % of one core.
constexpr double kBudgetPct = 0.5;
inline std::string rusage_line(double t, double up, double cpu_ns, double slow_ns, double wall_s, uint64_t samples)
{
    const double pct = wall_s > 0 ? cpu_ns / 1e9 / wall_s * 100 : 0;
    char b[32];
    snprintf(b, sizeof b, "%.4f", pct);
    return JObj().str("ev", "rusage").num("t", double(long(t))).num("up", double(long(up)))
        .num("wall_s", double(long(wall_s))).num("cpu_ms", double(long(cpu_ns / 1e6)))
        .num("slow_cpu_ms", double(long(slow_ns / 1e6))).raw("pct_core", b).raw("budget_pct", "0.5")
        .num("within", pct < kBudgetPct ? 1 : 0).num("samples", double(samples)).done();
}

}  // namespace bsf
