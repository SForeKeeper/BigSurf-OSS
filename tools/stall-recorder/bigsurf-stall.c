/*
 * bigsurf-stall (#502): passive stall recorder for everyday use. A LaunchDaemon (org.bigsurf.stall) runs it from boot
 * on; it generates no load and posts no input. Detection is stall_core.h; this file reads the system and writes.
 *
 * Every --poll-ms (50, on an absolute deadline: work and wake latency do not stretch the period) it reads, without
 * root where possible:
 *   input    IOHIDSystem "HIDIdleTime" (ns since the last HID event, any device, computed in the kernel at the read):
 *            the event lies in [tick before the read - idle, tick after - idle]; a reading whose window meets the
 *            previous one is the same event (stall_core.h sc_input_read).
 *   flips    sysctl -b debug.bigsurfxe_display_flip_heads (BigSurfXe, 64 bytes, #705: per slot 0..3, u32 committed
 *            flips, u32 failed, u64 newest committed flip's entry tick), so a gap closes at a flip on any display:
 *            with an external monitor in use the internal panel is idle (stall_core.h sc_heads). A BigSurfXe without
 *            it: sysctl -b debug.bigsurfxe_display_flip_last (40 bytes: u64 recorded, then the internal
 *            panel's newest flip: u64 entry tick, u32 seq, u32 total_us, u16 parts[8]). Only when a gap of
 *            --threshold-ms or more closes with more than one new flip (stall_core.h SC_LAST_DUMP), and for a
 *            capture, it reads sysctl -b debug.bigsurfxe_display_flips (BSXF v1: the internal panel's newest 8192
 *            flips in the same
 *            sample layout; header u64 recorded). A BigSurfXe without the last-flip sysctl gets the full dump once a
 *            second instead (`flips ... source=dump`); input is still read every poll. Our framebuffer has no
 *            hardware cursor, so a pointer move is drawn by a display transaction and reaches this ring as a flip.
 *            Detection starts at the panel's first flip (`recorded` above 0): an empty ring at boot is display
 *            bring-up, not a stall (stall_core.h, run Z7).
 *   console  st_uid of /dev/console (0 at the login window, the user after login).
 * When a gap opens it notes the display power state (IODisplayWrangler CurrentPowerState, 4 = on); a gap line also
 * gives the number of IODisplayConnect services (more than 1: an external display, whose flips only the heads reading
 * holds) and `slot`, the display whose flip closed it (0 the internal panel; always 0 without the heads sysctl).
 *
 * When an open gap reaches --threshold-ms with --min-inputs inputs spanning --span-ms, it captures once, at most
 * --captures times per run and --capture-gap-s apart during everyday recording. The first-launch observation
 * keeps the cap but captures consecutive qualifying gaps without the spacing delay. Capture files are under
 * <dir>/cap-<start>-<id>/ with ws.sample (`/usr/bin/sample`
 * of WindowServer for 1 s, started while the gap is open), xe-log.txt (sysctl debug.bigsurfxe_log, the Xe log ring)
 * and flips.bin (the flip dump read at the capture, the gap still open).
 *
 * Forced gap (#704 acceptance, operator only): `launchctl kill SIGUSR1 system/org.bigsurf.stall` (root) makes the
 * running recorder open a gap at the next poll with no gap open, keep it open through any flip until --threshold-ms,
 * take the capture above (real sample, Xe log ring and flip dump; outside the --captures budget and spacing), and
 * close it at the next flip. Its lines read `force id=`, `trigger ... forced=1`, `gap ... how=forced ended=<how>`;
 * the reducer lists it apart from everyday stalls.
 *
 * Output: <dir>/stall.log (rotated to stall.log.1 at --max-log-mb), one line per event, read by
 * `tools/frame-budget.py stalls <dir>`:
 *   BSSTALL v1 t=<epoch s> start pid= boot=<kern.bootsessionuuid> boottime=<epoch s> numer= denom= now=<tick>
 *           threshold_ms= poll_ms= min_inputs= span_ms= captures= run=<epoch s: cap-<run>-<id> names its captures>
 *   BSSTALL v1 t= flips state=available|unavailable|reset now= recorded= source=heads|last|dump
 *           (recorded: with heads, the sum of every slot's committed flips)
 *   BSSTALL v1 t= console now= uid=
 *   BSSTALL v1 t= force id= now=
 *   BSSTALL v1 t= trigger id= now= input= newest= inputs= capture=<dir name>|none(<why>) forced=0|1
 *   BSSTALL v1 t= gap id= input= newest= inputs= end=<tick> end_total_us= gap_ms= lost= triggered=0|1
 *           how=flip|reset|exit|lost|forced [ended=<how>] power= displays= slot=
 *           (gaps of --threshold-ms or more, captured)
 *   BSSTALL v1 t= tally now= polls= inputs= flip_reads= dump_reads= flip_errors= lost= resets= gaps= captures=
 *           forced= input_wide= input_iv=<1s/1-10s/10-60s/60s+> late_avg_ms= late_max_ms= late_max_at=<tick>
 *           late_max_work_ms= skipped=
 *           (every 300 s, at exit; flip_reads: readings of either sysctl that worked; dump_reads: full dumps read;
 *           input_wide: HID readings whose window was wider than 1 ms; input_iv: inputs by time since the previous
 *           one; late_*: wake after the poll deadline since the previous tally; late_max_at: the tick of that latest
 *           wake; late_max_work_ms: the poll before it, which counts in late when it overran the deadline; skipped:
 *           deadlines passed unpolled)
 * Ticks are mach_absolute_time of the boot named by `start`. t= and run= are wall-clock labels only: each boot starts
 * with the clock 8 h ahead and NTP steps it back about a minute in (run Z8), so the tally schedule and capture spacing
 * run on ticks, and t= goes back at the step.
 *
 * usage: bigsurf-stall [--dir D] [--threshold-ms N] [--poll-ms N] [--min-inputs N] [--span-ms N] [--captures N]
 *                      [--capture-gap-s N] [--max-log-mb N]
 * build: tools/stall-recorder/build.sh
 */
