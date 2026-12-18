// Detectors.hpp (Field F3, #874): pure state machines for all automatic incident triggers.
//
// Feeds from three places in bigsurf-field.cpp:
//   1. the 50 ms stall loop hook (auto:stall, only when stall_core.h emits a gap/trigger event),
//   2. the calm 5 s lit counter pass (auto:frame-budget, auto:flip-failed, auto:process-death,
//      auto:driver-error, auto:link-drop, auto:audio-underrun),
//   3. daemon startup boot inspection (auto:panic / auto:unclean-boot).
//
// Zero system calls or IOKit queries live here so FieldTests.cpp tests the exact production code against
// recorded BSXF flip rings and synthetic driver inputs. While display_on == 0 (dark standby, #1041) or at the
// login window (!session), bigsurf-field.cpp skips the periodic detectors completely and calls standby_skip() /
// reset_session() so stale pre-sleep baselines never trigger on wake or logout.
#pragma once

#include "Limiter.hpp"
#include "Sampler.hpp"
#include "stall_core.h"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace bsf {

// Trigger output handed to Recorder::trigger_automatic() and Limiter::automatic().
struct TriggerSpec {
    std::string signature;    // stable key for Limiter and F5 issue matching
    std::string category;     // config/field.json category (lag, display, crash, network, audio)
    std::string readout;      // Readouts.hpp id for F5 parent routing, or "" for category fallback
    std::string note;         // concise human summary with zero secrets
    std::string extra_file;   // optional relative path under run dir (e.g. "snap/panic.log")
    std::string extra_data;   // optional scrubbed file contents
};

// ---- 1. auto:stall ----------------------------------------------------------------------------------------------

// Evaluates one stall_core.h event emitted by bigsurf-stall.c's 50 ms loop.
// Ignores operator forced gaps, shutdown/reset ends (SC_END_RESET/SC_END_EXIT), display-off opens, and
// single-input events that did not cross sc_tick's sustained-input trigger criteria.
inline std::optional<TriggerSpec> evaluate_stall_trigger(const sc_event &ev, double gap_ms, int display_power,
                                                         double threshold_ms = 500.0)
{
    if (ev.forced || gap_ms < threshold_ms) return std::nullopt;
    if (ev.kind == SC_EV_GAP && ev.end != SC_END_FLIP && ev.end != SC_END_LOST) return std::nullopt;
    if (!ev.triggered && ev.inputs < 2) return std::nullopt;
    if (display_power >= 0 && display_power < 3) return std::nullopt;
    TriggerSpec t;
    t.signature = "auto:stall";
    t.category = "lag";
    t.readout = "stall-log";
    t.note = "input-to-flip stall " + std::to_string(long(gap_ms + 0.5)) + " ms (slot " +
             std::to_string(ev.slot) + ", inputs " + std::to_string(ev.inputs) + ")";
    return t;
}

// ---- 2. auto:frame-budget ---------------------------------------------------------------------------------------

// One BSXF v1 flip sample (kexts/BigSurfXe/glue/xnu/display/bsxe_display_xnu.cpp FlipDump).
struct FlipSample {
    uint64_t tick = 0;
    uint32_t seq = 0;
    uint32_t total_us = 0;
};

// Parses `debug.bigsurfxe_display_flips` (BSXF v1: 32-byte header, >=32-byte sample stride).
inline bool parse_flip_dump(const std::string &raw, std::vector<FlipSample> &out, uint64_t &recorded)
{
    out.clear();
    recorded = 0;
    if (raw.size() < 32 || memcmp(raw.data(), "BSXF", 4) != 0) return false;
    uint32_t ver = 0, hb = 0, sb = 0, count = 0;
    memcpy(&ver, raw.data() + 4, 4);
    memcpy(&hb, raw.data() + 8, 4);
    memcpy(&sb, raw.data() + 12, 4);
    memcpy(&count, raw.data() + 16, 4);
    memcpy(&recorded, raw.data() + 24, 8);
    if (ver != 1 || hb < 32 || sb < 32 || count > 8192 || uint64_t(hb) + uint64_t(sb) * count > raw.size())
        return false;
    out.reserve(count);
    for (uint32_t i = 0; i < count; i++) {
        const char *s = raw.data() + hb + size_t(sb) * i;
        FlipSample f;
        memcpy(&f.tick, s, 8);
        memcpy(&f.seq, s + 8, 4);
        memcpy(&f.total_us, s + 12, 4);
        out.push_back(f);
    }
    return true;
}

