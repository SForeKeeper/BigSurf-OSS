// Spool.hpp (Field F2a, #881): retention of field runs. Pure: the caller lists the runs, this decides.
//
// - A filed run keeps issue.md and packet.json for good and its raw files for `raw_days` after its issue closed.
// - Over the budget, unfiled automatic runs go first, oldest first; then the raw files of filed runs, oldest first.
// - An owner mark is never removed before it is filed, whatever the budget.
#pragma once

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace bsf {

struct RunEntry {
    std::string name;
    uint64_t bytes = 0;         // the whole directory
    uint64_t kept_bytes = 0;    // issue.md + packet.json
    bool owner = false;         // an owner mark (trigger "owner")
    bool filed = false;         // state.json names its issue
    double closed_days = -1;    // days since that issue closed, -1 while open
    double age_days = 0;
    bool raw_removed = false;   // only issue.md and packet.json are left
};

enum class Evict { RemoveAll, RemoveRaw };

struct Eviction {
    std::string name;
    Evict what;
};

struct SpoolConfig {
    uint64_t budget = 1536ull << 20;   // field runs: 1.5 GiB of #872's 2 GiB
    double raw_days = 30;
};

inline std::vector<Eviction> plan_retention(std::vector<RunEntry> runs, SpoolConfig cfg = {})
{
    std::vector<Eviction> out;
    uint64_t total = 0;
    for (const auto &r : runs) total += r.raw_removed ? r.kept_bytes : r.bytes;
    auto drop_raw = [&](RunEntry &r) {
        out.push_back({r.name, Evict::RemoveRaw});
        total -= r.bytes - r.kept_bytes;
        r.raw_removed = true;
    };
    for (auto &r : runs)
        if (r.filed && !r.raw_removed && r.closed_days >= cfg.raw_days) drop_raw(r);
    std::stable_sort(runs.begin(), runs.end(), [](const RunEntry &a, const RunEntry &b) { return a.age_days > b.age_days; });
    for (auto &r : runs) {
        if (total <= cfg.budget) break;
        if (!r.owner && !r.filed) {
            out.push_back({r.name, Evict::RemoveAll});
            total -= r.bytes;
            r.bytes = 0;
        }
    }
    for (auto &r : runs) {
        if (total <= cfg.budget) break;
        if (r.filed && !r.raw_removed && r.bytes) drop_raw(r);
    }
    return out;
}

}  // namespace bsf