#include "stall_core.h"

#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <libproc.h>
#include <mach/mach_time.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

/* Match measured-boot's first-launch observation window. */
#define BOOT_OBSERVE_SECONDS 240
#define FLIP_HEADER 32u
#define FLIP_SAMPLE 32u
#define FLIP_MAX 8192u
#define FLIP_LAST 40u
#define FLIP_HEADS 64u   /* SC_SLOTS entries of 16 bytes */

enum { SRC_LAST = 1, SRC_DUMP = 2, SRC_HEADS = 3 };

static volatile sig_atomic_t g_stop, g_force;
static const char *g_dir = "/var/log/bigsurf-stall";
static FILE *g_log;
static long g_max_log = 8L << 20;
static mach_timebase_info_data_t g_tb;
static char g_start[512];   /* the start line's fields, written again at the top of a rotated log */

static int g_open_power = -1, g_gap_power = -1;   /* display power when the open (ending) gap opened */

/* Optional callback installed by bigsurf-field before invoking bigsurf_stall_main (#874).
 * NULL in standalone bigsurf-stall; called only when a gap or trigger event is emitted. */
typedef void (*bigsurf_stall_event_fn)(const sc_event *ev, double gap_ms, int power, uid_t console);
bigsurf_stall_event_fn bigsurf_stall_event_hook = NULL;

static bool observe_boot(void)
{
    char args[4096];
    size_t len = sizeof args;
    if (sysctlbyname("kern.bootargs", args, &len, NULL, 0) || !len || args[len - 1]) return false;
    char *save;
    for (char *arg = strtok_r(args, " \t", &save); arg; arg = strtok_r(NULL, " \t", &save))
        if (!strcmp(arg, "bigsurf-stall-observe-boot=1")) return true;
    return false;
}

