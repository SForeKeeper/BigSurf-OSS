// bigsurf-field (Field F2a, #881): the field recorder. A root LaunchDaemon (org.bigsurf.field) that replaces
// org.bigsurf.stall: its main thread is the stall recorder's 50 ms loop (tools/stall-recorder/bigsurf-stall.c, built
// with main renamed, so stall_core.h and the BSSTALL v1 lines in /var/log/bigsurf-stall/stall.log are unchanged); a
// socket thread answers marks; a background-QoS thread runs phase B, the per-boot record and retention. Nothing here
// runs on the frame path and no kext changes: every readout reads what the kexts already publish.
//
//   bigsurf-field run [--runs DIR] [--field DIR] [--socket PATH] [--clone DIR] [--stall-dir DIR]   the daemon
//   bigsurf-field mark "text" [--category C] [--via V] [--socket PATH]   one mark (the owner's words)
//   bigsurf-field note RUN "text" [--category C] [--socket PATH]       the note and category added later
//   bigsurf-field readouts [--json]                                     the readout table (Readouts.hpp)
//   bigsurf-field snapshot [--runs DIR] [--category C] [--via V] [--no-delay] ["text"]
//                                                   one mark in this process, both phases, no daemon (a dry run)
//   bigsurf-field dump [--last 10m|24h] [--socket PATH]   the rolling window (F1, #872) into field/dumps/<stamp>/
//   bigsurf-field telemetry on|off [--socket PATH]  the long-running recorder (F6, #877), kept in field/settings.json
//   bigsurf-field run --dry DIR [--rusage-every S]  the daemon with every path under DIR (and a relative socket
//                                                   when DIR's socket path would be too long): a host trial
//
// F1 (#872): while the display is on, a window thread at background QoS samples at 1 Hz (GPU power, the kext's
// per-CPU sample, host ticks, VM pressure) and every 5 s (driver counter deltas) into rings of 10 minutes, keeps a
// minute tier for 24 h, and writes the last minute to field/window/ every 60 s; while the display is off it polls only
// display and AC edges every 5 s so dark standby performs no GPU BAR0 MMIO or empty window flushes (#1041). The
// previous boot's minutes move to field/window/prev/ at start, and a mark copies the rings into the run's pre/. F6 (#877):
// the same thread appends one telemetry line per 30 s
// (display on) or 300 s (display off) and event lines to field/telemetry/<day>.jsonl, gzips earlier days and evicts
// the oldest past the budget. The daemon measures its own CPU time (proc_pid_rusage) and logs it hourly to
// field/rusage.log. On SIGTERM it writes boots/<boot8>.exit and an exit line: a boot without one ended uncleanly.
//
// Socket /var/run/bigsurf-field.sock: one request line per connection, fields separated by tabs:
//   mark <via> <category> <note>   ->  ok run=<name> snap_ms=<n> dir=<path> | ok run=<name> coalesced=1
//   note <run> <category> <note>   ->  ok
//   annotate <run> <category> <note>  ->  ok | error: <why>   (the Ace app; an owner mark of this boot, 10 minutes)
//   status                        ->  ok pid=<n> boot=<boot8> runs=<n> recorder=<c> telemetry=on|off window=<lines>
//   dump <10m|24h>                ->  ok dir=<path>
//   set telemetry <on|off>        ->  ok telemetry=<on|off>   (root only; Ace's switch, field.telemetry)
//   app <class>                   ->  ok app=<class>          (touch agent; 8 classes only, no bundle IDs)
// Root and the console user may connect.
#include "Bundle.hpp"
#include "Control.hpp"
#include "Detectors.hpp"
#include "Limiter.hpp"
#include "Run.hpp"
#include "Spool.hpp"
#include "System.hpp"

#include <zlib.h>

#include <pthread.h>
#include <sys/qos.h>

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>

extern "C" {
int bigsurf_stall_main(int argc, char **argv);
typedef void (*bigsurf_stall_event_fn)(const sc_event *ev, double gap_ms, int power, uid_t console);
extern bigsurf_stall_event_fn bigsurf_stall_event_hook;
}

#ifndef BSF_COMMIT
#define BSF_COMMIT "unknown"
#endif

using namespace bsf;

namespace {

struct Options {
    std::string runs = "/Users/Shared/bigsurf/runs";
    std::string field = "/Users/Shared/bigsurf/field";
    std::string socket = "/var/run/bigsurf-field.sock";
    std::string clone;
    std::string stall_dir = "/var/log/bigsurf-stall";
    bool no_delay = false;
    double rusage_every = 3600;
};

std::atomic<bool> g_stopping{false};

std::string sysctl_text(const char *name)
{
    char b[4096] = "";
    size_t n = sizeof b - 1;
    if (sysctlbyname(name, b, &n, nullptr, 0)) return "";
    b[std::min(n, sizeof b - 1)] = 0;
    return b;
}

std::string boot8()
{
    std::string u = sysctl_text("kern.bootsessionuuid"), out;
    for (char c : u)
        if (c != '-' && out.size() < 8) out += char(toupper((unsigned char)c));
    return out.empty() ? "UNKNOWN0" : out;
}

void owner_of(const std::string &path, uid_t &u, gid_t &g)
{
    struct stat st;
    u = 0;
    g = 0;
    if (!stat(path.c_str(), &st) && st.st_uid) { u = st.st_uid; g = st.st_gid; return; }
    if (uid_t c = console_uid()) {
        struct passwd *pw = getpwuid(c);
        u = c;
        g = pw ? pw->pw_gid : 20;
    }
}

int mkdirs(const std::string &path, uid_t u, gid_t g)
{
    std::string at;
    size_t i = 0;
    while (i <= path.size()) {
        size_t e = path.find('/', i + 1);
        at = path.substr(0, e);
        if (!at.empty() && mkdir(at.c_str(), 0755) == 0 && u && getuid() == 0) chown(at.c_str(), u, g);
        if (e == std::string::npos) break;
        i = e;
    }
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode) ? 0 : errno ? errno : ENOTDIR;
}

std::string local_time(double t)
{
    time_t s = time_t(t);
    struct tm tm;
    localtime_r(&s, &tm);
    char b[32];
    strftime(b, sizeof b, "%Y-%m-%d %H:%M:%S", &tm);
    return b;
}

double wall_now()
{
    struct timeval tv;
    gettimeofday(&tv, nullptr);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

std::string read_small_all(const std::string &path)
{
    std::string out;
    SystemSources(0).file_tail(path, size_t(1) << 30, out);
    return out;
}

std::string read_small(const std::string &path)
{
    std::string out;
    SystemSources(0).file_tail(path, 1 << 20, out);
    return out;
}

uint64_t tree_bytes(const std::string &path)
{
    struct stat st;
    if (lstat(path.c_str(), &st)) return 0;
    if (!S_ISDIR(st.st_mode)) return uint64_t(st.st_size);
    uint64_t sum = 0;
    if (DIR *d = opendir(path.c_str())) {
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (n != "." && n != "..") sum += tree_bytes(path + "/" + n);
        }
        closedir(d);
    }
    return sum;
}

void remove_tree(const std::string &path, const std::vector<std::string> &keep)
{
    struct stat st;
    if (lstat(path.c_str(), &st)) return;
    if (!S_ISDIR(st.st_mode)) { unlink(path.c_str()); return; }
    if (DIR *d = opendir(path.c_str())) {
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (n == "." || n == ".." || std::find(keep.begin(), keep.end(), n) != keep.end()) continue;
            remove_tree(path + "/" + n, {});
        }
        closedir(d);
    }
    if (keep.empty()) rmdir(path.c_str());
}

double json_number(const std::string &text, const std::string &key)
{
    size_t at = text.find("\"" + key + "\"");
    if (at == std::string::npos) return -1;
    at = text.find(':', at);
    return at == std::string::npos ? -1 : strtod(text.c_str() + at + 1, nullptr);
}

// F1: the rings at a mark, written to the run's pre/ by phase B
struct WindowCopy {
    std::string seconds, counters, minutes;
};

