// bigsurf-sched: CLI for BigSurfSched (#116). Run as root on the Surface.
//
// Stage 0, straight to the kext:
//   bigsurf-sched threads <pid>                     class, effective QoS and priorities of every thread (0.6)
//   bigsurf-sched snapshot <hz> <seconds>           CSV of kern.bigsurf_sched.snapshot samples (stage-0 baseline)
//   bigsurf-sched energy <hz> <seconds>             package and domain RAPL energy MSR samples (0.9, M5, #907)
// Stage 1, through bigsurf-schedd (socket $BIGSURF_SCHED_SOCKET, default /var/run/bigsurf-schedd.sock):
//   bigsurf-sched status                            daemon state, then the kext's status and policy report
//   bigsurf-sched mode auto|performance|balanced|saver   owner mode; holds until `mode auto` or a restart
//   bigsurf-sched app set <bundle-id|/path|team:ID> perf|eco|auto   saved to the rules file
//   bigsurf-sched app list
//   bigsurf-sched rules show | apply <file> | try <file>   apply saves the file; try lasts until restart
//
// Stages 2-3, straight to the kext (work with or without the daemon):
//   bigsurf-sched enable off|shadow|enforce         kern.bigsurf_sched.enable; shadow needs the route installed
//                                                   and the stall watchdog armed; enforce also needs shadow
//                                                   decisions this boot with no error and no self-off
//   bigsurf-sched stats                             hook statistics (kern.bigsurf_sched.stats)
//   bigsurf-sched trace <cpu> [since]               one CPU's sampled records, one line each, CSV
//   bigsurf-sched trace-all <seconds>               every CPU's ring drained at 200 ms cadence for <seconds>, CSV
//   bigsurf-sched trace-shift [n]                   keep 1 decision in 2^n in the rings (0..10, default 4)
//   bigsurf-sched link-read                         reads kern.bigsurf_power.link as a user process; exit 0 only
//                                                   when it is refused with EPERM (#369 F3: the OID is kernel-only;
//                                                   sysctl(8) prints nothing for it, so its output proves nothing)
//   bigsurf-sched guard [reset]                     the boot-guard record; reset stores clean:0 for the next boot
//
// threads: task_for_pid + task_threads (as tools/bigsurf-pin.cpp); each thread port name goes to
// kern.bigsurf_sched.thread, which resolves it in this task with port_name_to_thread.
#include <errno.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <string>
#include "KextState.hpp"
#include "ProbeABI.hpp"
#include "Snapshot.hpp"

namespace {
const char *className(int c) {
    static const char *names[] = {"?", "IDLE", "KERNEL", "REALTIME", "BACKGROUND", "UTILITY", "NONUI", "UI", "ABOVEUI", "USER_INITIATED"};
    return c >= 1 && c <= 9 ? names[c] : "?";
}
const char *qosName(int q) {
    static const char *names[] = {"UNSPECIFIED", "MAINTENANCE", "BACKGROUND", "UTILITY", "LEGACY", "USER_INITIATED", "USER_INTERACTIVE"};
    return q >= 0 && q <= 6 ? names[q] : "?";
}

int usage() {
    fputs("usage: bigsurf-sched threads <pid> | snapshot <hz> <seconds> | energy <hz> <seconds>\n"
          "       bigsurf-sched status | mode auto|performance|balanced|saver | app set <bundle-id|/path|team:ID> perf|eco|auto\n"
          "       bigsurf-sched app list | rules show | rules apply <file> | rules try <file>\n"
          "       bigsurf-sched enable off|shadow|enforce | stats | trace <cpu> [since] | trace-all <seconds> | trace-shift [n]\n"
          "       bigsurf-sched guard [reset] | link-read\n", stderr);
    return 2;
}

int threads(long pid) {
    mach_port_t task = MACH_PORT_NULL;
    kern_return_t kr = task_for_pid(mach_task_self(), int(pid), &task);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "task_for_pid(%ld): %s\n", pid, mach_error_string(kr)); return 1; }
    thread_act_array_t list = nullptr;
    mach_msg_type_number_t count = 0;
    kr = task_threads(task, &list, &count);
    if (kr != KERN_SUCCESS) { fprintf(stderr, "task_threads: %s\n", mach_error_string(kr)); return 1; }
    printf("pid=%ld threads=%u\nindex,tid,name,perfcontrol_class,effective_qos,base_pri,sched_pri,sched_mode\n", pid, count);
    int failed = 0;
    for (mach_msg_type_number_t i = 0; i < count; ++i) {
        thread_extended_info_data_t info {};
        mach_msg_type_number_t n = THREAD_EXTENDED_INFO_COUNT;
        if (thread_info(list[i], THREAD_EXTENDED_INFO, thread_info_t(&info), &n) != KERN_SUCCESS) info.pth_name[0] = 0;
        for (char *c = info.pth_name; *c; ++c) if (*c == ',' || *c == '\n') *c = ' ';
        uint32_t port = list[i];
        bss::ThreadRecord r {};
        size_t size = sizeof(r);
        if (sysctlbyname("kern.bigsurf_sched.thread", &r, &size, &port, sizeof(port)) || size != sizeof(r) ||
            r.version != bss::ThreadRecordVersion) {
            perror("kern.bigsurf_sched.thread");
            ++failed;
        } else {
            printf("%u,%llu,%s,%s(%d),%s(%d),%d,%d,%u\n", i, (unsigned long long)r.tid, info.pth_name, className(r.perfcontrolClass),
                   r.perfcontrolClass, qosName(r.effectiveQoS), r.effectiveQoS, r.basePri, r.schedPri, r.schedMode);
        }
        mach_port_deallocate(mach_task_self(), list[i]);
    }
    vm_deallocate(mach_task_self(), vm_address_t(list), count * sizeof(list[0]));
    mach_port_deallocate(mach_task_self(), task);
    return failed ? 1 : 0;
}