static void on_signal(int sig) { (void)sig; g_stop = 1; }
static void on_force(int sig) { (void)sig; g_force = 1; }

static double wall(void)
{
    struct timeval tv; gettimeofday(&tv, NULL);
    return tv.tv_sec + tv.tv_usec / 1e6;
}

static uint64_t ns_to_ticks(uint64_t ns) { return ns * g_tb.denom / g_tb.numer; }
static double ticks_ms(uint64_t t) { return (double)t * g_tb.numer / g_tb.denom / 1e6; }
static double sticks_ms(int64_t t) { return (double)t * g_tb.numer / g_tb.denom / 1e6; }

static void open_log(void)
{
    char path[1024];
    snprintf(path, sizeof path, "%s/stall.log", g_dir);
    g_log = fopen(path, "a");
    if (!g_log) { fprintf(stderr, "bigsurf-stall: cannot open %s: %s\n", path, strerror(errno)); exit(1); }
    fchmod(fileno(g_log), 0644);
}

static void emit(const char *fmt, ...)
{
    if (ftell(g_log) > g_max_log) {
        char a[1024], b[1024];
        fclose(g_log);
        snprintf(a, sizeof a, "%s/stall.log", g_dir); snprintf(b, sizeof b, "%s/stall.log.1", g_dir);
        rename(a, b);
        open_log();
        if (g_start[0]) fprintf(g_log, "BSSTALL v1 t=%.3f %s rotated=1\n", wall(), g_start);
    }
    va_list ap; va_start(ap, fmt);
    fprintf(g_log, "BSSTALL v1 t=%.3f ", wall());
    vfprintf(g_log, fmt, ap);
    fputc('\n', g_log);
    fflush(g_log);
    va_end(ap);
}

static int64_t cf_int(CFTypeRef v)
{
    int64_t out = -1;
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) CFNumberGetValue((CFNumberRef)v, kCFNumberSInt64Type, &out);
    return out;
}

/* ns since the last HID event, or -1 */
static int64_t hid_idle_ns(io_service_t hid)
{
    if (!hid) return -1;
    CFTypeRef v = IORegistryEntryCreateCFProperty(hid, CFSTR("HIDIdleTime"), kCFAllocatorDefault, 0);
    int64_t ns = -1;
    if (v && CFGetTypeID(v) == CFDataGetTypeID() && CFDataGetLength((CFDataRef)v) == 8)
        memcpy(&ns, CFDataGetBytePtr((CFDataRef)v), 8);
    else ns = cf_int(v);
    if (v) CFRelease(v);
    return ns;
}

static int display_power(void)
{
    static io_service_t w;   /* looked up once: a gap opens at most once per poll */
    if (!w) w = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IODisplayWrangler"));
    if (!w) return -1;
    int state = -1;
    CFTypeRef pm = IORegistryEntryCreateCFProperty(w, CFSTR("IOPowerManagement"), kCFAllocatorDefault, 0);
    if (pm && CFGetTypeID(pm) == CFDictionaryGetTypeID())
        state = (int)cf_int(CFDictionaryGetValue((CFDictionaryRef)pm, CFSTR("CurrentPowerState")));
    if (pm) CFRelease(pm);
    return state;
}

static int display_count(void)
{
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IODisplayConnect"), &it) != KERN_SUCCESS)
        return -1;
    int n = 0;
    for (io_object_t o; (o = IOIteratorNext(it)); IOObjectRelease(o)) n++;
    IOObjectRelease(it);
    return n;
}