struct Job {
    Incident inc;
    std::vector<Result> a;
    Context ctx;
    std::string dir;
    uint64_t tick;
    bool queue = true;   // F5 (#876): a finished run goes to the filing outbox; a dry run (snapshot) does not
    WindowCopy pre;
    std::string prev_window_dir;
    std::string prev_boot_id;
};

std::vector<WindowFile> list_dir(const std::string &dir)
{
    std::vector<WindowFile> out;
    if (DIR *d = opendir(dir.c_str())) {
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            struct stat st;
            if (n == "." || n == ".." || lstat((dir + "/" + n).c_str(), &st) || !S_ISREG(st.st_mode)) continue;
            out.push_back({n, double(st.st_mtime)});
        }
        closedir(d);
    }
    return out;
}

int append_file(const std::string &path, const std::string &data)
{
    int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0644);
    if (fd < 0) return errno;
    ssize_t w = write(fd, data.data(), data.size());
    close(fd);
    return w == ssize_t(data.size()) ? 0 : EIO;
}

int write_file(const std::string &path, const std::string &data)
{
    const std::string tmp = path + ".tmp";
    int fd = open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return errno;
    ssize_t w = write(fd, data.data(), data.size());
    close(fd);
    if (w != ssize_t(data.size())) { unlink(tmp.c_str()); return EIO; }
    return rename(tmp.c_str(), path.c_str()) ? errno : 0;
}

// day.jsonl -> day.jsonl.gz (written aside, then renamed; the plain file goes last)
int gzip_file(const std::string &path)
{
    std::string data = read_small_all(path);
    const std::string gz = path + ".gz", tmp = gz + ".tmp";
    gzFile f = gzopen(tmp.c_str(), "wb6");
    if (!f) return EIO;
    int ok = data.empty() || gzwrite(f, data.data(), unsigned(data.size())) == int(data.size());
    if (gzclose(f) != Z_OK) ok = 0;
    if (!ok || rename(tmp.c_str(), gz.c_str())) { unlink(tmp.c_str()); return EIO; }
    unlink(path.c_str());
    return 0;
}

std::string local_day(double t)
{
    time_t s = time_t(t);
    struct tm tm;
    localtime_r(&s, &tm);
    char b[16];
    strftime(b, sizeof b, "%Y-%m-%d", &tm);
    return b;
}

double process_cpu_ns()
{
    rusage_info_v2 ri;
    if (proc_pid_rusage(getpid(), RUSAGE_INFO_V2, reinterpret_cast<rusage_info_t *>(&ri))) return 0;
    static mach_timebase_info_data_t tb;
    if (!tb.denom) mach_timebase_info(&tb);
    return double(ri.ri_user_time + ri.ri_system_time) * tb.numer / tb.denom;   // mach ticks on arm64, ns on x86_64
}

double thread_cpu_ns()
{
    thread_basic_info_data_t info;
    mach_msg_type_number_t cnt = THREAD_BASIC_INFO_COUNT;
    mach_port_t th = mach_thread_self();
    kern_return_t kr = thread_info(th, THREAD_BASIC_INFO, reinterpret_cast<thread_info_t>(&info), &cnt);
    mach_port_deallocate(mach_task_self(), th);
    if (kr != KERN_SUCCESS) return 0;
    return (double(info.user_time.seconds) + info.system_time.seconds) * 1e9 +
           (double(info.user_time.microseconds) + info.system_time.microseconds) * 1e3;
}

class Recorder final : public ControlHandler {
public:
    explicit Recorder(Options o) : opt(std::move(o)), wdir(opt.field + "/window"), tdir(opt.field + "/telemetry")
    {
        mach_timebase_info(&tb);
    }

    void prepare_dirs()
    {
        uid_t u;
        gid_t g;
        owner_of(opt.field, u, g);
        mkdirs(wdir, u, g);
        mkdirs(tdir, u, g);
        mkdirs(opt.field + "/boots", u, g);
    }

    std::string mark(const std::string &via, const std::string &category, const std::string &note) override
    {
        return mark(via, category, note, false);
    }

    // A mark: phase A now (snap_ms), phase B queued (or inline for the dry run). Returns the reply line.
    std::string mark(const std::string &via, const std::string &category, const std::string &note, bool inline_b)
    {
        const uint64_t tick = mach_absolute_time();
        const double t = wall_now();
        if (!valid_category(category)) return "error: category must be one of lag input display network battery audio crash other";
        std::lock_guard<std::mutex> hold(marking);
        const double up = ticks_to_s(tick);
        Decision d = limiter.owner_mark(up);
        if (d.verdict == Verdict::Coalesce) {
            std::lock_guard<std::mutex> l(state);
            auto it = incidents.find(d.run);
            if (it != incidents.end()) it->second.occurrences++;
            return "ok run=" + d.run + " coalesced=1";
        }
        Incident inc;
        inc.signature = owner_signature(category);
        inc.run = run_name(time_t(t), inc.signature);
        inc.t = t;
        inc.tick = tick;
        inc.uptime_s = up;
        inc.numer = tb.numer;
        inc.denom = tb.denom;
        inc.boot = boot8();
        inc.via = via.empty() ? "cli" : via;
        inc.category = category;
        inc.note = note;
        inc.recorder = BSF_COMMIT;
        uid_t u;
        gid_t g;
        owner_of(opt.runs, u, g);
        if (mkdirs(opt.runs, u, g)) return "error: cannot create " + opt.runs + ": " + strerror(errno);
        const std::string dir = opt.runs + "/" + inc.run;
        for (const char *sub : {"", "/snap", "/post"}) {
            std::string p = dir + sub;
            if (mkdir(p.c_str(), 0755) && errno != EEXIST) return "error: cannot create " + p + ": " + strerror(errno);
            if (u && getuid() == 0) chown(p.c_str(), u, g);
        }
        SystemSources src(tick);
        DirSink sink(dir, getuid() == 0 ? u : 0, g);
        Context ctx;
        ctx.category = category;
        ctx.log_start = local_time(t - 600);
        ctx.log_end = local_time(t + 30);
        ctx.post_mark_quiet_s = 2.2;
        std::vector<Result> a = run_phase_a(src, sink, ctx);
        inc.snap_ms = long(ticks_to_s(mach_absolute_time() - tick) * 1000 + 0.5);
        sink.write("incident.json", incident_json(inc));
        sink.write("FINAL-handoff.json", handoff_json(inc, a, {}, false, ""));
        limiter.ran_owner(up, inc.run);
        {
            std::lock_guard<std::mutex> l(state);
            incidents[inc.run] = inc;
            runs_taken++;
        }
        const std::string reply = "ok run=" + inc.run + " snap_ms=" + std::to_string(inc.snap_ms) + " dir=" + dir;
        Job job{inc, a, ctx, dir, tick, !inline_b, window_copy(), "", ""};
        if (inline_b) phase_b(job);
        else {
            std::lock_guard<std::mutex> l(state);
            jobs.push_back(job);
            wake.notify_one();
        }
        return reply;
    }