// Calls sample() hz times a second for the given seconds, on an absolute schedule.
template <class F> int every(double hz, double seconds, F sample) {
    if (!(hz > 0 && hz <= 200 && seconds > 0 && seconds <= 3600)) return usage();
    mach_timebase_info_data_t tb;
    mach_timebase_info(&tb);
    const uint64_t period = uint64_t(1e9 / hz) * tb.denom / tb.numer;
    const uint64_t samples = uint64_t(hz * seconds);
    uint64_t next = mach_absolute_time();
    for (uint64_t i = 0; i < samples; ++i) {
        if (!sample()) return 1;
        next += period;
        mach_wait_until(next);
    }
    return 0;
}

int snapshot(double hz, double seconds) {
    puts("time_ns,cpu,state,current_pri,perfcontrol_class,urgency");
    return every(hz, seconds, [] {
        bss::Snapshot s {};
        size_t size = sizeof(s);
        if (sysctlbyname("kern.bigsurf_sched.snapshot", &s, &size, nullptr, 0) || s.version != bss::SnapshotVersion) {
            perror("kern.bigsurf_sched.snapshot");
            return false;
        }
        for (uint32_t c = 0; c < s.count && c < 16; ++c)
            printf("%llu,%d,%d,%d,%d,%d\n", (unsigned long long)s.timeNs, s.cpu[c].cpuId, s.cpu[c].state, s.cpu[c].currentPri,
                   s.cpu[c].perfcontrolClass, s.cpu[c].urgency);
        return true;
    });
}

int energy(double hz, double seconds) {
    return every(hz, seconds, [] {
        char text[256];
        size_t size = sizeof(text);
        if (sysctlbyname("kern.bigsurf_sched.energy", text, &size, nullptr, 0)) { perror("kern.bigsurf_sched.energy"); return false; }
        puts(text);
        return true;
    });
}
// One request to bigsurf-schedd: the command line (fields separated by tabs, so paths may hold spaces), then
// the payload. Returns -1 when the daemon is not
// reachable, 1 when it answered with an error, 0 otherwise.
int ask(const std::string &line, const std::string &payload, bool quietIfDown = false) {
    const char *env = getenv("BIGSURF_SCHED_SOCKET");
    const std::string path = env && *env ? env : "/var/run/bigsurf-schedd.sock";
    sockaddr_un a {};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof(a.sun_path)) { fprintf(stderr, "socket path too long\n"); return -1; }
    memcpy(a.sun_path, path.c_str(), path.size() + 1);
    const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof(a))) {
        if (!quietIfDown) fprintf(stderr, "bigsurf-schedd not reachable at %s: %s\n", path.c_str(), strerror(errno));
        if (fd >= 0) close(fd);
        return -1;
    }
    const std::string request = line + "\n" + payload;
    for (size_t at = 0; at < request.size();) {
        const ssize_t n = write(fd, request.data() + at, request.size() - at);
        if (n <= 0) { perror("write"); close(fd); return -1; }
        at += size_t(n);
    }
    shutdown(fd, SHUT_WR);
    std::string reply;
    char buffer[4096];
    ssize_t n;
    while ((n = read(fd, buffer, sizeof(buffer))) > 0) reply.append(buffer, size_t(n));
    close(fd);
    fputs(reply.c_str(), stdout);
    return reply.compare(0, 6, "error:") == 0 ? 1 : 0;
}