/* 0 and the samples, or an errno (ENOENT: no BigSurfXe; ENXIO: its bridge is not up yet) */
static int read_flips(uint8_t *buf, size_t cap, size_t *len, sc_flip *out, uint32_t *count, uint64_t *recorded)
{
    *len = cap;
    if (sysctlbyname("debug.bigsurfxe_display_flips", buf, len, NULL, 0)) return errno;
    if (*len < FLIP_HEADER || memcmp(buf, "BSXF", 4)) return EINVAL;
    uint32_t ver, hb, sb, n;
    memcpy(&ver, buf + 4, 4); memcpy(&hb, buf + 8, 4); memcpy(&sb, buf + 12, 4); memcpy(&n, buf + 16, 4);
    memcpy(recorded, buf + 24, 8);
    if (ver != 1 || sb < FLIP_SAMPLE || n > FLIP_MAX || hb + (uint64_t)sb * n > *len) return EINVAL;
    for (uint32_t i = 0; i < n; i++) {
        const uint8_t *s = buf + hb + (size_t)sb * i;
        memcpy(&out[i].tick, s, 8); memcpy(&out[i].total_us, s + 12, 4);
    }
    *count = n;
    return 0;
}

/* 0 and the reading, or an errno (ENOENT: no BigSurfXe, or one without this sysctl; ENXIO: its bridge is not up yet) */
static int read_last(uint64_t *recorded, sc_flip *last)
{
    uint8_t b[FLIP_LAST];
    size_t len = sizeof b;
    if (sysctlbyname("debug.bigsurfxe_display_flip_last", b, &len, NULL, 0)) return errno;
    if (len != FLIP_LAST) return EINVAL;
    memcpy(recorded, b, 8); memcpy(&last->tick, b + 8, 8); memcpy(&last->total_us, b + 20, 4);
    return 0;
}

/* 0 and every slot's reading, or an errno (ENOENT: no BigSurfXe, or one without this sysctl; ENXIO: bridge not up) */
static int read_heads(sc_head *h, uint64_t *recorded)
{
    uint8_t b[FLIP_HEADS];
    size_t len = sizeof b;
    if (sysctlbyname("debug.bigsurfxe_display_flip_heads", b, &len, NULL, 0)) return errno;
    if (len != FLIP_HEADS) return EINVAL;
    *recorded = 0;
    for (uint32_t i = 0; i < SC_SLOTS; i++) {
        memcpy(&h[i].count, b + 16 * i, 4); memcpy(&h[i].failed, b + 16 * i + 4, 4);
        memcpy(&h[i].last_tick, b + 16 * i + 8, 8);
        *recorded += h[i].count;
    }
    return 0;
}

static const char *source_name(int source)
{
    return source == SRC_DUMP ? "dump" : source == SRC_HEADS ? "heads" : "last";
}

static pid_t find_pid(const char *name)
{
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) return 0;
    pid_t *pids = calloc((size_t)n + 32, sizeof *pids);
    if (!pids) return 0;
    n = proc_listallpids(pids, (int)(((size_t)n + 32) * sizeof *pids));
    pid_t found = 0;
    for (int i = 0; i < n && !found; i++) {
        char nm[2 * MAXCOMLEN + 1] = "";
        if (proc_name(pids[i], nm, sizeof nm) > 0 && !strcmp(nm, name)) found = pids[i];
    }
    free(pids);
    return found;
}

static int write_file(const char *path, const void *data, size_t len)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) return -1;
    ssize_t w = write(fd, data, len);
    close(fd);
    return w == (ssize_t)len ? 0 : -1;
}

/* the capture directory's name, or "" when nothing could be written */
static void capture(char *name, size_t cap, long start, uint32_t id, const uint8_t *flips, size_t flips_len)
{
    char dir[1024], path[1100];
    snprintf(name, cap, "cap-%ld-%u", start, id);
    snprintf(dir, sizeof dir, "%s/%s", g_dir, name);
    if (mkdir(dir, 0755) && errno != EEXIST) { snprintf(name, cap, "none(mkdir-%d)", errno); return; }
    pid_t ws = find_pid("WindowServer");
    if (ws > 0) {
        char pid[16];
        snprintf(pid, sizeof pid, "%d", ws);
        snprintf(path, sizeof path, "%s/ws.sample", dir);
        char *argv[] = {"/usr/bin/sample", pid, "1", "-mayDie", "-file", path, NULL};
        posix_spawn_file_actions_t fa;
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
        posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
        pid_t child;
        if (posix_spawn(&child, argv[0], &fa, NULL, argv, environ)) {
            snprintf(path, sizeof path, "%s/ws.sample.failed", dir); write_file(path, "spawn\n", 6);
        }
        posix_spawn_file_actions_destroy(&fa);
    }
    size_t len = 0;
    if (!sysctlbyname("debug.bigsurfxe_log", NULL, &len, NULL, 0) && len) {
        len += 4096;
        char *ring = malloc(len);
        if (ring && !sysctlbyname("debug.bigsurfxe_log", ring, &len, NULL, 0)) {
            snprintf(path, sizeof path, "%s/xe-log.txt", dir); write_file(path, ring, strnlen(ring, len));
        }
        free(ring);
    }
    if (flips_len) { snprintf(path, sizeof path, "%s/flips.bin", dir); write_file(path, flips, flips_len); }
}