struct FrameBudgetConfig {
    uint64_t min_flips_5s = 10;    // avoids reading 256 KiB BSXF dump on quiet/idle 5 s ticks
    double min_span_s = 1.0;       // continuous active presentation must strictly exceed 1 s
    double window_s = 1.5;         // sliding active window so long smooth runs cannot mask a >1 s lag
    unsigned min_intervals = 10;   // minimum intervals in a qualifying active segment
    double max_gap_ms = 250.0;     // larger gap breaks continuous presentation (idle/reading pause)
    double ontime_min = 0.90;      // triggers when on-time share drops strictly below 90 %
    double interval_slack = 1.25;  // allows minor vblank jitter around 1000/refresh_hz ms
    double commit_slack = 1.25;    // slow commit return duration threshold against refresh period
};

// Detects sustained frame-budget misses across >1 s of continuous active presentation while ignoring idle screens.
class FrameBudgetDetector {
public:
    explicit FrameBudgetDetector(FrameBudgetConfig c = {}) : cfg(c) {}

    bool should_probe_ring(uint64_t flips0_delta) const { return flips0_delta >= cfg.min_flips_5s; }

    void seed(uint64_t recorded, uint64_t newest_tick = 0)
    {
        reset_segment();
        have_recorded = true;
        last_recorded = recorded;
        last_tick = newest_tick;
    }

    void reset()
    {
        reset_segment();
        have_recorded = false;
        last_recorded = 0;
        last_tick = 0;
    }

    // Processes chronological samples; returns a trigger if any >1 s sliding window within continuous active
    // presentation falls below 90 % on-time frames against `refresh_hz`.
    std::optional<TriggerSpec> step(const std::vector<FlipSample> &samples, uint64_t recorded, uint32_t numer,
                                    uint32_t denom, double refresh_hz)
    {
        if (!recorded || samples.empty() || !denom) {
            if (!recorded) reset();
            return std::nullopt;
        }
        if (have_recorded && recorded < last_recorded) reset();

        size_t start = 0;
        if (have_recorded) {
            if (recorded == last_recorded) return std::nullopt;
            const uint64_t fresh = recorded - last_recorded;
            start = fresh >= samples.size() ? 0 : samples.size() - size_t(fresh);
        }
        have_recorded = true;
        last_recorded = recorded;

        const double hz = refresh_hz >= 24.0 && refresh_hz <= 240.0 ? refresh_hz : 120.0;
        const double period_ms = 1000.0 / hz;
        const double interval_budget_ms = period_ms * cfg.interval_slack;
        const double commit_budget_us = period_ms * 1000.0 * cfg.commit_slack;
        auto to_ns = [&](uint64_t tk) { return double(tk) * double(numer) / double(denom); };

        std::optional<TriggerSpec> hit;
        auto evaluate_window = [&]() {
            if (hit || window.size() < cfg.min_intervals) return;
            const double span_s = (window.back().end_ns - window.front().start_ns) / 1e9;
            if (span_s <= cfg.min_span_s) return;
            const double ratio = double(window_ontime) / double(window.size());
            if (ratio < cfg.ontime_min) {
                TriggerSpec t;
                t.signature = "auto:frame-budget";
                t.category = "lag";
                t.readout = "flips";
                char buf[160];
                snprintf(buf, sizeof buf, "frame budget miss: %.0f%% on-time (%u/%zu) over %.2f s at %.0f Hz",
                         ratio * 100.0, window_ontime, window.size(), span_s, hz);
                t.note = buf;
                hit = t;
            }
        };

        for (size_t i = start; i < samples.size(); i++) {
            const FlipSample &f = samples[i];
            if (f.tick <= last_tick) continue;
            last_tick = f.tick;
            const double t_ns = to_ns(f.tick);
            if (!seg_active) {
                seg_active = true;
                last_seg_ns = t_ns;
                window.clear();
                window_ontime = 0;
                continue;
            }
            const double dt_ms = (t_ns - last_seg_ns) / 1e6;
            if (dt_ms < 0 || dt_ms > cfg.max_gap_ms) {
                evaluate_window();
                last_seg_ns = t_ns;
                window.clear();
                window_ontime = 0;
                continue;
            }
            const bool ontime = dt_ms <= interval_budget_ms && double(f.total_us) <= commit_budget_us;
            window.push_back({last_seg_ns, t_ns, ontime});
            if (ontime) window_ontime++;
            last_seg_ns = t_ns;
            while (window.size() > cfg.min_intervals &&
                   (window.back().end_ns - window[1].start_ns) / 1e9 >= cfg.window_s) {
                if (window.front().ontime) window_ontime--;
                window.pop_front();
            }
            evaluate_window();
        }
        if (hit) reset_segment();
        return hit;
    }

private:
    struct Interval {
        double start_ns = 0;
        double end_ns = 0;
        bool ontime = false;
    };