    // F3 (#874): evaluates an automatic trigger through Limiter and launches a background incident capture.
    void trigger_automatic(const TriggerSpec &spec, double up, double t, uint64_t tick, bool session, bool disp_on,
                           bool is_boot = false, const std::string &prev_boot = "")
    {
        if (g_stopping) return;
        std::lock_guard<std::mutex> hold(marking);
        Decision d = is_boot ? limiter.boot_automatic(spec.signature, up)
                             : limiter.automatic(spec.signature, up, session, disp_on);
        if (d.verdict != Verdict::Run) {
            if (d.reason.compare(0, 9, "signature") == 0) {
                std::lock_guard<std::mutex> l(state);
                for (auto &kv : incidents) {
                    if (kv.second.signature == spec.signature) kv.second.occurrences++;
                }
            }
            return;
        }
        Incident inc;
        inc.signature = spec.signature;
        inc.run = run_name(time_t(t), inc.signature);
        inc.t = t;
        inc.tick = tick;
        inc.uptime_s = up;
        inc.numer = tb.numer;
        inc.denom = tb.denom;
        inc.boot = boot8();
        inc.trigger = "automatic";
        inc.via = is_boot ? "boot" : "detector";
        inc.category = spec.category;
        inc.readout = spec.readout;
        inc.note = spec.note;
        inc.recorder = BSF_COMMIT;
        uid_t u;
        gid_t g;
        owner_of(opt.runs, u, g);
        if (mkdirs(opt.runs, u, g)) return;
        const std::string dir = opt.runs + "/" + inc.run;
        for (const char *sub : {"", "/snap", "/post"}) {
            std::string p = dir + sub;
            if (mkdir(p.c_str(), 0755) && errno != EEXIST) return;
            if (u && getuid() == 0) chown(p.c_str(), u, g);
        }
        SystemSources src(tick);
        DirSink sink(dir, getuid() == 0 ? u : 0, g);
        Context ctx;
        ctx.category = spec.category;
        ctx.log_start = local_time(t - 600);
        ctx.log_end = local_time(t + 30);
        std::vector<Result> a = run_phase_a(src, sink, ctx);
        if (!spec.extra_file.empty() && !spec.extra_data.empty()) sink.write(spec.extra_file, spec.extra_data);
        inc.snap_ms = long(ticks_to_s(mach_absolute_time() - tick) * 1000 + 0.5);
        sink.write("incident.json", incident_json(inc));
        sink.write("FINAL-handoff.json", handoff_json(inc, a, {}, false, ""));
        limiter.ran_automatic(inc.signature, up);
        {
            std::lock_guard<std::mutex> l(state);
            incidents[inc.run] = inc;
            runs_taken++;
        }
        Job job{inc, a, ctx, dir, tick, true, is_boot ? WindowCopy{} : window_copy(),
                is_boot ? (wdir + "/prev") : std::string(), prev_boot};
        std::lock_guard<std::mutex> l(state);
        jobs.push_back(std::move(job));
        wake.notify_one();
    }

    // Callback from bigsurf-stall's 50 ms loop when a gap or trigger fires (#874).
    void on_stall_event(const sc_event *ev, double gap_ms, int power, uid_t console)
    {
        if (!ev || g_stopping) return;
        auto spec = evaluate_stall_trigger(*ev, gap_ms, power);
        if (!spec) return;
        const uint64_t tick = mach_absolute_time();
        const double up = ticks_to_s(tick), t = wall_now();
        const bool session = (console != uid_t(-1) ? console : console_uid()) != 0;
        const bool disp_on = power < 0 ? true : power >= 3;
        trigger_automatic(*spec, up, t, tick, session, disp_on);
    }

    // F2b: the owner's category and note from the Ace app, accepted only inside the note window of an owner mark.
    std::string annotate(const std::string &run, const std::string &category, const std::string &note) override
    {
        if (!valid_category(category)) return "error: unknown category";
        {
            std::lock_guard<std::mutex> l(state);
            auto it = incidents.find(run);
            if (const char *why = annotate_refusal(it == incidents.end() ? nullptr : &it->second,
                                                   ticks_to_s(mach_absolute_time())))
                return std::string("error: ") + why;
        }
        return add_note(run, category, note);
    }

    std::string add_note(const std::string &run, const std::string &category, const std::string &note) override
    {
        if (!valid_category(category)) return "error: unknown category";
        if (run.find('/') != std::string::npos || run.compare(0, 6, "field-")) return "error: not a field run";
        const std::string dir = opt.runs + "/" + run;
        struct stat st;
        if (stat(dir.c_str(), &st)) return "error: no run " + run;
        uid_t u;
        gid_t g;
        owner_of(opt.runs, u, g);
        DirSink sink(dir, getuid() == 0 ? u : 0, g);
        std::lock_guard<std::mutex> l(state);
        auto it = incidents.find(run);
        if (it != incidents.end()) {
            if (!category.empty()) { it->second.category = category; it->second.signature = owner_signature(category); }
            if (!note.empty()) it->second.note = note;
            sink.write("incident.json", incident_json(it->second));
        }
        // also kept beside it, so a note survives a recorder restart (tools/field.py reads note.json over incident.json)
        sink.write("note.json", JObj().str("category", category).str("note", note).num("t", wall_now()).done() + "\n");
        return "ok";
    }

    // Updates the foreground app class from the touch agent (#909) and emits an `app` event on change.
    // Bundle identifiers are never sent over the socket and never enter telemetry logs.
    std::string set_app(const std::string &cls) override
    {
        if (!valid_app_class(cls))
            return "error: app class must be one of browser dev media office terminal game system other";
        const double t = wall_now(), up = ticks_to_s(mach_absolute_time());
        std::optional<std::string> ev;
        {
            std::lock_guard<std::mutex> l(app_mu);
            if (cls == current_app) return "ok app=" + cls;
            ev = ts.observe_app(t, up, cls);
            current_app = cls;
        }
        if (ev && telemetry) telemetry_line(t, *ev);
        return "ok app=" + cls;
    }

    std::string status() override
    {
        size_t window;
        {
            std::lock_guard<std::mutex> w(win);
            window = ring_s.size();
        }
        std::string app;
        {
            std::lock_guard<std::mutex> a(app_mu);
            app = current_app;
        }
        std::lock_guard<std::mutex> l(state);
        return "ok pid=" + std::to_string(getpid()) + " boot=" + boot8() + " runs=" + std::to_string(runs_taken) +
               " recorder=" + BSF_COMMIT + " telemetry=" + (telemetry ? "on" : "off") + " window=" + std::to_string(window) +
               " app=" + (app.empty() ? "absent" : app);
    }

    WindowCopy window_copy(bool minutes = true)
    {
        std::lock_guard<std::mutex> l(win);
        return {ring_s.text(), ring_c.text(), minutes ? ring_m.text() : ""};
    }

    // #872 acceptance: `bigsurf-field dump --last 10m` (24h adds the minute tier)
    std::string dump(const std::string &last) override
    {
        if (last != "10m" && last != "24h") return "error: --last is 10m or 24h";
        uid_t u;
        gid_t g;
        owner_of(opt.field, u, g);
        const std::string dir = opt.field + "/dumps/dump-" + utc_stamp(time(nullptr), "%Y%m%d-%H%M%S");
        if (mkdirs(dir, u, g)) return "error: cannot create " + dir;
        WindowCopy w = window_copy(last == "24h");
        DirSink sink(dir, getuid() == 0 ? u : 0, g);
        sink.write("window-1hz.jsonl", w.seconds);
        sink.write("window-5s.jsonl", w.counters);
        if (last == "24h") sink.write("window-24h.jsonl", w.minutes);
        return "ok dir=" + dir;
    }

    // field.telemetry: on by default (the owner's decision); field/settings.json keeps a switch made over the socket
    std::string set_telemetry(const std::string &v) override
    {
        if (v != "on" && v != "off") return "error: telemetry is on or off";
        telemetry = v == "on";
        uid_t u;
        gid_t g;
        owner_of(opt.field, u, g);
        if (mkdirs(opt.field, u, g)) return "error: cannot create " + opt.field;
        write_file(opt.field + "/settings.json", JObj().boolean("telemetry", telemetry).done() + "\n");
        return std::string("ok telemetry=") + (telemetry ? "on" : "off");
    }

    void load_settings()
    {
        std::string st = read_small(opt.field + "/settings.json");
        size_t at = st.find("\"telemetry\"");
        if (at != std::string::npos && (at = st.find(':', at)) != std::string::npos) {
            at = st.find_first_not_of(" \t", at + 1);
            telemetry = !(at != std::string::npos && st.compare(at, 5, "false") == 0);
        }
        if (!opt.clone.empty()) {
            std::string cfg = read_small(opt.clone + "/config/field.json");
            double v;
            if ((v = json_number(cfg, "budget_mb")) > 0) budget = uint64_t(v) << 20;
            if ((v = json_number(cfg, "period_on_s")) > 0) period_on = v;
            if ((v = json_number(cfg, "period_off_s")) > 0) period_off = v;
        }
    }

