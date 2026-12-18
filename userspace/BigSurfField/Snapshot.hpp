// Snapshot.hpp (Field F2a, #881): the two-phase snapshot executor. Phase A takes every phase-A row of the readout
// table in-process (the caller times it as snap_ms); phase B runs after the mark has been answered, at background
// QoS: child processes first (started together, so both samples begin at the mark), then the in-process readings,
// then the probes, then the delayed rows (the log slice at t+30 s). Every system access goes through Sources, so the
// host tests run this file against doubles; a row whose source is missing gets `unavailable:<reason>` and the others
// still run.
#pragma once

#include "Readouts.hpp"
#include "Redact.hpp"

#include <algorithm>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#ifndef ENOATTR
#define ENOATTR 93
#endif

namespace bsf {

struct Sources {
    virtual ~Sources() = default;
    virtual int sysctl(const std::string &name, std::string &out) = 0;          // raw bytes, or an errno
    // Every service of class `cls` (the registry root when root): properties wanted by `keys` as JSON.
    // ENOENT: no such service; ENOATTR: services but none of the keys.
    virtual int registry(const std::string &cls, const std::string &keys, bool root, std::string &json) = 0;
    virtual int file_tail(const std::string &path, size_t max, std::string &out) = 0;
    virtual int listing(const std::string &dir, const std::string &prefix, size_t max, std::string &out) = 0;
    virtual int mach(const std::string &what, std::string &out) = 0;
    virtual int pid_of(const std::string &name) = 0;                            // > 0, or -errno
    virtual std::string console_home() = 0;                                     // "" at the login window
    // A child with argv; its stdout goes to out_path unless argv names the file itself. 0 and a handle, or an errno.
    virtual int spawn(const std::vector<std::string> &argv, const std::string &out_path, bool to_stdout, long &h) = 0;
    // 0 when it exited 0 (or was reaped elsewhere), 1000 + status for another exit, ETIMEDOUT after a kill.
    virtual int wait(long h, int timeout_s) = 0;
    virtual int socket_request(const std::string &path, const std::string &request, std::string &out) = 0;
    virtual int touch(const std::string &path) = 0;
    virtual void sleep_until(double seconds_after_mark) = 0;
};

// The run directory: files are written by relative path (snap/x, post/x).
struct Sink {
    virtual ~Sink() = default;
    virtual int write(const std::string &rel, const std::string &data) = 0;
    virtual int read(const std::string &rel, std::string &data) = 0;
    virtual std::string path(const std::string &rel) = 0;
};

struct Context {
    std::string category;    // the mark's category ("" none)
    std::string log_start, log_end;
    std::vector<std::string> probes;   // filled: which probes ran, and when
    // Owner marks hold Phase B probes past the +2 s quiet window and refresh snap/flips.bin before attaching (#882).
    double post_mark_quiet_s = 0;
};

struct Result {
    std::string name, status, evidence, issue;
};

inline std::string why(int err)
{
    switch (err) {
    case ENOENT: return "unavailable:absent";
    case ENXIO: return "unavailable:not-ready";
    case ENODEV: return "unavailable:no-device";
    case EPERM:
    case EACCES: return "unavailable:denied";
    case ENOATTR: return "unavailable:no-key";
    case ESRCH: return "unavailable:no-process";
    case ETIMEDOUT: return "unavailable:timeout";
    case ECONNREFUSED: return "unavailable:not-running";
    case ECANCELED: return "unavailable:not-this-category";
    default:
        if (err >= 1000) return "unavailable:exit-" + std::to_string(err - 1000);
        return "unavailable:errno-" + std::to_string(err);
    }
}

// Registry key filter: "Key" exact, "Prefix*" prefix, "-Key" excluded; "" (or only exclusions) takes every key.
inline bool key_wanted(const std::string &keys, const std::string &key)
{
    bool any_include = false, hit = false;
    size_t at = 0;
    while (at <= keys.size()) {
        size_t e = keys.find(',', at);
        std::string k = keys.substr(at, e == std::string::npos ? std::string::npos : e - at);
        at = e == std::string::npos ? keys.size() + 1 : e + 1;
        if (k.empty()) continue;
        if (k[0] == '-') {
            if (key == k.substr(1)) return false;
            continue;
        }
        any_include = true;
        if (k.back() == '*' ? key.compare(0, k.size() - 1, k, 0, k.size() - 1) == 0 : key == k) hit = true;
    }
    return any_include ? hit : true;
}

inline std::vector<std::string> split_argv(const std::string &s)
{
    std::vector<std::string> out;
    size_t at = 0;
    while (true) {
        size_t e = s.find('|', at);
        out.push_back(s.substr(at, e == std::string::npos ? std::string::npos : e - at));
        if (e == std::string::npos) break;
        at = e + 1;
    }
    return out;
}

// Placeholders of a Command row; false (and err) when one cannot be resolved.
inline bool expand(Sources &src, const Context &ctx, const std::string &out, std::vector<std::string> &argv, int &err,
                   bool &names_out)
{
    names_out = false;
    for (auto &a : argv) {
        if (a == "{out}") { a = out; names_out = true; }
        else if (a == "{log_start}") a = ctx.log_start;
        else if (a == "{log_end}") a = ctx.log_end;
        else if (a.compare(0, 5, "{pid:") == 0 && a.back() == '}') {
            int pid = src.pid_of(a.substr(5, a.size() - 6));
            if (pid <= 0) { err = pid < 0 ? -pid : ESRCH; return false; }
            a = std::to_string(pid);
        }
    }
    return true;
}

inline std::string expand_home(Sources &src, const std::string &path)
{
    static const std::string tag = "~console";
    if (path.compare(0, tag.size(), tag) != 0) return path;
    std::string home = src.console_home();
    return home.empty() ? std::string() : home + path.substr(tag.size());
}

// Keep the lines of `text` that contain `needle` (lsof's output reduced to the plugin's mappings).
inline std::string grep_lines(const std::string &text, const std::string &needle)
{
    std::string out;
    size_t at = 0;
    while (at < text.size()) {
        size_t e = text.find('\n', at);
        std::string line = text.substr(at, e == std::string::npos ? std::string::npos : e - at);
        if (line.find(needle) != std::string::npos) out += line + "\n";
        if (e == std::string::npos) break;
        at = e + 1;
    }
    return out;
}

// One in-process row (phase A, or the in-process rows of phase B). Returns 0 or an errno; `data` is the file.
inline int read_row(const Readout &r, Sources &src, const Context &ctx, std::string &data)
{
    if (r.only[0] && !in_list(r.only, ctx.category)) return ECANCELED;
    int err = 0;
    switch (r.kind) {
    case Kind::SysctlText:
        if ((err = src.sysctl(r.source, data))) return err;
        data.resize(strnlen(data.data(), data.size()));
        return 0;
    case Kind::SysctlBin:
        return src.sysctl(r.source, data);
    case Kind::SysctlInt: {
        std::string raw;
        if ((err = src.sysctl(r.source, raw))) return err;
        int64_t v = 0;
        if (raw.size() == 4) { int32_t x; memcpy(&x, raw.data(), 4); v = x; }
        else if (raw.size() == 8) memcpy(&v, raw.data(), 8);
        else return EINVAL;
        data = std::to_string((long long)v) + "\n";
        return 0;
    }
    case Kind::SysctlSwap: {
        std::string raw;
        if ((err = src.sysctl(r.source, raw))) return err;
        if (raw.size() < 28) return EINVAL;
        uint64_t total, avail, used;
        memcpy(&total, raw.data(), 8); memcpy(&avail, raw.data() + 8, 8); memcpy(&used, raw.data() + 16, 8);
        data = "{\"total\":" + std::to_string(total) + ",\"avail\":" + std::to_string(avail) +
               ",\"used\":" + std::to_string(used) + "}\n";
        return 0;
    }
    case Kind::Registry:
    case Kind::RegistryRoot:
        return src.registry(r.source, r.keys, r.kind == Kind::RegistryRoot, data);
    case Kind::FileTail:
        if ((err = src.file_tail(r.source, r.max, data))) return err;
        if (r.kind == Kind::FileTail && std::string(r.out).find(".log") != std::string::npos) data = scrub_lines(data);
        return 0;
    case Kind::Listing: {
        std::string dir = expand_home(src, r.source);
        if (dir.empty()) return ESRCH;
        return src.listing(dir, r.keys, r.max, data);
    }
    case Kind::Mach:
        return src.mach(r.source, data);
    case Kind::Socket: {
        auto parts = split_argv(r.source);
        if (parts.size() != 2) return EINVAL;
        return src.socket_request(parts[0], parts[1], data);
    }
    case Kind::Touch:
        if ((err = src.touch(r.source))) return err;
        data = "touched " + std::string(r.source) + "\n";
        return 0;
    case Kind::Command:
        return EINVAL;
    }
    return EINVAL;
}

inline std::string dir_of(Phase p) { return p == Phase::A ? "snap/" : "post/"; }

inline Result row_result(const Readout &r, int err)
{
    return {r.name, err ? why(err) : "ok", err ? "-" : dir_of(r.phase) + r.out, r.issue};
}

// Phase A: every phase-A row, in table order.
inline std::vector<Result> run_phase_a(Sources &src, Sink &sink, Context &ctx)
{
    std::vector<Result> out;
    for (const auto &r : kReadouts) {
        if (r.phase != Phase::A) continue;
        std::string data;
        int err = read_row(r, src, ctx, data);
        if (!err) err = sink.write(dir_of(r.phase) + r.out, data);
        out.push_back(row_result(r, err));
    }
    return out;
}

namespace detail {
struct Started {
    const Readout *row;
    long handle;
    int err;
    bool to_stdout;
};

inline Started start(const Readout &r, Sources &src, Sink &sink, const Context &ctx)
{
    if (r.only[0] && !in_list(r.only, ctx.category)) return {&r, 0, ECANCELED, false};
    auto argv = split_argv(r.source);
    int err = 0;
    bool names_out = false;
    const std::string rel = dir_of(r.phase) + r.out;
    if (!expand(src, ctx, sink.path(rel), argv, err, names_out)) return {&r, 0, err, false};
    long h = 0;
    err = src.spawn(argv, sink.path(rel), !names_out, h);
    return {&r, h, err, !names_out};
}

inline int finish(Started &s, Sources &src, Sink &sink)
{
    if (s.err) return s.err;
    int err = src.wait(s.handle, int(s.row->max ? s.row->max : 30));
    const std::string rel = dir_of(s.row->phase) + s.row->out;
    std::string data;
    int rerr = sink.read(rel, data);
    // a tool that wrote its output and then exited nonzero (lsof warns about what it could not open) still counts
    if (err && (err < 1000 || rerr || data.empty())) return err;
    if (rerr) return rerr;
    if (data.empty()) return ENODATA;
    // reductions applied at capture: lsof kept to the plugin's mappings, log lines through the secrets scrub
    if (s.row->keys[0]) return sink.write(rel, grep_lines(data, s.row->keys));
    if (s.to_stdout) return sink.write(rel, scrub_lines(data));
    return 0;
}
}  // namespace detail

// Phase B. The caller runs it at background QoS once the mark has been answered.
inline std::vector<Result> run_phase_b(Sources &src, Sink &sink, Context &ctx)
{
    if (ctx.post_mark_quiet_s > 0) {
        src.sleep_until(ctx.post_mark_quiet_s);
        // Atomically refresh snap/flips.bin once the +2 s quiet window has elapsed and before ws-sample / lsof
        // attach, so snap/flips.bin covers [mark - ~66 s, mark + 2.2 s] without probe interference (#882).
        for (const auto &r : kReadouts) {
            if (strcmp(r.name, "flips") == 0) {
                std::string data;
                if (!read_row(r, src, ctx, data) && data.size() >= 32 && memcmp(data.data(), "BSXF", 4) == 0)
                    sink.write(dir_of(r.phase) + r.out, data);
                break;
            }
        }
    }
    const int base_s = ctx.post_mark_quiet_s > 0 ? int(ctx.post_mark_quiet_s + 0.5) : 0;
    std::vector<Result> out;
    std::vector<detail::Started> started;
    std::vector<const Readout *> later;
    for (const auto &r : kReadouts)
        if (r.phase == Phase::B && r.kind == Kind::Command && !r.delay_s) {
            started.push_back(detail::start(r, src, sink, ctx));
        }
    for (const auto &r : kReadouts) {
        if (r.phase != Phase::B || r.kind == Kind::Command || r.kind == Kind::Touch) continue;
        if (r.delay_s) { later.push_back(&r); continue; }
        std::string data;
        int err = read_row(r, src, ctx, data);
        if (!err) err = sink.write(dir_of(r.phase) + r.out, data);
        out.push_back(row_result(r, err));
    }
    for (auto &s : started) {
        int err = detail::finish(s, src, sink);
        // a sample that ran was a probe on its process for that second
        if (!err && !strcmp(s.row->name, "ws-sample"))
            ctx.probes.push_back("sample:WindowServer@+" + std::to_string(base_s) + "s");
        if (!err && !strcmp(s.row->name, "front-sample"))
            ctx.probes.push_back("sample:front@+" + std::to_string(base_s) + "s");
        out.push_back(row_result(*s.row, err));
    }
    // probes change what later numbers mean, so they run after the samples ended
    for (const auto &r : kReadouts) {
        if (r.phase != Phase::B || r.kind != Kind::Touch) continue;
        std::string data;
        int err = read_row(r, src, ctx, data);
        if (!err) err = sink.write(dir_of(r.phase) + r.out, data);
        if (!err) ctx.probes.push_back(std::string(r.name) + "@+" + std::to_string(base_s + 1) + "s");
        out.push_back(row_result(r, err));
    }
    for (const auto &r : kReadouts)
        if (r.phase == Phase::B && r.kind == Kind::Command && r.delay_s) later.push_back(&r);
    std::stable_sort(later.begin(), later.end(), [](const Readout *a, const Readout *b) { return a->delay_s < b->delay_s; });
    for (const Readout *r : later) {
        src.sleep_until(r->delay_s);
        if (r->kind == Kind::Command) {
            auto s = detail::start(*r, src, sink, ctx);
            out.push_back(row_result(*r, detail::finish(s, src, sink)));
        } else {
            std::string data;
            int err = read_row(*r, src, ctx, data);
            if (!err) err = sink.write(dir_of(r->phase) + r->out, data);
            out.push_back(row_result(*r, err));
        }
    }
    // table order, so a handoff reads the same every run
    std::vector<Result> ordered;
    for (const auto &r : kReadouts)
        for (const auto &x : out)
            if (r.phase == Phase::B && x.name == r.name) ordered.push_back(x);
    return ordered;
}

}  // namespace bsf