    void reset_segment()
    {
        seg_active = false;
        last_seg_ns = 0;
        window.clear();
        window_ontime = 0;
    }

    FrameBudgetConfig cfg;
    bool have_recorded = false;
    uint64_t last_recorded = 0, last_tick = 0;
    bool seg_active = false;
    double last_seg_ns = 0;
    std::deque<Interval> window;
    unsigned window_ontime = 0;
};

// ---- 3. auto:flip-failed ----------------------------------------------------------------------------------------

// Consumes 5 s Sampler::counters() deltas (`failed0`, `failed_ext`). Rejects >= 0x80000000u so a bridge reset
// that shrinks 32-bit counters is never misinterpreted as billions of failed flips.
class FlipFailedDetector {
public:
    std::optional<TriggerSpec> step(const Counters &c) const
    {
        auto get = [&](const char *k) -> uint64_t {
            auto it = c.d.find(k);
            if (it == c.d.end() || it->second >= 0x80000000ull) return 0;
            return it->second;
        };
        const uint64_t f0 = get("failed0");
        const uint64_t fext = get("failed_ext");
        if (!f0 && !fext) return std::nullopt;
        TriggerSpec t;
        t.signature = "auto:flip-failed";
        t.category = "display";
        t.readout = "flip-heads";
        t.note = "flip failed or timed out: failed0=+" + std::to_string(f0) + " failed_ext=+" + std::to_string(fext);
        return t;
    }
};

// ---- 4. auto:process-death --------------------------------------------------------------------------------------

inline const char *const kWatchedDaemons[] = {
    "WindowServer",
    "bigsurf-schedd",
    "aced",
    "bigsurf-wifi-supplicant",
    "bigsurf-wifid",
    "wpa_supplicant",
    "bigsurf-btusb",
    "bigsurf-heartbeat",
};

struct ReportFile {
    std::string name;
    double mtime = 0;
};

inline bool ends_with(const std::string &s, const char *suffix)
{
    const size_t n = strlen(suffix);
    return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
}

inline std::string ascii_lower(std::string s)
{
    for (char &c : s) c = char(tolower((unsigned char)c));
    return s;
}

// True for macOS crash/panic reports (.ips, .crash, .panic), ignoring hidden files, .diag resource logs,
// and spin/hang noise.
inline bool is_crash_report_name(const std::string &name)
{
    if (name.empty() || name[0] == '.') return false;
    const std::string low = ascii_lower(name);
    if (low.find(".diag") != std::string::npos || low.find("spin") != std::string::npos) return false;
    return ends_with(low, ".ips") || ends_with(low, ".crash") || ends_with(low, ".panic");
}