    void phase_b(Job &job)
    {
        if (!job.prev_window_dir.empty()) {   // F3 (#874): preserve previous boot's window segments for unclean/panic runs
            uid_t u;
            gid_t g;
            owner_of(opt.runs, u, g);
            const std::string dst_prev = job.dir + "/prev";
            if (!mkdir(dst_prev.c_str(), 0755) && u && getuid() == 0) chown(dst_prev.c_str(), u, g);
            const std::string pre_dir = job.dir + "/pre";
            if (!mkdir(pre_dir.c_str(), 0755) && u && getuid() == 0) chown(pre_dir.c_str(), u, g);
            DirSink ps(job.dir, getuid() == 0 ? u : 0, g);
            auto seg_files = list_dir(job.prev_window_dir);
            std::sort(seg_files.begin(), seg_files.end(), [](const WindowFile &x, const WindowFile &y) {
                return x.mtime < y.mtime;
            });
            std::string pre_1hz, pre_5s;
            for (const auto &f : seg_files) {
                std::string data = read_small_all(job.prev_window_dir + "/" + f.name);
                if (data.empty()) continue;
                ps.write("prev/" + f.name, data);
                for (const auto &ln : lines(data)) {
                    if (ln.find("\"k\":\"s\"") != std::string::npos) pre_1hz += ln + "\n";
                    else if (ln.find("\"k\":\"c\"") != std::string::npos) pre_5s += ln + "\n";
                }
            }
            if (!job.prev_boot_id.empty()) {
                std::string min_data = read_small_all(wdir + "/" + job.prev_boot_id + ".min");
                if (!min_data.empty()) {
                    ps.write("prev/" + job.prev_boot_id + ".min", min_data);
                    ps.write("pre/window-24h.jsonl", min_data);
                }
            }
            if (!pre_1hz.empty()) ps.write("pre/window-1hz.jsonl", pre_1hz);
            if (!pre_5s.empty()) ps.write("pre/window-5s.jsonl", pre_5s);
        }
        if (!job.pre.seconds.empty()) {   // F1: the window before the mark
            uid_t u;
            gid_t g;
            owner_of(opt.runs, u, g);
            const std::string pre = job.dir + "/pre";
            if (!mkdir(pre.c_str(), 0755) && u && getuid() == 0) chown(pre.c_str(), u, g);
            DirSink ps(job.dir, getuid() == 0 ? u : 0, g);
            ps.write("pre/window-1hz.jsonl", job.pre.seconds);
            ps.write("pre/window-5s.jsonl", job.pre.counters);
            ps.write("pre/window-24h.jsonl", job.pre.minutes);
            job.pre = {};
        }
        SystemSources src(job.tick);
        struct NoDelay final : public Sources {
            Sources &s;
            explicit NoDelay(Sources &x) : s(x) {}
            int sysctl(const std::string &n, std::string &o) override { return s.sysctl(n, o); }
            int registry(const std::string &c, const std::string &k, bool r, std::string &j) override { return s.registry(c, k, r, j); }
            int file_tail(const std::string &p, size_t m, std::string &o) override { return s.file_tail(p, m, o); }
            int listing(const std::string &d, const std::string &p, size_t m, std::string &o) override { return s.listing(d, p, m, o); }
            int mach(const std::string &w, std::string &o) override { return s.mach(w, o); }
            int pid_of(const std::string &n) override { return s.pid_of(n); }
            std::string console_home() override { return s.console_home(); }
            int spawn(const std::vector<std::string> &a, const std::string &o, bool t, long &h) override { return s.spawn(a, o, t, h); }
            int wait(long h, int t) override { return s.wait(h, t); }
            int socket_request(const std::string &p, const std::string &r, std::string &o) override { return s.socket_request(p, r, o); }
            int touch(const std::string &p) override { return s.touch(p); }
            void sleep_until(double) override {}
        } quick(src);
        uid_t u;
        gid_t g;
        owner_of(opt.runs, u, g);
        DirSink sink(job.dir, getuid() == 0 ? u : 0, g);
        std::vector<Result> b = run_phase_b(opt.no_delay ? static_cast<Sources &>(quick) : src, sink, job.ctx);
        Incident inc;
        {
            std::lock_guard<std::mutex> l(state);
            auto it = incidents.find(job.inc.run);
            inc = it != incidents.end() ? it->second : job.inc;
            inc.probes = job.ctx.probes;
            inc.phase_b_ms = long(ticks_to_s(mach_absolute_time() - job.tick) * 1000 + 0.5);
            incidents[inc.run] = inc;
        }
        sink.write("incident.json", incident_json(inc));
        sink.write("FINAL-handoff.json",
                   handoff_json(inc, job.a, b, true, utc_stamp(time(nullptr), "%Y-%m-%dT%H:%M:%SZ")));
        if (job.queue) enqueue(inc.run, job.dir);
        retention();
    }

    // F4/F5 (#875, #876): packs a compact (<= 2 MiB) or requested full (<= 20 MiB) bundle into
    // field/outbox/<run>.tar.gz (and <run>/bundle.tar.gz) for offline-readable upload by `bigsurf.py field sync`.
    void enqueue(const std::string &run, const std::string &run_dir)
    {
        uid_t u;
        gid_t g;
        owner_of(opt.runs, u, g);
        const std::string dir = opt.field + "/outbox";
        if (mkdirs(dir, u, g)) return;
        const std::string outbox_tgz = dir + "/" + run + ".tar.gz";
        const std::string run_tgz = run_dir + "/bundle.tar.gz";
        if (pack_run_dir(run_dir, outbox_tgz, std::nullopt, getuid() == 0 ? u : 0, g, nullptr, run_tgz) != 0) {
            // Fallback empty marker so filing still tracks the run if bundle packing failed.
            const std::string path = dir + "/" + run;
            int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
            if (fd >= 0) {
                if (u && getuid() == 0) fchown(fd, u, g);
                close(fd);
            }
        }
    }

    // Once per boot, from 120 s after boot: boots/<boot8>.json.
    void boot_record()
    {
        if (ticks_to_s(mach_absolute_time()) < 120) return;
        uid_t u;
        gid_t g;
        owner_of(opt.field, u, g);
        const std::string dir = opt.field + "/boots";
        if (mkdirs(dir, u, g)) return;
        const std::string path = dir + "/" + boot8() + ".json";
        struct stat st;
        if (!stat(path.c_str(), &st)) return;
        struct timeval bt{};
        size_t btl = sizeof bt;
        sysctlbyname("kern.boottime", &bt, &btl, nullptr, 0);
        std::string kexts;
        for (const auto &line : lines(run_capture({"/usr/bin/kmutil", "showloaded", "--list-only"}, 60)))
            if (line.find("com.apple.") == std::string::npos && line.find("Index") == std::string::npos)
                kexts += (kexts.empty() ? "" : ",") + jstr(squeeze(line));
        SystemSources src(0);
        std::string metal;
        src.mach("macho-uuid:/Library/GPUBundles/BigSurfMTLDriver.bundle/Contents/MacOS/BigSurfMTLDriver", metal);
        std::vector<std::pair<std::string, std::string>> f = {
            {"boot", jstr(sysctl_text("kern.bootsessionuuid"))},
            {"boot8", jstr(boot8())},
            {"boottime", jint(uint64_t(bt.tv_sec))},
            {"bootargs", jstr(sysctl_text("kern.bootargs"))},
            {"os_build", jstr(sysctl_text("kern.osversion"))},
            {"os_version", jstr(sysctl_text("kern.osproductversion"))},
            {"kexts", "[" + kexts + "]"},
            {"metal_plugin", jstr(squeeze(metal))},
            {"recorder", jstr(BSF_COMMIT)},
            {"written_uptime_s", jnum(double(long(ticks_to_s(mach_absolute_time()))))},
        };
        if (!opt.clone.empty()) {
            std::string installs = read_small(opt.clone + "/private/bigsurf-installs.json");
            size_t s = installs.find_first_not_of(" \n\t");
            f.push_back({"installs", s != std::string::npos && installs[s] == '{' ? installs : "null"});
            f.push_back({"clone", jstr(opt.clone)});
        }
        DirSink sink(dir, getuid() == 0 ? u : 0, g);
        sink.write(boot8() + ".json", boot_json(f));
    }

