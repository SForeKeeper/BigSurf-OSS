// Run.hpp (Field F2a, #881): a field run's name and the JSON files the recorder writes into it. Pure.
//
//   /Users/Shared/bigsurf/runs/field-<UTC stamp>-<sig6>/   incident.json  snap/  post/  FINAL-handoff.json
//
// sig6 is the first 6 hex digits of FNV-1a 32 of the signature (tools/field_reduce.py sig6 computes the same), so a
// run directory's name says which signature it holds. FINAL-handoff.json has one case per readout (id, status
// `ok` or `unavailable:<reason>`, evidence file), the layout `surface.py run-status` reads.
#pragma once

#include "Json.hpp"
#include "Snapshot.hpp"

#include <cstdint>
#include <ctime>
#include <string>
#include <vector>

namespace bsf {

inline uint32_t fnv1a(const std::string &s)
{
    uint32_t h = 2166136261u;
    for (unsigned char c : s) { h ^= c; h *= 16777619u; }
    return h;
}

inline std::string sig6(const std::string &signature)
{
    char b[16];
    snprintf(b, sizeof b, "%08x", fnv1a(signature));
    return std::string(b, 6);
}

inline const char *const kCategories[] = {"lag", "input", "display", "network", "battery", "audio", "crash", "other"};

inline bool valid_category(const std::string &c)
{
    if (c.empty()) return true;
    for (const char *k : kCategories)
        if (c == k) return true;
    return false;
}

inline std::string owner_signature(const std::string &category) { return "owner:" + (category.empty() ? "none" : category); }

inline std::string utc_stamp(time_t t, const char *fmt)
{
    struct tm tm;
    gmtime_r(&t, &tm);
    char b[40];
    strftime(b, sizeof b, fmt, &tm);
    return b;
}

inline std::string run_name(time_t wall, const std::string &signature)
{
    return "field-" + utc_stamp(wall, "%Y%m%d-%H%M%S") + "-" + sig6(signature);
}

struct Incident {
    std::string run, boot, trigger = "owner", via, category, note, signature, readout;
    double t = 0, uptime_s = 0;
    uint64_t tick = 0;
    uint32_t numer = 1, denom = 1;
    long snap_ms = -1, phase_b_ms = -1;
    unsigned occurrences = 1;
    std::vector<std::string> probes;
    std::string recorder;   // the recorder's build (commit) when known
};

// F2b (#882): the owner's note window. After a mark the owner may pick a category and type a note for 10 minutes,
// measured on the boot's uptime clock (wall time steps after boot, #709/#720). Only an owner mark of this recorder's
// boot (it is in the recorder's memory) can be annotated; a later note goes through `note`, the device agent's path.
constexpr double kNoteWindowS = 600;

// nullptr when `annotate` may change `inc` at uptime `now_s`, else the reason (`inc` null: not a mark of this boot).
inline const char *annotate_refusal(const Incident *inc, double now_s)
{
    if (!inc) return "not a mark of this boot";
    if (inc->trigger != "owner") return "not an owner mark";
    if (now_s < inc->uptime_s || now_s - inc->uptime_s > kNoteWindowS) return "the 10-minute note window has closed";
    return nullptr;
}

inline std::string incident_json(const Incident &i)
{
    std::string probes = "[";
    for (size_t k = 0; k < i.probes.size(); k++) probes += (k ? "," : "") + jstr(i.probes[k]);
    probes += "]";
    JObj o;
    o.u64("v", 1).str("run", i.run).num("t", i.t).u64("tick", i.tick).str("boot", i.boot).str("trigger", i.trigger)
        .str("via", i.via).str("category", i.category).str("note", i.note).str("signature", i.signature)
        .num("snap_ms", double(i.snap_ms));
    if (!i.readout.empty()) o.str("readout", i.readout);
    if (i.phase_b_ms >= 0) o.num("phase_b_ms", double(i.phase_b_ms));
    o.raw("probes", probes).u64("occurrences", i.occurrences).num("uptime_s", i.uptime_s)
        .raw("timebase", "{\"numer\":" + jint(i.numer) + ",\"denom\":" + jint(i.denom) + "}");
    if (!i.recorder.empty()) o.str("recorder", i.recorder);
    return o.done() + "\n";
}

// complete: phase B finished; before that its rows read `pending`.
inline std::string handoff_json(const Incident &i, const std::vector<Result> &a, const std::vector<Result> &b,
                                bool complete, const std::string &end_utc)
{
    std::string cases = "[";
    bool first = true;
    auto add = [&](const Result &r) {
        cases += std::string(first ? "" : ",") + JObj().str("id", r.name).str("status", r.status)
                     .str("evidence", r.evidence).str("issue", r.issue).done();
        first = false;
    };
    for (const auto &r : a) add(r);
    if (complete) for (const auto &r : b) add(r);
    else
        for (const auto &r : kReadouts)
            if (r.phase == Phase::B) add({r.name, "pending", "-", r.issue});
    cases += "]";
    JObj o;
    o.str("run", i.run).str("start_utc", utc_stamp(time_t(i.t), "%Y-%m-%dT%H:%M:%SZ"));
    if (complete) o.str("end_utc", end_utc);
    o.num("snap_ms", double(i.snap_ms)).str("signature", i.signature).raw("cases", cases);
    return o.done() + "\n";
}

// The per-boot record: one JSON object of named text fields (already JSON values).
inline std::string boot_json(const std::vector<std::pair<std::string, std::string>> &fields)
{
    JObj o;
    o.u64("v", 1);
    for (const auto &f : fields) o.raw(f.first, f.second);
    return o.done() + "\n";
}

}  // namespace bsf