inline bool is_tdr_capture_name(const std::string &name)
{
    return name.compare(0, 12, "tdr-capture-") == 0;
}

// Extracts stable process stem from `<proc>-YYYY-MM-DD-...ips` so repeated crashes keep one signature.
inline std::string report_process_stem(const std::string &name)
{
    size_t cut = name.find('-');
    if (cut == std::string::npos) cut = name.find('_');
    if (cut == std::string::npos) cut = name.find('.');
    if (cut == std::string::npos || cut == 0) return name;
    return name.substr(0, cut);
}

// Tracks live PIDs of WindowServer and BigSurf daemons plus new crash/TDR files.
// Caller skips calls and resets PID baselines during display-off (#1041), login window, and shutdown.
class ProcessDeathDetector {
public:
    void reset_pids() { prev_pids.clear(); }

    void reset_all()
    {
        prev_pids.clear();
        seen_sys.clear();
        seen_user.clear();
        seen_tdr.clear();
        reports_seeded = false;
    }

    std::vector<TriggerSpec> step_pids(const std::map<std::string, int> &now_pids, bool active)
    {
        std::vector<TriggerSpec> out;
        if (!active) {
            reset_pids();
            return out;
        }
        for (const char *name : kWatchedDaemons) {
            auto now_it = now_pids.find(name);
            const int now_pid = now_it != now_pids.end() ? now_it->second : 0;
            auto prev_it = prev_pids.find(name);
            if (prev_it != prev_pids.end() && prev_it->second > 0) {
                if (now_pid <= 0 || now_pid != prev_it->second) {
                    TriggerSpec t;
                    t.signature = std::string("auto:process-death:") + name;
                    t.category = "crash";
                    t.readout = "crash-reports";
                    t.note = std::string(name) + " exited unexpectedly (pid " + std::to_string(prev_it->second) +
                             (now_pid > 0 ? " -> respawned " + std::to_string(now_pid) : " -> gone") + ")";
                    out.push_back(std::move(t));
                }
            }
            if (now_pid > 0) prev_pids[name] = now_pid;
            else prev_pids.erase(name);
        }
        return out;
    }

    std::vector<TriggerSpec> step_reports(const std::vector<ReportFile> &sys_reports,
                                          const std::vector<ReportFile> &user_reports,
                                          const std::vector<ReportFile> &tdr_files, bool active)
    {
        std::vector<TriggerSpec> out;
        if (!active) return out;
        if (!reports_seeded) {
            for (const auto &f : sys_reports)
                if (is_crash_report_name(f.name)) seen_sys.insert(f.name);
            for (const auto &f : user_reports)
                if (is_crash_report_name(f.name)) seen_user.insert(f.name);
            for (const auto &f : tdr_files)
                if (is_tdr_capture_name(f.name)) seen_tdr.insert(f.name);
            reports_seeded = true;
            return out;
        }
        for (const auto &f : sys_reports) {
            if (!is_crash_report_name(f.name) || seen_sys.count(f.name)) continue;
            seen_sys.insert(f.name);
            out.push_back({"auto:process-death:" + report_process_stem(f.name), "crash", "crash-reports",
                           "new system crash report: " + f.name, "", ""});
        }
        for (const auto &f : user_reports) {
            if (!is_crash_report_name(f.name) || seen_user.count(f.name)) continue;
            seen_user.insert(f.name);
            out.push_back({"auto:process-death:" + report_process_stem(f.name), "crash", "user-crash-reports",
                           "new user crash report: " + f.name, "", ""});
        }
        for (const auto &f : tdr_files) {
            if (!is_tdr_capture_name(f.name) || seen_tdr.count(f.name)) continue;
            seen_tdr.insert(f.name);
            out.push_back({"auto:process-death:tdr", "crash", "tdr-files", "new GPU TDR capture: " + f.name, "", ""});
        }
        return out;
    }

private:
    std::map<std::string, int> prev_pids;
    std::set<std::string> seen_sys, seen_user, seen_tdr;
    bool reports_seeded = false;
};