    void retention()
    {
        std::vector<RunEntry> runs;
        DIR *d = opendir(opt.runs.c_str());
        if (!d) return;
        const double now = wall_now();
        while (dirent *e = readdir(d)) {
            std::string n = e->d_name;
            if (n.compare(0, 6, "field-")) continue;
            const std::string dir = opt.runs + "/" + n;
            RunEntry r;
            r.name = n;
            r.bytes = tree_bytes(dir);
            for (const char *k : {"issue.md", "packet.json", "incident.json", "state.json"})
                r.kept_bytes += tree_bytes(dir + "/" + k);
            std::string inc = read_small(dir + "/incident.json"), st = read_small(dir + "/state.json");
            r.owner = inc.find("\"trigger\":\"owner\"") != std::string::npos;
            r.filed = json_number(st, "issue") > 0;
            double closed = json_number(st, "closed_at");
            r.closed_days = closed > 0 ? (now - closed) / 86400 : -1;
            struct stat s;
            r.age_days = stat((dir + "/incident.json").c_str(), &s) ? 0 : (now - double(s.st_mtime)) / 86400;
            r.raw_removed = !opendir_exists(dir + "/snap");
            runs.push_back(r);
        }
        closedir(d);
        for (const auto &ev : plan_retention(runs))
            remove_tree(opt.runs + "/" + ev.name, ev.what == Evict::RemoveAll ? std::vector<std::string>{}
                        : std::vector<std::string>{"issue.md", "packet.json", "incident.json", "state.json"});
    }

    // The background thread: phase B jobs, and the boot record every 30 s until it exists.
    void slow_loop()
    {
        pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
        while (!g_stopping) {
            Job job;
            bool have = false;
            {
                std::unique_lock<std::mutex> l(state);
                wake.wait_for(l, std::chrono::seconds(30), [&] { return !jobs.empty() || g_stopping; });
                if (!jobs.empty()) { job = jobs.front(); jobs.pop_front(); have = true; }
            }
            if (have) phase_b(job);
            boot_record();
        }
    }

    // ---- F1 window and F6 telemetry: one background-QoS thread --------------------------------------------------

