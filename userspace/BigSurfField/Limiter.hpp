// Limiter.hpp (Field F2a, #881): which mark or trigger becomes a run. Pure; times are seconds on the boot's tick clock
// (wall time steps after boot, #709/#720).
//
// Owner marks always run, except a second mark within `owner_coalesce_s` of the previous one, which is the same
// moment and counts on that run. Automatic triggers (F3) run only for a signature's first occurrence in a boot, at
// most once per signature per `per_signature_s`, at most `per_boot` runs a boot and `spacing_s` apart, and never in
// the first `boot_quiet_s` of a boot, at the login window or with the display off; anything else only counts.
#pragma once

#include <map>
#include <string>

namespace bsf {

struct LimiterConfig {
    double owner_coalesce_s = 5;
    double per_signature_s = 3600;
    unsigned per_boot = 8;
    double spacing_s = 30;
    double boot_quiet_s = 120;
};

enum class Verdict { Run, Coalesce, Count };

struct Decision {
    Verdict verdict;
    std::string reason;    // why it does not run
    std::string run;       // Coalesce: the run it counts on
};

class Limiter {
public:
    explicit Limiter(LimiterConfig c = {}) : cfg(c) {}

    // now: seconds since boot. session: someone is logged in; display_on: the panel is on.
    Decision owner_mark(double now)
    {
        if (has_owner && now - last_owner < cfg.owner_coalesce_s) {
            counts["owner"]++;
            return {Verdict::Coalesce, "within " + num(cfg.owner_coalesce_s) + " s of the previous mark", last_run};
        }
        return {Verdict::Run, "", ""};
    }

    Decision automatic(const std::string &sig, double now, bool session, bool display_on)
    {
        counts[sig]++;
        if (now < cfg.boot_quiet_s) return {Verdict::Count, "boot", ""};
        if (!session) return {Verdict::Count, "login window", ""};
        if (!display_on) return {Verdict::Count, "display off", ""};
        auto it = last_by_sig.find(sig);
        if (it != last_by_sig.end()) {
            if (now - it->second < cfg.per_signature_s) return {Verdict::Count, "signature within the hour", ""};
            return {Verdict::Count, "signature already captured this boot", ""};
        }
        if (auto_runs >= cfg.per_boot) return {Verdict::Count, "boot budget", ""};
        if (auto_runs && now - last_auto < cfg.spacing_s) return {Verdict::Count, "spacing", ""};
        return {Verdict::Run, "", ""};
    }

    // Previous-boot panic / unclean-shutdown triggers evaluate once at daemon startup, before the 120 s boot quiet
    // window or console login, and share the boot budget and per-signature deduplication (#874).
    Decision boot_automatic(const std::string &sig, double now)
    {
        (void)now;
        counts[sig]++;
        if (last_by_sig.count(sig)) return {Verdict::Count, "signature already captured this boot", ""};
        if (auto_runs >= cfg.per_boot) return {Verdict::Count, "boot budget", ""};
        return {Verdict::Run, "", ""};
    }

    // The caller took the run.
    void ran_owner(double now, const std::string &run)
    {
        has_owner = true;
        last_owner = now;
        last_run = run;
    }
    void ran_automatic(const std::string &sig, double now)
    {
        last_by_sig[sig] = now;
        auto_runs++;
        last_auto = now;
    }

    unsigned count(const std::string &sig) const
    {
        auto it = counts.find(sig);
        return it == counts.end() ? 0 : it->second;
    }

private:
    static std::string num(double v) { return std::to_string(int(v)); }
    LimiterConfig cfg;
    bool has_owner = false;
    double last_owner = 0, last_auto = 0;
    std::string last_run;
    unsigned auto_runs = 0;
    std::map<std::string, double> last_by_sig;
    std::map<std::string, unsigned> counts;
};

}  // namespace bsf