// ---- 5. auto:driver-error --------------------------------------------------------------------------------------

struct DriverFaultSample {
    bool has_wifi = false;
    bool wifi_transport_fault = false;
    uint64_t wifi_recovery_requests = 0;   // cumulative RecoveryRequests, or delta fed via wifi_recovery_delta
    uint64_t wifi_recovery_delta = 0;      // from Sampler::counters() when available

    bool has_bt = false;
    bool bt_transport_fault = false;

    bool has_audio = false;
    bool audio_fault_latched = false;

    bool has_watchdog = false;
    uint64_t watchdog_failures = 0;
};

// Extracts driver fault fields from flattened IORegistry property maps and kern.bigsurf_watchdog.status.
inline DriverFaultSample extract_driver_faults(const Props &wifi_props, const Props &bt_props,
                                               const Props &audio_props, const std::string &watchdog_status,
                                               uint64_t wifi_recovery_delta = 0)
{
    DriverFaultSample s;
    if (!wifi_props.empty() || wifi_recovery_delta > 0) {
        s.has_wifi = true;
        s.wifi_transport_fault = num(wifi_props, "TransportFault").value_or(0) != 0;
        if (auto rr = num(wifi_props, "RecoveryRequests")) s.wifi_recovery_requests = uint64_t(std::max(0.0, *rr));
        s.wifi_recovery_delta = wifi_recovery_delta;
    }
    if (!bt_props.empty()) {
        s.has_bt = true;
        s.bt_transport_fault = num(bt_props, "TransportFault").value_or(0) != 0;
    }
    if (!audio_props.empty()) {
        s.has_audio = true;
        auto check_latched = [&](const char *k) { return num(audio_props, k).value_or(0) != 0; };
        s.audio_fault_latched = check_latched("BigSurfAudioSpeaker.FaultLatched") ||
                                check_latched("BigSurfAudioCeiling.FaultLatched") ||
                                check_latched("BigSurfAudioPS0.FaultLatched") ||
                                check_latched("FaultLatched");
    }
    uint64_t wf = 0;
    if (!watchdog_status.empty() && kv_u64(watchdog_status, "failures", wf)) {
        s.has_watchdog = true;
        s.watchdog_failures = wf;
    }
    return s;
}

class DriverErrorDetector {
public:
    void reset()
    {
        have_wifi = have_bt = have_audio = have_wd = false;
        prev_wifi_fault = prev_bt_fault = prev_audio_fault = false;
        prev_wifi_recovery = prev_wd_failures = 0;
    }