const char *preferName(bss::Prefer p) { return p == bss::Prefer::P ? "P" : p == bss::Prefer::E ? "E" : "any"; }

// The kext side, read directly: works with or without the daemon.
int kextStatus() {
    char text[1536];
    size_t size = sizeof(text);
    if (sysctlbyname("kern.bigsurf_sched.status", text, &size, nullptr, 0)) { perror("kern.bigsurf_sched.status"); return 1; }
    printf("kext: %s\n", text);
    bss::PolicyReport r {};
    size = sizeof(r);
    if (sysctlbyname("kern.bigsurf_sched.policy", &r, &size, nullptr, 0) || size != sizeof(r) || r.version != bss::PolicyReportVersion) {
        perror("kern.bigsurf_sched.policy");
        return 1;
    }
    const char *source = r.source == bss::SnapshotSource::Daemon ? "daemon" : r.source == bss::SnapshotSource::Builtin ? "builtin" : "none";
    printf("kext policy: source=%s gen=%u mode=%s enabled=%u layout=%u p=%#x e=%#x parked=%#x unpark_queue=%u leave_min_us=%u "
           "ipi_min_us=%u overrides=%u stale=%u dropped=%u last_error=%s publications=%u rejections=%u acting=%s\n",
           source, r.generation, bss::modeName(r.mode), r.enabled, r.layout, r.topology.p, r.topology.e, r.parked, r.unparkQueue,
           r.leaveMinUs, r.ipiMinUs, r.overrides, r.stale, r.dropped, bss::inputErrorName(r.lastError), r.publications,
           r.rejections, r.acting ? "yes" : "no");
    static const char *const classes[] = {"interactive", "default", "utility", "background"};
    for (unsigned i = 0; i < bss::RuleClasses; ++i)
        printf("  %-11s %s %s%s%s\n", classes[i], preferName(r.rules[i].prefer),
               r.rules[i].prefer == bss::Prefer::Any ? "" : r.rules[i].spill == bss::Spill::Now ? "now" : "never",
               r.rules[i].displace ? " displace" : "", r.rules[i].leave ? " leave" : "");
    return 0;
}

int enable(const char *word) {
    int value = !strcmp(word, "enforce") ? 2 : !strcmp(word, "shadow") ? 1 : !strcmp(word, "off") ? 0 : -1;
    if (value < 0) return usage();
    int old = -1;
    size_t size = sizeof(old);
    if (sysctlbyname("kern.bigsurf_sched.enable", &old, &size, &value, sizeof(value))) {
        const int e = errno;
        fprintf(stderr, "enable %s: %s\n", word,
                e == EBUSY ? "refused: the watchdog is not armed (see kern.bigsurf_sched.status)"
                : e == ENODEV ? "refused: the route is not installed (see kern.bigsurf_sched.status)"
                : e == EPERM && value == 2 ? "refused: no clean shadow this boot, or enforce switched itself off "
                                             "(see the last request in kern.bigsurf_sched.status)"
                                           : strerror(e));
        return 1;
    }
    printf("enable %s -> %s\n", bss::enableName(bss::Enable(old)), word);
    return 0;
}