static const char *how(int end)
{
    return end == SC_END_FLIP ? "flip" : end == SC_END_RESET ? "reset" : end == SC_END_EXIT ? "exit" : "lost";
}

/* power: the display wrangler's state when the gap opened; displays: IODisplayConnect services now */
static void emit_gap(const sc_event *e, int power)
{
    emit("gap id=%u input=%llu newest=%llu inputs=%u end=%llu end_total_us=%u gap_ms=%.3f lost=%llu triggered=%d how=%s%s "
         "power=%d displays=%d slot=%u", e->id, (unsigned long long)e->first_input, (unsigned long long)e->newest_input,
         e->inputs, (unsigned long long)e->end_tick, e->end_total_us, sticks_ms(sc_delta(e->end_tick, e->first_input)),
         (unsigned long long)e->lost, e->triggered ? 1 : 0, e->forced ? "forced ended=" : "", how(e->end), power,
         display_count(), e->slot);
}

static void tally(uint64_t now, uint64_t polls, uint64_t flip_reads, uint64_t dump_reads, uint64_t flip_errors,
                  const sc_state *st, uint64_t gaps, uint64_t captures, uint64_t forced, uint64_t late_sum,
                  uint64_t late_max, uint64_t late_max_at, uint64_t late_max_work, uint64_t late_n, uint64_t skipped,
                  const char *tail)
{
    emit("tally now=%llu polls=%llu inputs=%llu flip_reads=%llu dump_reads=%llu flip_errors=%llu lost=%llu resets=%llu "
         "gaps=%llu captures=%llu forced=%llu input_wide=%llu input_iv=%llu/%llu/%llu/%llu late_avg_ms=%.3f "
         "late_max_ms=%.3f late_max_at=%llu late_max_work_ms=%.3f skipped=%llu%s", (unsigned long long)now, polls, st->input_count, flip_reads, dump_reads,
         flip_errors, st->total_lost, st->resets, gaps, captures, forced, st->input_wide, st->input_iv[0],
         st->input_iv[1], st->input_iv[2], st->input_iv[3], late_n ? ticks_ms(late_sum) / late_n : 0.0,
         ticks_ms(late_max), (unsigned long long)late_max_at, ticks_ms(late_max_work), skipped, tail);
}

static long arg_num(int argc, char **argv, int *i)
{
    if (*i + 1 >= argc) { fprintf(stderr, "bigsurf-stall: %s needs a value\n", argv[*i]); exit(2); }
    char *end; long v = strtol(argv[++*i], &end, 10);
    if (*end || v < 0) { fprintf(stderr, "bigsurf-stall: bad value %s\n", argv[*i]); exit(2); }
    return v;
}