    std::vector<TriggerSpec> step(const DriverFaultSample &s)
    {
        std::vector<TriggerSpec> out;
        if (s.has_wifi) {
            bool fault_edge = have_wifi && !prev_wifi_fault && s.wifi_transport_fault;
            bool rec_edge = (s.wifi_recovery_delta > 0) ||
                            (have_wifi && s.wifi_recovery_requests > prev_wifi_recovery);
            if (fault_edge || rec_edge) {
                out.push_back({"auto:driver-error:BigSurfWiFi", "network", "wifi",
                               fault_edge ? "BigSurfWiFi TransportFault asserted"
                                          : "BigSurfWiFi RecoveryRequests incremented",
                               "", ""});
            }
            have_wifi = true;
            prev_wifi_fault = s.wifi_transport_fault;
            if (s.wifi_recovery_requests > 0 || !s.wifi_recovery_delta) prev_wifi_recovery = s.wifi_recovery_requests;
        } else {
            have_wifi = false;
        }

        if (s.has_bt) {
            if (have_bt && !prev_bt_fault && s.bt_transport_fault) {
                out.push_back({"auto:driver-error:BigSurfBluetooth", "network", "bluetooth",
                               "BigSurfBluetooth TransportFault asserted (0 -> 1)", "", ""});
            }
            have_bt = true;
            prev_bt_fault = s.bt_transport_fault;
        } else {
            have_bt = false;
        }

        if (s.has_audio) {
            if (have_audio && !prev_audio_fault && s.audio_fault_latched) {
                out.push_back({"auto:driver-error:BigSurfAudio", "audio", "",
                               "BigSurfAudio FaultLatched transitioned 0 -> 1", "", ""});
            }
            have_audio = true;
            prev_audio_fault = s.audio_fault_latched;
        } else {
            have_audio = false;
        }

        if (s.has_watchdog) {
            if (have_wd && s.watchdog_failures > prev_wd_failures) {
                out.push_back({"auto:driver-error:BigSurfWatchdog", "crash", "watchdog",
                               "BigSurfWatchdog failures increased (" + std::to_string(prev_wd_failures) + " -> " +
                                   std::to_string(s.watchdog_failures) + ")",
                               "", ""});
            }
            have_wd = true;
            prev_wd_failures = s.watchdog_failures;
        } else {
            have_wd = false;
        }
        return out;
    }

private:
    bool have_wifi = false, have_bt = false, have_audio = false, have_wd = false;
    bool prev_wifi_fault = false, prev_bt_fault = false, prev_audio_fault = false;
    uint64_t prev_wifi_recovery = 0, prev_wd_failures = 0;
};

// ---- 6. auto:link-drop ------------------------------------------------------------------------------------------

struct LinkSample {
    bool display_on = false;

    bool has_wifi = false;
    bool wifi_associated = false;
    std::string wifi_fw_ps;

    bool has_mld = false;
    int mld_runtime_state = -1;

    bool has_bt = false;
    int bt_runtime_state = -1;
    std::string bt_fw_ps;
};

// Extracts link state from BigSurfWiFi, MldTransport, and BigSurfBluetooth properties.
// IOLinkStatus bits 0|1 (kIONetworkLinkValid | kIONetworkLinkActive == 3) indicate associated link.
inline LinkSample extract_link_sample(bool display_on, const Props &wifi_props, const Props &mld_props,
                                      const Props &bt_props)
{
    LinkSample s;
    s.display_on = display_on;
    if (auto link = num(wifi_props, "IOLinkStatus")) {
        s.has_wifi = true;
        s.wifi_associated = (int(*link) & 3) == 3;
        s.wifi_fw_ps = str(wifi_props, "FirmwarePowerSave");
    }
    if (auto rs = num(mld_props, "RuntimeState")) {
        s.has_mld = true;
        s.mld_runtime_state = int(*rs);
    }
    if (auto rs = num(bt_props, "RuntimeState")) {
        s.has_bt = true;
        s.bt_runtime_state = int(*rs);
        s.bt_fw_ps = str(bt_props, "FirmwarePowerState");
    }
    return s;
}

class LinkDropDetector {
public:
    void reset()
    {
        have_wifi = prev_wifi_assoc = false;
        have_mld = have_bt = false;
        prev_mld_state = prev_bt_state = -1;
    }