    void window_loop()
    {
        pthread_set_qos_class_self_np(QOS_CLASS_BACKGROUND, 0);
        SystemMeter meter;
        Sampler sampler(meter);
        Period period(period_on, period_off);
        const std::string boot = boot8();
        prepare_dirs();
        start_window(boot);
        const double up0 = ticks_to_s(mach_absolute_time()), t0 = wall_now();
        {
            // the previous boot: the newest other boot record (.json, or .start if it ended before 120 s),
            // clean when it has an exit record
            std::string prev;
            double newest = -1;
            const std::string boots_dir = opt.field + "/boots";
            auto boot_files = list_dir(boots_dir);
            for (const auto &f : boot_files) {
                if (f.name.size() != 13 || f.name.compare(8, 5, ".json") || f.name.compare(0, 8, boot) == 0) continue;
                if (f.mtime > newest) { newest = f.mtime; prev = f.name.substr(0, 8); }
            }
            if (prev.empty()) {
                for (const auto &f : boot_files) {
                    if (f.name.size() != 14 || f.name.compare(8, 6, ".start") || f.name.compare(0, 8, boot) == 0)
                        continue;
                    if (f.mtime > newest) { newest = f.mtime; prev = f.name.substr(0, 8); }
                }
            }
            struct stat st;
            const int prev_clean = !prev.empty() && !stat((boots_dir + "/" + prev + ".exit").c_str(), &st);
            const std::string start = boots_dir + "/" + boot + ".start";
            const bool restart = !stat(start.c_str(), &st);
            unlink((boots_dir + "/" + boot + ".exit").c_str());
            append_file(start, "");

            // F3 (#874): detect previous-boot panic / unclean shutdown once per previous boot at startup.
            double prev_start_t = 0;
            if (!prev.empty()) {
                double bt = json_number(read_small(boots_dir + "/" + prev + ".json"), "boottime");
                if (bt > 0) prev_start_t = bt;
                else if (!stat((boots_dir + "/" + prev + ".start").c_str(), &st)) prev_start_t = double(st.st_mtime);
                else if (newest > 0) prev_start_t = newest;
            }
            struct timeval cur_bt{};
            size_t cur_bt_len = sizeof cur_bt;
            sysctlbyname("kern.boottime", &cur_bt, &cur_bt_len, nullptr, 0);
            const std::string panic_mark_path = boots_dir + "/last_panic_t";
            double last_panic_t = strtod(read_small(panic_mark_path).c_str(), nullptr);
            if (last_panic_t <= 0) last_panic_t = prev_start_t > 0 ? prev_start_t : double(cur_bt.tv_sec);
            const std::string unclean_guard = boots_dir + "/" + (prev.empty() ? boot : prev) + ".unclean";
            const bool already_reported = !stat(unclean_guard.c_str(), &st);
            auto sys_reports = list_report_files("/Library/Logs/DiagnosticReports");
            UncleanBootInput ub{prev, prev_clean != 0, already_reported, std::max(prev_start_t, last_panic_t),
                                sys_reports};
            std::string panic_name;
            if (auto ub_trig = evaluate_unclean_boot(ub, &panic_name)) {
                append_file(unclean_guard, "");
                double newest_p = last_panic_t;
                for (const auto &rf : sys_reports)
                    if (is_panic_report_name(rf.name) && rf.mtime > newest_p) newest_p = rf.mtime;
                write_file(panic_mark_path, std::to_string(long(newest_p) + 1) + "\n");
                if (!panic_name.empty()) {
                    std::string raw_panic;
                    SystemSources(0).file_tail("/Library/Logs/DiagnosticReports/" + panic_name, 512u << 10, raw_panic);
                    ub_trig->extra_file = "snap/panic.log";
                    ub_trig->extra_data = scrub_lines(raw_panic);
                }
                trigger_automatic(*ub_trig, up0, t0, mach_absolute_time(), true, true, true, prev);
            } else if (!stat(panic_mark_path.c_str(), &st)) {
                // Keep seed monotonic if nothing fired on first start.
            } else {
                write_file(panic_mark_path, std::to_string(long(cur_bt.tv_sec)) + "\n");
            }

            Reading init;
            if (telemetry) {
                read_energy(meter, init);
                read_wifi_ps(meter, init);
            }
            std::string boot_ev;
            std::optional<std::string> early_app;
            {
                std::lock_guard<std::mutex> l(app_mu);
                const bool have_app = !current_app.empty() ||
                                      access("/Library/Application Support/BigSurf/bin/bigsurf-touch-keyboard", X_OK) == 0;
                if (telemetry) {
                    boot_ev = ts.boot_line(t0, up0, boot, prev, prev_clean, restart, BSF_COMMIT,
                                           init.msr639.has_value(), init.msr641.has_value(), have_app,
                                           !init.wifi_ps.empty());
                    if (!current_app.empty()) early_app = ts.observe_app(t0, up0, current_app);
                }
                telemetry_started = true;
            }
            if (telemetry) {
                telemetry_line(t0, boot_ev);
                if (early_app) telemetry_line(t0, *early_app);
            }
        }
        rotate(t0);
        std::string rotate_day = local_day(t0);
        const uint64_t one = ns_to_ticks(1000000000ull);
        uint64_t tick = mach_absolute_time();
        double last_flush = up0, last_sched = -1e9, last_files = up0, rusage_up = up0;
        double rusage_cpu = process_cpu_ns(), rusage_slow = thread_cpu_ns();
        uint64_t samples = 0, k = 0;
        PeriodicDetectors detectors;
        uid_t cached_uid = 0;
        std::string cached_home;
        double cached_hz = 120.0;
        double last_hz_check = -1e9;
        while (!g_stopping) {
            tick += one;
            const uint64_t now = mach_absolute_time();
            if (now > tick + 5 * one) tick = now;   // far behind (a debugger, a stall): no burst of catch-up samples
            else mach_wait_until(tick);
            if (g_stopping) break;
            const double up = ticks_to_s(mach_absolute_time()), t = wall_now();
            const bool five = (k++ % 5 == 0);
            // While the panel is off there are no interactive frames, and debug.bigsurfxe_gpu_power would wake
            // 00:02.0 BAR0 MMIO across the System Agent Fabric at 1 Hz (#1041). Poll only the display/AC edges every
            // 5 s; if watch_edges() observes display_on == 1, fall straight into the lit 1 Hz + 5 s pass on this tick.
            if (sampler.display_on && *sampler.display_on == 0 && five) sampler.watch_edges();
            if (sampler.display_on && *sampler.display_on == 0) {
                sampler.standby_skip();
                detectors.standby_skip();
            } else {
                const Second sec = sampler.second(t, up);
                std::string cl;
                Counters c;
                if (five) {
                    c = sampler.counters(t, up);
                    cl = counters_line(c);
                }
                {
                    std::lock_guard<std::mutex> l(win);
                    const std::string sl = second_line(sec);
                    ring_s.push(sl);
                    minute.add(sec);
                    pending += sl + "\n";
                    if (!cl.empty()) {
                        ring_c.push(cl);
                        minute.add(c);
                        pending += cl + "\n";
                    }
                }
                samples++;

                // F3 (#874): calm 5 s lit detectors. Never run while display_on == 0 or at loginwindow (!session).
                if (five && !g_stopping) {
                    const bool disp_on = !sampler.display_on || *sampler.display_on != 0;
                    if (!disp_on) {
                        detectors.standby_skip();
                    } else {
                        const uid_t cuid = console_uid();
                        const bool session = (cuid != 0);
                        if (!session) {
                            detectors.reset_session();
                            cached_uid = 0;
                            cached_home.clear();
                        } else if (up >= 110.0) {
                            if (cuid != cached_uid) {
                                cached_uid = cuid;
                                cached_home = console_home_for(cuid);
                            }
                            std::vector<TriggerSpec> fired;
                            if (auto ff = detectors.flip_failed.step(c)) fired.push_back(std::move(*ff));

                            auto it_flips = c.d.find("flips0");
                            const uint64_t flips0_d = it_flips != c.d.end() ? it_flips->second : 0;
                            if (detectors.frame_budget.should_probe_ring(flips0_d)) {
                                if (up - last_hz_check >= 60.0) {
                                    last_hz_check = up;
                                    Props fb;
                                    if (!meter.property("IOFramebuffer", "BigSurfPanelTiming", fb)) {
                                        auto clk = num(fb, "BigSurfPanelTiming[0]");
                                        auto ht = num(fb, "BigSurfPanelTiming[2]");
                                        auto vt = num(fb, "BigSurfPanelTiming[6]");
                                        if (clk && ht && vt && *ht > 0 && *vt > 0)
                                            cached_hz = std::round(*clk / (*ht * *vt) * 10.0) / 10.0;
                                    }
                                }
                                std::string raw_flips;
                                std::vector<FlipSample> fs;
                                uint64_t rec = 0;
                                if (!meter.sysctl("debug.bigsurfxe_display_flips", raw_flips) &&
                                    parse_flip_dump(raw_flips, fs, rec)) {
                                    if (auto fb_trig = detectors.frame_budget.step(fs, rec, tb.numer, tb.denom,
                                                                                   cached_hz))
                                        fired.push_back(std::move(*fb_trig));
                                }
                            }

                            std::map<std::string, int> pids;
                            watched_pids(kWatchedDaemons, sizeof(kWatchedDaemons) / sizeof(kWatchedDaemons[0]), pids);
                            for (auto &t_pd : detectors.process_death.step_pids(pids, !g_stopping))
                                fired.push_back(std::move(t_pd));

                            auto sys_rep = list_report_files("/Library/Logs/DiagnosticReports");
                            auto user_rep = cached_home.empty()
                                                ? std::vector<ReportFile>{}
                                                : list_report_files(cached_home + "/Library/Logs/DiagnosticReports");
                            auto tdr_rep = list_report_files("/Library/Logs/BigSurf/xe-tdr");
                            for (auto &t_rp : detectors.process_death.step_reports(sys_rep, user_rep, tdr_rep,
                                                                                   !g_stopping))
                                fired.push_back(std::move(t_rp));

                            Props wifi_p, mld_p, bt_p, audio_p;
                            meter.property("BigSurfWiFi", "IOLinkStatus", wifi_p);
                            meter.property("BigSurfWiFi", "FirmwarePowerSave", wifi_p);
                            meter.property("BigSurfWiFi", "TransportFault", wifi_p);
                            meter.property("MldTransport", "RuntimeState", mld_p);
                            meter.property("BigSurfBluetooth", "RuntimeState", bt_p);
                            meter.property("BigSurfBluetooth", "TransportFault", bt_p);
                            meter.property("BigSurfBluetooth", "FirmwarePowerState", bt_p);
                            meter.property("BigSurfAudioDriver", "BigSurfAudioSpeaker", audio_p);
                            meter.property("BigSurfAudioDriver", "BigSurfAudioCeiling", audio_p);
                            std::string wd_status;
                            meter.sysctl("kern.bigsurf_watchdog.status", wd_status);

                            const uint64_t rr_d = c.d.count("wifi_recovery") ? c.d["wifi_recovery"] : 0;
                            for (auto &t_de : detectors.driver_error.step(
                                     extract_driver_faults(wifi_p, bt_p, audio_p, wd_status, rr_d)))
                                fired.push_back(std::move(t_de));
                            for (auto &t_ld : detectors.link_drop.step(
                                     extract_link_sample(disp_on, wifi_p, mld_p, bt_p)))
                                fired.push_back(std::move(t_ld));

                            bool has_aud = false;
                            uint64_t aud_resets = 0, aud_underruns = 0;
                            extract_audio_counters(audio_p, has_aud, aud_resets, aud_underruns);
                            if (auto t_au = detectors.audio_underrun.step(up, has_aud, aud_resets, aud_underruns))
                                fired.push_back(std::move(*t_au));

                            const uint64_t trig_tick = mach_absolute_time();
                            for (const auto &trig : fired)
                                trigger_automatic(trig, up, t, trig_tick, session, disp_on);
                        }
                    }
                }
            }
            if (telemetry && period.due(up, sampler.display_on, sampler.ac)) {
                const bool sched = up - last_sched >= 300;
                if (sched) last_sched = up;
                Reading r = take_reading(meter, sampler, t, up, sched);
                std::vector<std::string> lines;
                {
                    std::lock_guard<std::mutex> l(app_mu);
                    r.app = current_app;
                    lines = ts.step(r);
                }
                for (const auto &line : lines) telemetry_line(t, line);
                period.taken(up, r.display_on, r.ac ? r.ac : sampler.ac);
            }
            if (up - last_flush >= kFlushS) {
                last_flush = up;
                flush(boot, up, t);
            }
            const std::string now_day = local_day(t);
            if (up - last_files >= 3600 || now_day != rotate_day) {
                last_files = up;
                rotate_day = now_day;
                rotate(t);
            }
            if (up - rusage_up >= opt.rusage_every) {
                const double cpu = process_cpu_ns(), slow = thread_cpu_ns();
                const std::string line = rusage_line(t, up, cpu - rusage_cpu, slow - rusage_slow, up - rusage_up, samples);
                append_file(opt.field + "/rusage.log", line + "\n");
                fprintf(stderr, "bigsurf-field: %s\n", line.c_str());
                if (telemetry) telemetry_line(t, line);
                rusage_up = up;
                rusage_cpu = cpu;
                rusage_slow = slow;
                samples = 0;
            }
        }
    }

    // SIGTERM (a shutdown, a reinstall): the window's last minute and the exit record, so the next start knows this
    // boot ended cleanly.
    void exit_record()
    {
        const double t = wall_now(), up = ticks_to_s(mach_absolute_time());
        const std::string boot = boot8();
        if (!wdir.empty()) flush(boot, up, t);
        if (telemetry && !tdir.empty())
            telemetry_line(t, JObj().str("ev", "exit").num("t", double(long(t))).num("up", double(long(up)))
                                  .num("clean", 1).done());
        append_file(opt.field + "/boots/" + boot + ".exit", JObj().num("t", double(long(t))).num("up", double(long(up))).done() + "\n");
    }