// Shadow records: a = the stock CPU, b = the policy's. Place (enforce) records: a = the hint, b = the CPU
// returned. ticks: the decision's TSC ticks.
bool readRing(uint32_t cpu, uint32_t since, bss::TraceDump &d) {
    bss::TraceRequest q {cpu, since};
    size_t size = sizeof(d);
    if (sysctlbyname("kern.bigsurf_sched.trace", &d, &size, &q, sizeof(q)) || d.version != bss::TraceDumpVersion) {
        perror("kern.bigsurf_sched.trace");
        return false;
    }
    return true;
}
const char *const TraceHeader = "cpu,seq,time_us,tid,kind,class,mode,a_cpu,b_cpu,sched_pri,flags,ticks\n";
void printRecords(const bss::TraceDump &d) {
    static const char *const classes[] = {"pass", "interactive", "default", "utility", "background"};
    static const char *const kinds[] = {"place", "leave", "ipi", "shadow"};
    for (uint32_t q = d.first, i = 0; q != d.end; ++q, ++i) {
        const bss::TraceRecord &r = d.record[i];
        printf("%u,%u,%u,%u,%s,%s,%s,%d,%d,%u,%#x,%u\n", d.cpu, q, r.timeUs, r.tid, kinds[unsigned(bss::kindOf(r))],
               classes[unsigned(bss::classOf(r)) % 5], bss::modeName(bss::modeOf(r)), bss::lastCpuOf(r),
               bss::chosenCpuOf(r), r.schedPri, r.flags, r.hookTicks);
    }
}

int trace(long cpu, long since) {
    static bss::TraceDump d;
    if (!readRing(uint32_t(cpu), uint32_t(since), d)) return 1;
    printf("# cpu=%u first=%u end=%u lost=%u\n%s", d.cpu, d.first, d.end, d.lost, TraceHeader);
    printRecords(d);
    return 0;
}

constexpr uint64_t TracePollNs = 200000000ull;   // 200 ms (5 Hz): lossless up to >20k records/s per CPU
uint64_t monotonicNs() {
    struct timespec ts {};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000000000ull + uint64_t(ts.tv_nsec);
}

// Drain every ring on a fixed 200 ms deadline cadence for `seconds` without cumulative drift; losses per CPU at end.
int traceAll(long seconds) {
    if (seconds < 0) return 1;
    static bss::TraceDump d;
    uint32_t next[bss::PolicyCPUs] = {}, lost[bss::PolicyCPUs] = {};
    bool started[bss::PolicyCPUs] = {};
    fputs(TraceHeader, stdout);
    const uint64_t start = monotonicNs();
    const uint64_t deadline = start + uint64_t(seconds) * 1000000000ull;
    for (;;) {
        const uint64_t tickStart = monotonicNs();
        for (uint32_t c = 0; c < bss::PolicyCPUs; ++c) {
            if (!readRing(c, next[c], d)) return 1;
            if (!started[c]) {   // the first read only sets the starting point
                started[c] = true;
                next[c] = d.end;
                continue;
            }
            lost[c] += d.lost;
            printRecords(d);
            next[c] = d.end;
        }
        const uint64_t now = monotonicNs();
        if (now >= deadline) break;
        const uint64_t nextWake = tickStart + TracePollNs < deadline ? tickStart + TracePollNs : deadline;
        if (nextWake > now) {
            const uint64_t rem = nextWake - now;
            struct timespec req {time_t(rem / 1000000000ull), long(rem % 1000000000ull)};
            nanosleep(&req, nullptr);
        }
    }
    for (uint32_t c = 0; c < bss::PolicyCPUs; ++c) printf("# cpu=%u lost=%u\n", c, lost[c]);
    return 0;
}

int traceShift(const char *word) {
    int old = -1, value = word ? int(strtol(word, nullptr, 10)) : 0;
    size_t size = sizeof(old);
    if (sysctlbyname("kern.bigsurf_sched.trace_shift", &old, &size, word ? &value : nullptr, word ? sizeof(value) : 0)) {
        perror("kern.bigsurf_sched.trace_shift");
        return 1;
    }
    if (word) printf("trace keeps 1 in %d (was 1 in %d)\n", 1 << value, 1 << old);
    else printf("trace keeps 1 in %d\n", 1 << old);
    return 0;
}