    std::vector<TriggerSpec> step(const LinkSample &s)
    {
        std::vector<TriggerSpec> out;
        if (!s.display_on) {
            reset();
            return out;
        }
        if (s.has_wifi) {
            const bool user_stopped = (s.wifi_fw_ps == "stopped" || s.wifi_fw_ps == "suspended");
            if (have_wifi && prev_wifi_assoc && !s.wifi_associated && !user_stopped) {
                out.push_back({"auto:link-drop:wifi", "network", "wifi",
                               "Wi-Fi link dropped (associated -> down, FirmwarePowerSave=" +
                                   (s.wifi_fw_ps.empty() ? "unknown" : s.wifi_fw_ps) + ")",
                               "", ""});
            }
            have_wifi = true;
            prev_wifi_assoc = s.wifi_associated;
        } else {
            have_wifi = false;
        }

        if (s.has_mld && s.mld_runtime_state >= 0) {
            if (have_mld && prev_mld_state == 2 && s.mld_runtime_state != 2) {
                out.push_back({"auto:link-drop:bluetooth", "network", "wifi-transport",
                               "MldTransport RuntimeState dropped out of 2 (2 -> " +
                                   std::to_string(s.mld_runtime_state) + ")",
                               "", ""});
            }
            have_mld = true;
            prev_mld_state = s.mld_runtime_state;
        } else {
            have_mld = false;
        }

        if (s.has_bt && s.bt_runtime_state >= 0) {
            // Clean user disable (Stopped/Stopping) or sleep (Suspending/Suspended) publishes reset/not-started/D3*.
            const bool clean_off =
                (s.bt_runtime_state == 0 || s.bt_runtime_state == 7 || s.bt_runtime_state == 3 ||
                 s.bt_runtime_state == 4) &&
                (s.bt_fw_ps == "reset" || s.bt_fw_ps == "not-started" || s.bt_fw_ps == "D3hot" ||
                 s.bt_fw_ps == "D3cold");
            if (have_bt && prev_bt_state == 2 && s.bt_runtime_state != 2 && !clean_off) {
                out.push_back({"auto:link-drop:bluetooth", "network", "bluetooth",
                               "BigSurfBluetooth RuntimeState dropped out of Online (2 -> " +
                                   std::to_string(s.bt_runtime_state) + ")",
                               "", ""});
            }
            have_bt = true;
            prev_bt_state = s.bt_runtime_state;
        } else {
            have_bt = false;
        }
        return out;
    }

private:
    bool have_wifi = false, prev_wifi_assoc = false;
    bool have_mld = false, have_bt = false;
    int prev_mld_state = -1, prev_bt_state = -1;
};

// ---- 7. auto:audio-underrun -------------------------------------------------------------------------------------

inline void extract_audio_counters(const Props &audio_props, bool &has_audio, uint64_t &resets, uint64_t &underruns)
{
    has_audio = !audio_props.empty();
    resets = 0;
    underruns = 0;
    if (!has_audio) return;
    if (auto u = num(audio_props, "BigSurfAudioSpeaker.Underruns")) underruns = uint64_t(std::max(0.0, *u));
    else if (auto u2 = num(audio_props, "Underruns")) underruns = uint64_t(std::max(0.0, *u2));

    if (auto r = num(audio_props, "BigSurfAudioSpeaker.Resets")) resets = uint64_t(std::max(0.0, *r));
    else if (auto r2 = num(audio_props, "BigSurfAudioCeiling.Resets")) resets = uint64_t(std::max(0.0, *r2));
    else if (auto r3 = num(audio_props, "Resets")) resets = uint64_t(std::max(0.0, *r3));
}

struct AudioUnderrunConfig {
    double window_s = 30.0;
    uint64_t min_underrun_burst = 3;
    uint64_t min_reset_burst = 2;
};

// Fires when BigSurfAudio accumulates an underrun (>=3) or reset (>=2) burst within window_s.
// Ignores single isolated underruns and counter resets from kext reload.
class AudioUnderrunDetector {
public:
    explicit AudioUnderrunDetector(AudioUnderrunConfig c = {}) : cfg(c) {}

    void reset()
    {
        have = false;
        prev_resets = prev_underruns = 0;
        events.clear();
    }