    Options opt;

private:
    void telemetry_line(double t, const std::string &line)
    {
        std::lock_guard<std::mutex> l(tele);
        day = local_day(t);   // a new day's first line opens its file; the loop's rotate() compresses yesterday's
        append_file(tdir + "/" + day + ".jsonl", line + "\n");
    }

    // Start: the other boots' segments to prev/ (the previous boot's last ten minutes), the minute tier of the last
    // 24 h back into its ring.
    void start_window(const std::string &boot)
    {
        const double t = wall_now();
        const long minute = long(ticks_to_s(mach_absolute_time()) / 60);
        WindowPlan plan = plan_window(list_dir(wdir), boot, minute, t, true);
        const std::string prev = wdir + "/prev";
        if (plan.clear_prev) remove_tree(prev, {});
        mkdir(prev.c_str(), 0755);
        for (const auto &n : plan.to_prev) rename((wdir + "/" + n).c_str(), (prev + "/" + n).c_str());
        for (const auto &n : plan.remove) unlink((wdir + "/" + n).c_str());
        std::vector<WindowFile> mins;
        for (const auto &f : list_dir(wdir))
            if (f.name.size() > 4 && f.name.compare(f.name.size() - 4, 4, ".min") == 0 && t - f.mtime <= 86400) mins.push_back(f);
        std::sort(mins.begin(), mins.end(), [](const WindowFile &a, const WindowFile &b) { return a.mtime < b.mtime; });
        std::lock_guard<std::mutex> l(win);
        for (const auto &f : mins) {
            std::string text = read_small_all(wdir + "/" + f.name);
            size_t at = 0;
            while (at < text.size()) {
                size_t e = text.find('\n', at);
                std::string line = text.substr(at, e == std::string::npos ? std::string::npos : e - at);
                if (json_number(line, "t") >= t - 86400) {
                    ring_m.push(line);
                    if (f.name.compare(0, boot.size(), boot) == 0) boot_minutes++;
                }
                if (e == std::string::npos) break;
                at = e + 1;
            }
        }
    }

    // Every minute: the minute's lines as one segment file, the minute line appended to <boot8>.min, old files out.
    // Returns without touching the filesystem when dark standby queued no window lines (#1041).
    void flush(const std::string &boot, double up, double t)
    {
        std::string seg, mline;
        {
            std::lock_guard<std::mutex> l(win);
            seg.swap(pending);
            if (!minute.empty()) {
                mline = minute.line();
                ring_m.push(mline);
                boot_minutes++;
                minute = Minute();
            }
        }
        if (seg.empty() && mline.empty()) return;
        const long m = long(up / 60);
        if (!seg.empty()) write_file(wdir + "/" + boot + "-" + std::to_string(m) + ".seg", seg);
        if (!mline.empty()) {
            const std::string mf = wdir + "/" + boot + ".min";
            append_file(mf, mline + "\n");
            if (boot_minutes > kMinuteLines + 60) {   // keep this boot's last 24 h
                std::vector<std::string> lines;
                {
                    std::lock_guard<std::mutex> l(win);
                    lines = ring_m.lines();
                    boot_minutes = kMinuteLines;
                }
                std::string keep;
                for (size_t i = lines.size() > kMinuteLines ? lines.size() - kMinuteLines : 0; i < lines.size(); i++)
                    keep += lines[i] + "\n";
                write_file(mf, keep);
            }
        }
        for (const auto &n : plan_window(list_dir(wdir), boot, m, t, false).remove) unlink((wdir + "/" + n).c_str());
    }

    // Hourly and at a new day: earlier days gzipped, the oldest files evicted past the budget (200 MB).
    void rotate(double t)
    {
        std::vector<DayFile> files;
        for (const auto &f : list_dir(tdir)) {
            struct stat st;
            if (!stat((tdir + "/" + f.name).c_str(), &st)) files.push_back({f.name, uint64_t(st.st_size)});
        }
        FilePlan plan = plan_files(files, local_day(t), budget);
        for (const auto &n : plan.remove) unlink((tdir + "/" + n).c_str());
        std::lock_guard<std::mutex> l(tele);   // today's file is never compressed, but appends and gzip stay apart
        for (const auto &n : plan.compress) gzip_file(tdir + "/" + n);
    }

    static bool opendir_exists(const std::string &p)
    {
        struct stat st;
        return !stat(p.c_str(), &st) && S_ISDIR(st.st_mode);
    }
    static std::vector<std::string> lines(const std::string &s)
    {
        std::vector<std::string> out;
        size_t at = 0;
        while (at < s.size()) {
            size_t e = s.find('\n', at);
            out.push_back(s.substr(at, e == std::string::npos ? std::string::npos : e - at));
            if (e == std::string::npos) break;
            at = e + 1;
        }
        return out;
    }
    static std::string squeeze(const std::string &s)
    {
        std::string out;
        for (char c : s) {
            if (c == '\n' || c == '\t') c = ' ';
            if (c == ' ' && (out.empty() || out.back() == ' ')) continue;
            out += c;
        }
        while (!out.empty() && out.back() == ' ') out.pop_back();
        return out;
    }

    mach_timebase_info_data_t tb{};
    Limiter limiter;
    std::mutex marking, state;
    std::condition_variable wake;
    std::deque<Job> jobs;
    std::map<std::string, Incident> incidents;
    unsigned runs_taken = 0;
    // F1/F6
    std::mutex win, tele, app_mu;
    Ring ring_s{kSecondLines}, ring_c{kCounterLines}, ring_m{kMinuteLines};
    Minute minute;
    TelemetryState ts;
    std::string pending, wdir, tdir, day, current_app;
    bool telemetry_started = false;
    size_t boot_minutes = 0;
    std::atomic<bool> telemetry{true};
    uint64_t budget = uint64_t(200) << 20;
    double period_on = 30, period_off = 300;
};

int listen_on(const std::string &path)
{
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path) return -1;
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    unlink(path.c_str());
    if (bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a) || listen(fd, 16)) { close(fd); return -1; }
    // Console-session agents (bigsurf-touch-keyboard) run as the console user; peer_allowed() enforces UID access.
    chmod(path.c_str(), 0666);
    return fd;
}

void serve(Recorder &rec, int listener)
{
    pthread_set_qos_class_self_np(QOS_CLASS_USER_INITIATED, 0);
    const uid_t daemon_uid = getuid();
    while (!g_stopping) {
        pollfd p{listener, POLLIN, 0};
        if (poll(&p, 1, 1000) <= 0) continue;
        int fd = accept(listener, nullptr, nullptr);
        if (fd < 0) continue;
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
        uid_t uid = 1;
        gid_t gid = 0;
        std::string reply;
        if (getpeereid(fd, &uid, &gid) || !peer_allowed(uid, daemon_uid, console_uid())) reply = "error: not allowed";
        else {
            struct timeval tv{2, 0};
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
            std::string req;
            char b[4096];
            ssize_t n;
            while (req.find('\n') == std::string::npos && (n = read(fd, b, sizeof b)) > 0 && req.size() < 65536)
                req.append(b, size_t(n));
            reply = route_request(rec, req.substr(0, req.find('\n')), uid, daemon_uid);
        }
        reply += "\n";
        (void)!write(fd, reply.data(), reply.size());
        close(fd);
    }
}

int client(const std::string &path, const std::string &request)
{
    SystemSources s(0);
    std::string out;
    int err = s.socket_request(path, request, out);
    if (err) {
        fprintf(stderr, "bigsurf-field: %s: %s\n", path.c_str(), err == ECONNREFUSED ? "the recorder is not running" : strerror(err));
        return 1;
    }
    fputs(out.c_str(), stdout);
    return out.compare(0, 2, "ok") ? 1 : 0;
}

std::string clean(std::string s)
{
    for (auto &c : s)
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    return s;
}