int main(int argc, char **argv)
{
    long threshold_ms = 500, poll_ms = 50, min_inputs = 2, span_ms = 100, captures = 16, capture_gap_s = 30;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--dir") && i + 1 < argc) g_dir = argv[++i];
        else if (!strcmp(argv[i], "--threshold-ms")) threshold_ms = arg_num(argc, argv, &i);
        else if (!strcmp(argv[i], "--poll-ms")) poll_ms = arg_num(argc, argv, &i);
        else if (!strcmp(argv[i], "--min-inputs")) min_inputs = arg_num(argc, argv, &i);
        else if (!strcmp(argv[i], "--span-ms")) span_ms = arg_num(argc, argv, &i);
        else if (!strcmp(argv[i], "--captures")) captures = arg_num(argc, argv, &i);
        else if (!strcmp(argv[i], "--capture-gap-s")) capture_gap_s = arg_num(argc, argv, &i);
        else if (!strcmp(argv[i], "--max-log-mb")) g_max_log = arg_num(argc, argv, &i) << 20;
        else { fprintf(stderr, "usage: bigsurf-stall [--dir D] [--threshold-ms N] [--poll-ms N] [--min-inputs N] "
                               "[--span-ms N] [--captures N] [--capture-gap-s N] [--max-log-mb N]\n"); return 2; }
    }
    if (!threshold_ms || !poll_ms) { fprintf(stderr, "bigsurf-stall: threshold and poll must be positive\n"); return 2; }
    mach_timebase_info(&g_tb);
    mkdir(g_dir, 0755);
    chmod(g_dir, 0755);
    umask(022);
    open_log();
    signal(SIGTERM, on_signal); signal(SIGINT, on_signal); signal(SIGHUP, on_signal);
    struct sigaction sa = {0};
    sa.sa_handler = on_force;
    sigaction(SIGUSR1, &sa, NULL);

    char boot[64] = "?"; size_t bl = sizeof boot;
    sysctlbyname("kern.bootsessionuuid", boot, &bl, NULL, 0);
    struct timeval bt = {0}; size_t btl = sizeof bt;
    sysctlbyname("kern.boottime", &bt, &btl, NULL, 0);
    const uint64_t observe_until = observe_boot() ? ns_to_ticks(BOOT_OBSERVE_SECONDS * 1000000000ull) : 0;
    const long start = (long)wall();
    snprintf(g_start, sizeof g_start, "start pid=%d boot=%s boottime=%ld numer=%u denom=%u now=%llu threshold_ms=%ld "
             "poll_ms=%ld min_inputs=%ld span_ms=%ld captures=%ld run=%ld observe_until=%llu", getpid(), boot, (long)bt.tv_sec,
             g_tb.numer, g_tb.denom, (unsigned long long)mach_absolute_time(), threshold_ms, poll_ms, min_inputs, span_ms,
             captures, start, (unsigned long long)observe_until);
    emit("%s", g_start);

    sc_state st;
    sc_init(&st, ns_to_ticks((uint64_t)threshold_ms * 1000000), ns_to_ticks(1000000), (unsigned)min_inputs,
            ns_to_ticks((uint64_t)span_ms * 1000000));
    st.second = ns_to_ticks(1000000000ull);
    const size_t cap = FLIP_HEADER + (size_t)FLIP_SAMPLE * FLIP_MAX;
    uint8_t *buf = malloc(cap);
    sc_flip *flips = calloc(FLIP_MAX, sizeof *flips);
    if (!buf || !flips) return 1;
    io_service_t hid = 0;
    int hid_state = -1;
    bool observing = observe_until > mach_absolute_time();
    int flip_state = -1, flip_source = 0;   /* state: -1 unknown, 0 unavailable, 1 available */
    const uint64_t dump_every = ns_to_ticks(1000000000ull);   /* the full dump's poll without the last-flip sysctl */
    uint64_t last_dump_try = 0, dump_reads = 0;
    uid_t console = (uid_t)-1;
    uint64_t polls = 0, flip_reads = 0, flip_errors = 0, gaps = 0, n_captures = 0, n_forced = 0;
    uint64_t resets_logged = 0;
    const uint64_t period = ns_to_ticks((uint64_t)poll_ms * 1000000);
    uint64_t deadline = mach_absolute_time(), late_sum = 0, late_max = 0, late_n = 0, skipped = 0;
    uint64_t late_max_at = 0, late_max_work = 0;
    /* schedules run on the tick clock (sc_elapsed); wall() is only the t= label */
    const uint64_t tally_every = ns_to_ticks(300000000000ull);
    const uint64_t observe_tally_every = ns_to_ticks(5000000000ull);
    const uint64_t capture_every = ns_to_ticks((uint64_t)capture_gap_s * 1000000000ull);
    uint64_t last_capture = 0, last_tally = mach_absolute_time();
    size_t flips_len = 0;
    sc_event ev;

    while (!g_stop) {
        polls++;
        if (!hid) hid = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("IOHIDSystem"));
        const uint64_t before = mach_absolute_time();
        const int64_t idle = hid_idle_ns(hid);
        uint64_t now = mach_absolute_time();
        if (observing && (idle >= 0) != hid_state) {
            hid_state = idle >= 0;
            emit("hid now=%llu available=%d", (unsigned long long)now, hid_state);
        }
        if (idle >= 0) {
            const uint64_t ago = ns_to_ticks((uint64_t)idle);
            const bool was_pending = st.pending;
            const bool new_input = sc_input_idle(&st, before, now, ago);
            if (observing && new_input)
                emit("hid_input now=%llu lo=%llu hi=%llu flip_seeded=%d", (unsigned long long)now,
                     (unsigned long long)st.input_lo, (unsigned long long)st.input_hi, st.have_flips && flip_state == 1);
            if (st.pending && !was_pending) g_open_power = display_power();
        }
        if (g_force && sc_force(&st, now)) {
            g_force = 0;
            g_open_power = display_power();
            emit("force id=%u now=%llu", st.id, (unsigned long long)now);
        }
        uint32_t count = 0; uint64_t recorded = 0;
        sc_flip last = {0, 0};
        sc_head heads[SC_SLOTS];
        int source = SRC_HEADS;
        bool polled = true;
        int err = read_heads(heads, &recorded);
        if (err == ENOENT) {   /* a BigSurfXe older than the heads sysctl: the internal panel's newest flip */
            source = SRC_LAST;
            err = read_last(&recorded, &last);
        }
        if (err == ENOENT) {   /* no BigSurfXe, or one older than the last-flip sysctl: the full dump once a second */
            source = SRC_DUMP;
            if (!last_dump_try || now - last_dump_try >= dump_every) {
                last_dump_try = now;
                err = read_flips(buf, cap, &flips_len, flips, &count, &recorded);
                if (!err) dump_reads++;
            } else polled = false;
        }
        if (polled) {
            if (err) flip_errors++;
            else flip_reads++;
            const int now_state = err ? 0 : 1;
            if (now_state != flip_state || (!err && source != flip_source)) {
                emit("flips state=%s now=%llu recorded=%llu err=%d source=%s", now_state ? "available" : "unavailable",
                     (unsigned long long)now, (unsigned long long)recorded, err, source_name(source));
                flip_state = now_state;
                if (!err) flip_source = source;
            }
        }
        if (polled && !err) {
            const bool was_pending = st.pending;
            const uint32_t was_id = st.id;
            g_gap_power = g_open_power;
            int r;
            if (source == SRC_DUMP) r = sc_flips(&st, flips, count, recorded, &ev);
            else if (source == SRC_HEADS) {
                if ((r = sc_heads(&st, heads, &ev)) == SC_LAST_DUMP) {
                    uint64_t dumped = 0;
                    if (!read_flips(buf, cap, &flips_len, flips, &count, &dumped)) {
                        dump_reads++;
                        r = sc_heads_dump(&st, heads, flips, count, &ev);
                    } else {
                        flip_errors++;
                        r = sc_heads_dump(&st, heads, NULL, 0, &ev);
                    }
                }
            } else if ((r = sc_last(&st, recorded, last, &ev)) == SC_LAST_DUMP) {
                uint64_t dumped = 0;
                if (!read_flips(buf, cap, &flips_len, flips, &count, &dumped)) {
                    dump_reads++;
                    r = sc_flips(&st, flips, count, dumped, &ev);
                } else {
                    flip_errors++;
                    r = sc_last_only(&st, recorded, last, &ev);
                }
            }
            if (r) {
                emit_gap(&ev, g_gap_power);
                gaps++;
                if (bigsurf_stall_event_hook)
                    bigsurf_stall_event_hook(&ev, sticks_ms(sc_delta(ev.end_tick, ev.first_input)),
                                             g_gap_power, console);
            }
            if (st.resets != resets_logged) {
                emit("flips state=reset now=%llu recorded=%llu", (unsigned long long)now, (unsigned long long)st.recorded);
                resets_logged = st.resets;
            }
            if (st.pending && (!was_pending || st.id != was_id)) g_open_power = display_power();
        }
        now = mach_absolute_time();
        /* on the 1 s dump the gap is only as current as the last dump: check the trigger when one was read */
        if ((source != SRC_DUMP || polled) && sc_tick(&st, now, &ev)) {
            char name[96];
            /* a forced gap is the operator's check of this path: outside the everyday budget and spacing */
            if (!ev.forced && (long)n_captures >= captures) snprintf(name, sizeof name, "none(budget)");
            else if (!ev.forced && !observing && n_captures && !sc_elapsed(last_capture, now, capture_every))
                snprintf(name, sizeof name, "none(spacing)");
            else {
                uint32_t cn = 0; uint64_t cr = 0;
                if (read_flips(buf, cap, &flips_len, flips, &cn, &cr)) flips_len = 0;
                else dump_reads++;
                capture(name, sizeof name, start, ev.id, buf, flips_len);
                if (ev.forced) n_forced++;
                else { n_captures++; last_capture = now; }
            }
            emit("trigger id=%u now=%llu input=%llu newest=%llu inputs=%u capture=%s forced=%d", ev.id,
                 (unsigned long long)now, (unsigned long long)ev.first_input, (unsigned long long)ev.newest_input,
                 ev.inputs, name, ev.forced ? 1 : 0);
            if (bigsurf_stall_event_hook)
                bigsurf_stall_event_hook(&ev, sticks_ms(sc_delta(now, ev.first_input)), g_open_power, console);
        }
        struct stat cs;
        if (!stat("/dev/console", &cs) && cs.st_uid != console) {
            console = cs.st_uid;
            emit("console now=%llu uid=%u", (unsigned long long)now, (unsigned)console);
        }
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        const bool observe_end = observing && now >= observe_until;
        if (observe_end || sc_elapsed(last_tally, now, observing ? observe_tally_every : tally_every)) {
            tally(now, polls, flip_reads, dump_reads, flip_errors, &st, gaps, n_captures, n_forced, late_sum, late_max,
                  late_max_at, late_max_work, late_n, skipped, observe_end ? " observe_end=1" : "");
            if (observe_end) observing = false;
            late_sum = late_max = late_max_at = late_max_work = late_n = skipped = 0;
            last_tally = now;
        }
        /* the next deadline on the period's grid; deadlines already passed are skipped, not polled in a burst */
        deadline += period;
        const uint64_t t = mach_absolute_time();
        if (t >= deadline + period) {
            const uint64_t behind = (t - deadline) / period;
            skipped += behind; deadline += behind * period;
        }
        if (t < deadline) mach_wait_until(deadline);
        const uint64_t woke = mach_absolute_time();
        const uint64_t late = woke > deadline ? woke - deadline : 0;
        late_sum += late; late_n++;
        if (late > late_max) { late_max = late; late_max_at = woke; late_max_work = t - before; }
    }
    const uint64_t now = mach_absolute_time();
    if (sc_finish(&st, now, &ev)) { emit_gap(&ev, g_open_power); gaps++; }
    tally(now, polls, flip_reads, dump_reads, flip_errors, &st, gaps, n_captures, n_forced, late_sum, late_max, late_max_at,
          late_max_work, late_n, skipped, " exit=1");
    return 0;
}