    std::optional<TriggerSpec> step(double up, bool has_audio, uint64_t resets, uint64_t underruns)
    {
        if (!has_audio) {
            reset();
            return std::nullopt;
        }
        if (!have) {
            have = true;
            prev_resets = resets;
            prev_underruns = underruns;
            return std::nullopt;
        }
        const uint64_t dr = resets >= prev_resets ? resets - prev_resets : 0;
        const uint64_t du = underruns >= prev_underruns ? underruns - prev_underruns : 0;
        prev_resets = resets;
        prev_underruns = underruns;
        if (dr || du) events.push_back({up, dr, du});
        while (!events.empty() && up - events.front().up > cfg.window_s) events.pop_front();

        uint64_t sum_r = 0, sum_u = 0;
        for (const auto &e : events) {
            sum_r += e.resets;
            sum_u += e.underruns;
        }
        if (sum_u >= cfg.min_underrun_burst || sum_r >= cfg.min_reset_burst ||
            sum_u + sum_r >= cfg.min_underrun_burst) {
            events.clear();
            TriggerSpec t;
            t.signature = "auto:audio-underrun";
            t.category = "audio";
            t.readout = "";
            t.note = "BigSurfAudio burst in " + std::to_string(int(cfg.window_s)) + " s: underruns=+" +
                     std::to_string(sum_u) + " resets=+" + std::to_string(sum_r);
            return t;
        }
        return std::nullopt;
    }

private:
    struct Ev {
        double up = 0;
        uint64_t resets = 0, underruns = 0;
    };
    AudioUnderrunConfig cfg;
    bool have = false;
    uint64_t prev_resets = 0, prev_underruns = 0;
    std::deque<Ev> events;
};

// ---- 8. auto:unclean-boot / auto:panic --------------------------------------------------------------------------

struct UncleanBootInput {
    std::string prev_boot;
    bool prev_clean = true;
    bool already_reported = false;
    double prev_start_t = 0;
    std::vector<ReportFile> panic_reports;
};

inline bool is_panic_report_name(const std::string &name)
{
    if (name.empty() || name[0] == '.') return false;
    const std::string low = ascii_lower(name);
    if (low.find(".diag") != std::string::npos || low.find("spin") != std::string::npos) return false;
    return ends_with(low, ".panic") || ends_with(low, ".panic.ips");
}

// Evaluates startup state for the previous boot. Selects auto:panic when a .panic report newer than prev_start_t
// exists, or auto:unclean-boot when !prev_boot.empty() && !prev_clean.
inline std::optional<TriggerSpec> evaluate_unclean_boot(const UncleanBootInput &in, std::string *panic_file = nullptr)
{
    if (panic_file) panic_file->clear();
    if (in.already_reported) return std::nullopt;

    ReportFile newest_panic;
    double best_mtime = -1;
    for (const auto &f : in.panic_reports) {
        if (!is_panic_report_name(f.name)) continue;
        if (in.prev_start_t > 0 && f.mtime < in.prev_start_t) continue;
        if (f.mtime >= best_mtime) {
            best_mtime = f.mtime;
            newest_panic = f;
        }
    }
    if (!newest_panic.name.empty()) {
        if (panic_file) *panic_file = newest_panic.name;
        TriggerSpec t;
        t.signature = "auto:panic";
        t.category = "crash";
        t.readout = "crash-reports";
        t.note = "previous boot " + (in.prev_boot.empty() ? std::string("unknown") : in.prev_boot) +
                 " panicked (" + newest_panic.name + ")";
        return t;
    }
    if (!in.prev_boot.empty() && !in.prev_clean) {
        TriggerSpec t;
        t.signature = "auto:unclean-boot";
        t.category = "crash";
        t.readout = "crash-reports";
        t.note = "previous boot " + in.prev_boot + " ended uncleanly without an exit record";
        return t;
    }
    return std::nullopt;
}

// Bundle of all periodic lit-only detectors managed by bigsurf-field's window thread.
struct PeriodicDetectors {
    FrameBudgetDetector frame_budget;
    FlipFailedDetector flip_failed;
    ProcessDeathDetector process_death;
    DriverErrorDetector driver_error;
    LinkDropDetector link_drop;
    AudioUnderrunDetector audio_underrun;

    void standby_skip()
    {
        frame_budget.reset();
        process_death.reset_pids();
        driver_error.reset();
        link_drop.reset();
        audio_underrun.reset();
    }

    void reset_session()
    {
        frame_budget.reset();
        process_death.reset_all();
        driver_error.reset();
        link_drop.reset();
        audio_underrun.reset();
    }
};

}  // namespace bsf