int print_readouts(bool json)
{
    if (json) {
        std::string out = "[";
        for (size_t i = 0; i < kReadoutCount; i++) {
            const auto &r = kReadouts[i];
            out += std::string(i ? ",\n" : "") + JObj().str("name", r.name).str("kind", kind_name(r.kind))
                       .str("source", r.source).str("keys", r.keys).str("phase", phase_name(r.phase)).str("cost", r.cost)
                       .str("issue", r.issue).str("sets", r.sets).str("out", r.out).str("only", r.only).done();
        }
        puts((out + "]").c_str());
        return 0;
    }
    printf("%-20s %-5s %-14s %-6s %-28s %s\n", "readout", "phase", "kind", "issue", "sets", "source");
    for (const auto &r : kReadouts)
        printf("%-20s %-5s %-14s %-6s %-28s %s%s%s   [cost: %s]\n", r.name, phase_name(r.phase), kind_name(r.kind), r.issue,
               r.sets, r.source, r.keys[0] ? " keys=" : "", r.keys, r.cost);
    return 0;
}

int usage()
{
    fputs("usage: bigsurf-field run [--runs DIR] [--field DIR] [--socket PATH] [--clone DIR] [--stall-dir DIR]\n"
          "       bigsurf-field mark \"text\" [--category C] [--via V] [--socket PATH]\n"
          "       bigsurf-field note RUN \"text\" [--category C] [--socket PATH]\n"
          "       bigsurf-field status [--socket PATH]\n"
          "       bigsurf-field readouts [--json]\n"
          "       bigsurf-field snapshot [--runs DIR] [--field DIR] [--category C] [--via V] [--no-delay] [\"text\"]\n"
          "       bigsurf-field bundle RUN_DIR [--full] [--out FILE]\n"
          "       bigsurf-field dump [--last 10m|24h] [--socket PATH]\n"
          "       bigsurf-field telemetry on|off [--socket PATH]\n"
          "       bigsurf-field app CLASS [--socket PATH]\n"
          "       bigsurf-field run --dry DIR [--rusage-every S]\n"
          "categories: lag input display network battery audio crash other\n"
          "app classes: browser dev media office terminal game system other\n", stderr);
    return 2;
}

Recorder *g_recorder = nullptr;
void stall_event_bridge(const sc_event *ev, double gap_ms, int power, uid_t console)
{
    if (g_recorder) g_recorder->on_stall_event(ev, gap_ms, power, console);
}

}  // namespace

int main(int argc, char **argv)
{
    if (argc < 2) return usage();
    const std::string cmd = argv[1];
    Options opt;
    if (const char *s = getenv("BIGSURF_FIELD_SOCKET")) opt.socket = s;
    std::string category, via, text, last = "10m", dry, out_file;
    std::vector<std::string> rest;
    bool json = false, full_bundle = false;
    for (int i = 2; i < argc; i++) {
        std::string a = argv[i];
        auto val = [&](std::string &dst) {
            if (i + 1 >= argc) { fprintf(stderr, "bigsurf-field: %s needs a value\n", a.c_str()); exit(2); }
            dst = argv[++i];
        };
        if (a == "--runs") val(opt.runs);
        else if (a == "--field") val(opt.field);
        else if (a == "--socket") val(opt.socket);
        else if (a == "--clone") val(opt.clone);
        else if (a == "--stall-dir") val(opt.stall_dir);
        else if (a == "--category") val(category);
        else if (a == "--via") val(via);
        else if (a == "--no-delay") opt.no_delay = true;
        else if (a == "--last") val(last);
        else if (a == "--dry") val(dry);
        else if (a == "--out") val(out_file);
        else if (a == "--full") full_bundle = true;
        else if (a == "--rusage-every") {
            std::string v;
            val(v);
            opt.rusage_every = atof(v.c_str());
            if (opt.rusage_every < 10) return usage();
        }
        else if (a == "--json") json = true;
        else if (a.compare(0, 2, "--") == 0) return usage();
        else rest.push_back(a);
    }
    for (size_t i = 0; i < rest.size(); i++) text += (i ? " " : "") + rest[i];
    if (cmd == "readouts") return print_readouts(json);
    if (cmd == "bundle") {
        if (rest.empty()) return usage();
        const std::string run_dir = rest[0];
        const std::string dst = out_file.empty() ? run_dir + "/bundle.tar.gz" : out_file;
        BundleReport rep;
        std::optional<BundleMode> mo = full_bundle ? std::optional<BundleMode>(BundleMode::Full) : std::nullopt;
        int err = pack_run_dir(run_dir, dst, mo, 0, 0, &rep);
        if (err) { fprintf(stderr, "bigsurf-field bundle: %s\n", strerror(err)); return 1; }
        printf("%s bytes=%zu raw=%zu files=%zu\n", dst.c_str(), rep.tgz_bytes, rep.raw_bytes, rep.included.size());
        return 0;
    }
    if (cmd == "mark") return client(opt.socket, "mark\t" + clean(via.empty() ? "cli" : via) + "\t" + clean(category) + "\t" + clean(text));
    if (cmd == "note") {
        if (rest.empty()) return usage();
        std::string note;
        for (size_t i = 1; i < rest.size(); i++) note += (i > 1 ? " " : "") + rest[i];
        return client(opt.socket, "note\t" + clean(rest[0]) + "\t" + clean(category) + "\t" + clean(note));
    }
    if (cmd == "status") return client(opt.socket, "status");
    if (cmd == "dump") return client(opt.socket, "dump\t" + clean(last));
    if (cmd == "telemetry") {
        if (rest.size() != 1) return usage();
        return client(opt.socket, "set\ttelemetry\t" + clean(rest[0]));
    }
    if (cmd == "app") {
        if (rest.size() != 1) return usage();
        return client(opt.socket, "app " + clean(rest[0]));
    }
    signal(SIGPIPE, SIG_IGN);
    if (cmd == "snapshot") {
        Recorder rec(opt);
        std::string reply = rec.mark(via.empty() ? "snapshot" : via, category, text, true);
        puts(reply.c_str());
        return reply.compare(0, 2, "ok") ? 1 : 0;
    }
    if (cmd != "run") return usage();
    if (!dry.empty()) {
        // a host trial: everything under DIR, the socket relative to it when the full path is too long for sun_path
        if (mkdir(dry.c_str(), 0755) && errno != EEXIST) { perror(dry.c_str()); return 1; }
        opt.runs = dry + "/runs";
        opt.field = dry + "/field";
        opt.stall_dir = dry + "/stall";
        opt.socket = dry + "/field.sock";
        if (opt.socket.size() >= sizeof(sockaddr_un{}.sun_path)) {
            if (chdir(dry.c_str())) { perror(dry.c_str()); return 1; }
            opt.socket = "field.sock";
        }
        if (mkdir(opt.stall_dir.c_str(), 0755) && errno != EEXIST) { perror(opt.stall_dir.c_str()); return 1; }
    }
    static Recorder rec(opt);
    g_recorder = &rec;
    bigsurf_stall_event_hook = stall_event_bridge;
    rec.load_settings();
    rec.prepare_dirs();
    int listener = listen_on(opt.socket);
    if (listener < 0) fprintf(stderr, "bigsurf-field: socket %s: %s (marks are off)\n", opt.socket.c_str(), strerror(errno));
    std::thread slow([] { rec.slow_loop(); });
    std::thread window([] { rec.window_loop(); });
    std::thread sock;
    if (listener >= 0) sock = std::thread([listener] { serve(rec, listener); });
    // the stall recorder's loop, unchanged, on this thread: it returns at SIGTERM/SIGINT/SIGHUP
    std::string dir = opt.stall_dir;
    char *stall_argv[] = {const_cast<char *>("bigsurf-stall"), const_cast<char *>("--dir"), &dir[0], nullptr};
    int rc = bigsurf_stall_main(3, stall_argv);
    g_stopping = true;
    if (listener >= 0) { close(listener); unlink(opt.socket.c_str()); }
    window.join();   // it wakes within a second of g_stopping; then the exit record has the files to itself
    rec.exit_record();
    // phase B of a mark still running is cut off here; its FINAL-handoff.json keeps phase B `pending`
    _exit(rc);
}