int guard(bool reset) {
    char text[256] = {};
    size_t size = sizeof(text) - 1;
    char word[] = "reset";
    if (sysctlbyname("kern.bigsurf_sched.guard", text, &size, reset ? word : nullptr, reset ? strlen(word) : 0)) {
        perror("kern.bigsurf_sched.guard");
        return 1;
    }
    printf("%s%s\n", text, reset ? "\nreset: clean:0 stored; the next boot may route H1" : "");
    return 0;
}

// sysctlbyname with a buffer, then the size probe; both must fail with EPERM (BigSurfPower Link.hpp).
int linkRead() {
    unsigned char b[64];
    bool refused = true;
    for (int probe = 0; probe < 2; ++probe) {
        size_t n = probe ? 0 : sizeof(b);
        const int r = sysctlbyname("kern.bigsurf_power.link", probe ? nullptr : b, &n, nullptr, 0);
        const int e = r ? errno : 0;
        printf("kern.bigsurf_power.link %s: rc %d errno %d (%s) len %zu\n", probe ? "size probe" : "with buffer", r, e,
               r ? strerror(e) : "-", n);
        refused = refused && r && e == EPERM;
    }
    printf("link-read: %s\n", refused ? "refused (EPERM)" : "NOT refused");
    return refused ? 0 : 1;
}

int rulesFile(const char *verb, const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); return 1; }
    std::string content;
    char buffer[4096];
    size_t n;
    while ((n = fread(buffer, 1, sizeof(buffer), f)) > 0) content.append(buffer, n);
    fclose(f);
    const char *slash = strrchr(path, '/');
    return ask(std::string("rules\t") + verb + "\t" + (slash ? slash + 1 : path), content) ? 1 : 0;
}
}  // namespace

int main(int argc, char **argv) {
    setvbuf(stdout, nullptr, _IOLBF, 0);
    if (argc == 3 && !strcmp(argv[1], "threads")) return threads(strtol(argv[2], nullptr, 10));
    if (argc == 4 && !strcmp(argv[1], "snapshot")) return snapshot(atof(argv[2]), atof(argv[3]));
    if (argc == 4 && !strcmp(argv[1], "energy")) return energy(atof(argv[2]), atof(argv[3]));
    if (argc == 2 && !strcmp(argv[1], "status")) {
        const int d = ask("status", "", false);
        const int k = kextStatus();
        return d || k ? 1 : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "mode")) return ask(std::string("mode\t") + argv[2], "") ? 1 : 0;
    if (argc == 5 && !strcmp(argv[1], "app") && !strcmp(argv[2], "set"))
        return ask(std::string("app\tset\t") + argv[3] + "\t" + argv[4], "") ? 1 : 0;
    if (argc == 3 && !strcmp(argv[1], "app") && !strcmp(argv[2], "list")) return ask("app\tlist", "") ? 1 : 0;
    if (argc == 3 && !strcmp(argv[1], "rules") && !strcmp(argv[2], "show")) return ask("rules\tshow", "") ? 1 : 0;
    if (argc == 4 && !strcmp(argv[1], "rules") && (!strcmp(argv[2], "apply") || !strcmp(argv[2], "try")))
        return rulesFile(argv[2], argv[3]);
    if (argc == 3 && !strcmp(argv[1], "enable")) return enable(argv[2]);
    if (argc == 2 && !strcmp(argv[1], "stats")) {
        const std::string t = bss::hookStatsText();
        fputs(t.c_str(), stdout);
        return t.compare(0, 17, "hook: unavailable") == 0 ? 1 : 0;
    }
    if (argc == 3 && !strcmp(argv[1], "trace-all")) return traceAll(strtol(argv[2], nullptr, 10));
    if ((argc == 2 || argc == 3) && !strcmp(argv[1], "trace-shift")) return traceShift(argc == 3 ? argv[2] : nullptr);
    if ((argc == 3 || argc == 4) && !strcmp(argv[1], "trace"))
        return trace(strtol(argv[2], nullptr, 10), argc == 4 ? strtol(argv[3], nullptr, 10) : 0);
    if (argc == 2 && !strcmp(argv[1], "guard")) return guard(false);
    if (argc == 2 && !strcmp(argv[1], "link-read")) return linkRead();
    if (argc == 3 && !strcmp(argv[1], "guard") && !strcmp(argv[2], "reset")) return guard(true);
    return usage();
}
