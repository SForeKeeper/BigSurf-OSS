/*
 * bsurf-stat (#39, #123): the Surface's live numbers in one Terminal table, from what our drivers publish today.
 * No window, no root, no daemon. Every number that is not published prints "n/a (<what is missing>)".
 *
 * Sources, all read-only and readable without root:
 *   CPU       IORegistry root "BigSurfPowerCPU<n>" (core type, HWP capabilities and request read back after the write;
 *             published once at start), "BigSurfPowerSample<n>" (cumulative IA32_APERF/IA32_MPERF/TSC and the kernel's
 *             mach time of the read), "BigSurfPowerThermal<n>" (IA32_THERM_STATUS), "BigSurfPowerPackage"
 *             (IA32_PACKAGE_THERM_STATUS, RAPL package power over the kernel's last sample interval). The last three
 *             need the boot-args -bsp-telemetry and bsp-policy=...,sample=<ms> (kexts/BigSurfPower/README.md).
 *             busy MHz = base MHz x dAPERF/dMPERF (turbostat Bzy_MHz), C0 % = dMPERF/dTSC, both over the tool's
 *             interval when the kernel sampled twice inside it, else over the kernel's last interval.
 *             HWP levels -> MHz as Linux intel_pstate on Lunar Lake: P x 86957 kHz, E x 100000 kHz (tools/cpu-clock.py).
 *             load %: Mach host_processor_info ticks (what Activity Monitor and Stats show), always available.
 *   GPU       sysctl debug.bigsurfxe_gpu_power (BigSurfXe): per GT act/min/max MHz and the RC6/MC6 residency counter
 *             (1.28 us units); busy % = 100 - RC6 share of the interval. GPU memory: the IOAccelerator's
 *             PerformanceStatistics (IOAcceleratorFamily2) inUseSysMemoryBytes, gartUsedBytes, gartSizeBytes.
 *   displays  IOFramebuffer services: BigSurfPanelTiming (clock Hz, hactive, htotal, hss, hse, vactive, vtotal, ...)
 *             or IOFBCurrentPixelClock / IOFBCurrentPixelCount. Internal panel flips: sysctl -b
 *             debug.bigsurfxe_display_flips (BigSurfXe ring of the newest 8192 committed flips of xe slot 0: mach tick
 *             at the flip's entry, flip count, commit us). Flip intervals are counted in refresh periods.
 *             Frames on time / late need the accelerator's present counters (STATS.md S6); today: n/a.
 *   WindowServer  proc_pidinfo(PROC_PIDTASKINFO) CPU time per second and per flip.
 *   battery   the IOPMPowerSource service (SAMPowerSource on the Surface: SAM polls about every 30 s).
 *   SAM       SAMTelemetry "Telemetry": fan RPM and the EC's thermal sensors.
 *   SMC       AppleSMC user client (selector 2, read key info 9, read bytes 5), the same calls Stats makes:
 *             CPU/GPU temperature, power and fan keys. Empty until a VirtualSMC plugin publishes them (STATS.md S2).
 *
 * usage: bsurf-stat [--once] [--json] [--interval S] [--count N]
 *        bsurf-stat --replay DIR [--at UP] [--once] [--json] [--interval S] [--panel-hz HZ]
 *   --replay decodes captures instead of the live system. DIR may hold (first name found is used):
 *     power.txt | cpuclk/power.txt          tools/workload-run/cpuclk.sh or host-polled ioreg root lines in
 *                                           "== poll"/"== state" blocks); one snapshot per block
 *     flips.bin | a1mid/flips-end.bin       sysctl -b debug.bigsurfxe_display_flips
 *     vblanks.bin | a1mid/vblanks-workload-rate.bin   sysctl -b debug.bigsurfxe_display_vblanks (refresh period)
 *     gpu-power.txt                         sysctl debug.bigsurfxe_gpu_power
 *     ioreg-l.txt | xdr/ioreg-l.txt          ioreg -l -w0 (framebuffers, accelerator, SAM, battery)
 *   Windows of --interval seconds start at the first snapshot (or at uptime --at); --once prints one window.
 * Exit 0, or 2 on usage errors. build: tools/bsurf-stat/build.sh
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <libproc.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <math.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/sysctl.h>
#include <unistd.h>

#define MAXCPU 16
#define MAXFB 4
#define MAXGT 2
#define MAXSMC 40
#define MAXSAMT 16

/* ---------------------------------------------------------------- text helpers */

/* value of " key=" (or key= at the start) in a BigSurfPower property text */
static int fld(const char *s, const char *key, uint64_t *v, int base)
{
    size_t n = strlen(key);
    for (const char *p = s; p && (p = strstr(p, key)); p += n) {
        if ((p == s || p[-1] == ' ' || p[-1] == '\t' || p[-1] == '\n') && p[n] == '=') {
            char *end;
            unsigned long long x = strtoull(p + n + 1, &end, base);
            if (end == p + n + 1) return 0;
            *v = x;
            return 1;
        }
    }
    return 0;
}

static int fldi(const char *s, const char *key, long *v)
{
    size_t n = strlen(key);
    for (const char *p = s; p && (p = strstr(p, key)); p += n) {
        if ((p == s || p[-1] == ' ' || p[-1] == '\n') && p[n] == '=') {
            char *end;
            long x = strtol(p + n + 1, &end, 10);
            if (end == p + n + 1) return 0;
            *v = x;
            return 1;
        }
    }
    return 0;
}

static char *readfile(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    size_t cap = 1 << 16, n = 0;
    char *b = malloc(cap + 1);
    size_t r;
    while (b && (r = fread(b + n, 1, cap - n, f)) > 0) {
        n += r;
        if (n == cap) { cap *= 2; char *nb = realloc(b, cap + 1); if (!nb) { free(b); b = NULL; break; } b = nb; }
    }
    fclose(f);
    if (!b) return NULL;
    b[n] = 0;
    if (len) *len = n;
    return b;
}

/* ---------------------------------------------------------------- snapshot */

typedef struct {
    int info; unsigned type; int applied; uint64_t readback, caps;   /* BigSurfPowerCPU */
    int sample; uint64_t a, m, t, tns, da, dm, dt; int dvalid; unsigned gen, apic, base;   /* BigSurfPowerSample */
    int temp_valid; long temp;                                      /* BigSurfPowerThermal */
} Cpu;

typedef struct { int valid; int media; int slpc; unsigned act, min, max, rp0, rpelive; uint64_t res; int c6; } Gt;

typedef struct {
    char cls[64]; int has_timing; double clock; long ha, ht, va, vt; uint64_t pclk, pcnt; int head; long slot;
} Fb;

typedef struct { char key[5]; double v; char type[5]; } SmcVal;

typedef struct {
    double t_ns;          /* snapshot time on the kernel's mach clock, ns */
    int replay;
    int ncpu; Cpu cpu[MAXCPU]; int power_present; int telemetry;
    int pkg; long pkg_c; int pkg_pvalid; uint64_t pkg_mw;
    int load; unsigned long long ticks[MAXCPU][CPU_STATE_MAX]; int nload;
    int gpu; char gpu_na[96]; long gpu_level; Gt gt[MAXGT]; double gpu_t; /* ns of the reading, 0 unknown */
    int accel; uint64_t inuse, gart_used, gart_size; long util; int has_util;
    unsigned char *flips; size_t flips_len;
    int nfb; Fb fb[MAXFB]; int fb_searched;
    int ws; double ws_cpu_ns;
    int batt; long volt, amp, cur, max; int charging, external, has_cur;
    int sam; long fan; int fan_valid; int nsamt; long samt[MAXSAMT]; char samtl[MAXSAMT][24];
    int smc; char smc_na[64]; int nsmc; SmcVal smcv[MAXSMC];
} Snap;

static double g_tb = 1.0;   /* mach ticks -> ns */
static double g_period_ns;  /* internal panel refresh period, 0 unknown */
static int g_json;

static void parse_power_line(Snap *s, const char *key, const char *val)
{
    long n;
    if (!strncmp(key, "BigSurfPowerSample", 18)) {
        n = atol(key + 18); if (n < 0 || n >= MAXCPU) return;
        Cpu *c = &s->cpu[n]; uint64_t rv = 0, tv = 0, x;
        fld(val, "raw_valid", &rv, 10); fld(val, "topology_valid", &tv, 10);
        if (rv == 1 && tv == 1 && fld(val, "aperf", &c->a, 10) && fld(val, "mperf", &c->m, 10) &&
            fld(val, "tsc", &c->t, 10) && fld(val, "time_ns", &c->tns, 10)) {
            c->sample = 1;
            if (fld(val, "generation", &x, 10)) c->gen = (unsigned)x;
            if (fld(val, "apic", &x, 10)) c->apic = (unsigned)x;
            if (fld(val, "base_mhz", &x, 10)) c->base = (unsigned)x;
            uint64_t iv = 0;
            c->dvalid = fld(val, "interval_valid", &iv, 10) && iv == 1 && fld(val, "delta_aperf", &c->da, 10) &&
                        fld(val, "delta_mperf", &c->dm, 10) && fld(val, "delta_tsc", &c->dt, 10);
            if ((int)n + 1 > s->ncpu) s->ncpu = (int)n + 1;
            s->telemetry = 1;
        }
    } else if (!strncmp(key, "BigSurfPowerThermal", 19)) {
        n = atol(key + 19); if (n < 0 || n >= MAXCPU) return;
        uint64_t v = 0; long t;
        if (fld(val, "valid", &v, 10) && v == 1 && fldi(val, "celsius", &t)) { s->cpu[n].temp_valid = 1; s->cpu[n].temp = t; }
    } else if (!strcmp(key, "BigSurfPowerPackage")) {
        uint64_t v = 0, pv = 0; long t;
        if (fld(val, "valid", &v, 10) && v == 1 && fldi(val, "celsius", &t)) { s->pkg = 1; s->pkg_c = t; }
        if (fld(val, "power_valid", &pv, 10) && pv == 1 && fld(val, "package_mw", &s->pkg_mw, 10)) s->pkg_pvalid = 1;
        s->telemetry = 1;
    } else if (!strncmp(key, "BigSurfPowerCPU", 15) && key[15] >= '0' && key[15] <= '9' && !strstr(key, "CST")) {
        n = atol(key + 15); if (n < 0 || n >= MAXCPU) return;
        Cpu *c = &s->cpu[n]; uint64_t x = 0;
        if (fld(val, "type", &x, 16)) { c->info = 1; c->type = (unsigned)x; }
        if (fld(val, "applied", &x, 10)) c->applied = x == 1;
        fld(val, "readback", &c->readback, 16); fld(val, "caps", &c->caps, 16);
        if ((int)n + 1 > s->ncpu) s->ncpu = (int)n + 1;
    } else if (!strcmp(key, "BigSurfPower")) {
        s->power_present = 1;
    }
}

static void parse_gpu_power(Snap *s, const char *text)
{
    s->gpu = 1;
    fldi(text, "level", &s->gpu_level);
    const char *p = text;
    while ((p = strstr(p, "\ngt="))) {
        p++;
        long gt = atol(p + 3);
        const char *eol = strchr(p, '\n');
        char line[512]; size_t n = eol ? (size_t)(eol - p) : strlen(p);
        if (n >= sizeof line) n = sizeof line - 1;
        memcpy(line, p, n); line[n] = 0;
        if (gt < 0 || gt >= MAXGT || strstr(line, "err=")) continue;
        Gt *g = &s->gt[gt]; uint64_t v = 0;
        g->valid = 1;
        if (fld(line, "media", &v, 10)) g->media = v == 1;
        if (fld(line, "slpc", &v, 10)) g->slpc = v == 1;
        if (fld(line, "act", &v, 10)) g->act = (unsigned)v;
        if (fld(line, "min", &v, 10)) g->min = (unsigned)v;
        if (fld(line, "max", &v, 10)) g->max = (unsigned)v;
        if (fld(line, "rp0", &v, 10)) g->rp0 = (unsigned)v;
        if (fld(line, "rpe-live", &v, 10)) g->rpelive = (unsigned)v;
        if (!fld(line, "rc6", &g->res, 10)) fld(line, "mc6", &g->res, 10);
        g->c6 = strstr(line, " c=c6") != NULL;
    }
    if (!s->gt[0].valid) snprintf(s->gpu_na, sizeof s->gpu_na, "no GT lines in debug.bigsurfxe_gpu_power");
}

/* ---------------------------------------------------------------- live readers */

static char *cfstr(CFTypeRef v)
{
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return NULL;
    CFIndex n = CFStringGetMaximumSizeForEncoding(CFStringGetLength(v), kCFStringEncodingUTF8) + 1;
    char *b = malloc((size_t)n);
    if (b && !CFStringGetCString(v, b, n, kCFStringEncodingUTF8)) { free(b); b = NULL; }
    return b;
}

static int cfnum(CFDictionaryRef d, const char *key, long long *out)
{
    if (!d) return 0;
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = CFDictionaryGetValue(d, k);
    CFRelease(k);
    if (v && CFGetTypeID(v) == CFNumberGetTypeID()) return CFNumberGetValue(v, kCFNumberSInt64Type, out);
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) { *out = CFBooleanGetValue(v); return 1; }
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) {
        char *s = cfstr(v); if (!s) return 0;
        char *end; *out = strtoll(s, &end, 10); int ok = end != s; free(s); return ok;
    }
    return 0;
}

static CFTypeRef regprop(io_registry_entry_t e, const char *key)
{
    CFStringRef k = CFStringCreateWithCString(NULL, key, kCFStringEncodingUTF8);
    CFTypeRef v = IORegistryEntryCreateCFProperty(e, k, NULL, 0);
    CFRelease(k);
    return v;
}

static void live_power(Snap *s)
{
    io_registry_entry_t root = IORegistryGetRootEntry(kIOMainPortDefault);
    if (!root) return;
    static const char *const kinds[] = {"BigSurfPowerCPU", "BigSurfPowerSample", "BigSurfPowerThermal"};
    char key[48];
    CFTypeRef v = regprop(root, "BigSurfPower");
    if (v) { s->power_present = 1; CFRelease(v); }
    for (int i = 0; i < MAXCPU; i++)
        for (unsigned k = 0; k < 3; k++) {
            snprintf(key, sizeof key, "%s%d", kinds[k], i);
            CFTypeRef p = regprop(root, key);
            char *t = cfstr(p);
            if (t) { parse_power_line(s, key, t); free(t); }
            if (p) CFRelease(p);
            if (!p && k == 0) break;   /* no such CPU */
        }
    CFTypeRef p = regprop(root, "BigSurfPowerPackage");
    char *t = cfstr(p);
    if (t) { parse_power_line(s, "BigSurfPowerPackage", t); free(t); }
    if (p) CFRelease(p);
    IOObjectRelease(root);
}

static void live_load(Snap *s)
{
    natural_t n = 0; processor_info_array_t info; mach_msg_type_number_t cnt;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, &n, &info, &cnt) != KERN_SUCCESS) return;
    s->load = 1; s->nload = (int)(n < MAXCPU ? n : MAXCPU);
    for (int i = 0; i < s->nload; i++)
        for (int j = 0; j < CPU_STATE_MAX; j++) s->ticks[i][j] = (unsigned)info[i * CPU_STATE_MAX + j];
    vm_deallocate(mach_task_self(), (vm_address_t)info, cnt * sizeof(int));
}

static void live_gpu(Snap *s)
{
    char buf[1024]; size_t len = sizeof buf - 1;
    if (sysctlbyname("debug.bigsurfxe_gpu_power", buf, &len, NULL, 0) != 0) {
        snprintf(s->gpu_na, sizeof s->gpu_na, "no sysctl debug.bigsurfxe_gpu_power (BigSurfXe not running)");
        return;
    }
    buf[len] = 0;
    parse_gpu_power(s, buf);
    s->gpu_t = (double)mach_absolute_time() * g_tb;
}

static void live_flips(Snap *s)
{
    size_t len = 0;
    if (sysctlbyname("debug.bigsurfxe_display_flips", NULL, &len, NULL, 0) != 0 || len < 32) return;
    unsigned char *b = malloc(len);
    if (!b) return;
    if (sysctlbyname("debug.bigsurfxe_display_flips", b, &len, NULL, 0) != 0) { free(b); return; }
    s->flips = b; s->flips_len = len;
}

static void fb_from_dict(Snap *s, const char *cls, CFDictionaryRef d)
{
    if (s->nfb >= MAXFB) return;
    Fb *f = &s->fb[s->nfb]; memset(f, 0, sizeof *f);
    snprintf(f->cls, sizeof f->cls, "%s", cls);
    long long v;
    if (cfnum(d, "IOFBCurrentPixelClock", &v)) f->pclk = (uint64_t)v;
    if (cfnum(d, "IOFBCurrentPixelCount", &v)) f->pcnt = (uint64_t)v;
    if (cfnum(d, "BigSurfHeadSlot", &v)) { f->head = 1; f->slot = (long)v; }
    CFStringRef k = CFSTR("BigSurfPanelTiming");
    CFTypeRef t = CFDictionaryGetValue(d, k);
    if (t && CFGetTypeID(t) == CFArrayGetTypeID() && CFArrayGetCount(t) >= 7) {
        long long x[7];
        int ok = 1;
        for (int i = 0; i < 7; i++) {
            CFTypeRef e = CFArrayGetValueAtIndex(t, i);
            if (!e || CFGetTypeID(e) != CFNumberGetTypeID() || !CFNumberGetValue(e, kCFNumberSInt64Type, &x[i])) ok = 0;
        }
        if (ok) { f->has_timing = 1; f->clock = (double)x[0]; f->ha = (long)x[1]; f->ht = (long)x[2]; f->va = (long)x[5]; f->vt = (long)x[6]; }
    }
    s->nfb++;
}

typedef void (*svc_fn)(Snap *, const char *cls, CFDictionaryRef);

static int each_service(Snap *s, const char *match, svc_fn fn)
{
    io_iterator_t it;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching(match), &it) != KERN_SUCCESS) return 0;
    io_object_t o; int n = 0;
    while ((o = IOIteratorNext(it))) {
        CFMutableDictionaryRef d = NULL;
        io_name_t cls;
        if (IOObjectGetClass(o, cls) == KERN_SUCCESS &&
            IORegistryEntryCreateCFProperties(o, &d, NULL, 0) == KERN_SUCCESS && d) {
            fn(s, cls, d); n++;
        }
        if (d) CFRelease(d);
        IOObjectRelease(o);
    }
    IOObjectRelease(it);
    return n;
}

static void accel_from_dict(Snap *s, const char *cls, CFDictionaryRef d)
{
    (void)cls;
    if (s->accel) return;
    CFTypeRef ps = CFDictionaryGetValue(d, CFSTR("PerformanceStatistics"));
    if (!ps || CFGetTypeID(ps) != CFDictionaryGetTypeID()) return;
    long long v;
    s->accel = 1;
    if (cfnum(ps, "inUseSysMemoryBytes", &v)) s->inuse = (uint64_t)v;
    if (cfnum(ps, "gartUsedBytes", &v)) s->gart_used = (uint64_t)v;
    if (cfnum(ps, "gartSizeBytes", &v)) s->gart_size = (uint64_t)v;
    if (cfnum(ps, "Device Utilization %", &v)) { s->has_util = 1; s->util = (long)v; }
}

static void batt_from_dict(Snap *s, const char *cls, CFDictionaryRef d)
{
    (void)cls;
    long long v;
    if (s->batt || !cfnum(d, "Voltage", &v)) return;
    s->batt = 1; s->volt = (long)v;
    if (cfnum(d, "Amperage", &v)) s->amp = (long)(int64_t)v;
    if (cfnum(d, "CurrentCapacity", &v)) { s->cur = (long)v; s->has_cur = 1; }
    if (cfnum(d, "MaxCapacity", &v)) s->max = (long)v;
    if (cfnum(d, "IsCharging", &v)) s->charging = (int)v;
    if (cfnum(d, "ExternalConnected", &v)) s->external = (int)v;
}

static void sam_from_dict(Snap *s, const char *cls, CFDictionaryRef d)
{
    (void)cls;
    CFTypeRef t = CFDictionaryGetValue(d, CFSTR("Telemetry"));
    if (!t || CFGetTypeID(t) != CFDictionaryGetTypeID()) return;
    long long v;
    s->sam = 1;
    if (cfnum(t, "FanValid", &v) && v && cfnum(t, "FanRPM", &v)) { s->fan_valid = 1; s->fan = (long)v; }
    CFTypeRef a = CFDictionaryGetValue(t, CFSTR("Temperatures"));
    if (a && CFGetTypeID(a) == CFArrayGetTypeID())
        for (CFIndex i = 0; i < CFArrayGetCount(a) && s->nsamt < MAXSAMT; i++) {
            CFTypeRef e = CFArrayGetValueAtIndex(a, i);
            if (!e || CFGetTypeID(e) != CFDictionaryGetTypeID() || !cfnum(e, "MilliCelsius", &v)) continue;
            s->samt[s->nsamt] = (long)v;
            char *l = cfstr(CFDictionaryGetValue(e, CFSTR("FirmwareLabel")));
            long long inst = 0; cfnum(e, "Instance", &inst);
            if (l) { snprintf(s->samtl[s->nsamt], 24, "%s", l); free(l); }
            else snprintf(s->samtl[s->nsamt], 24, "sensor %lld", inst);
            s->nsamt++;
        }
}

/* WindowServer's CPU time. proc_pidinfo(PROC_PIDTASKINFO) on another user's process needs root; without it
 * the setuid /bin/ps reports the same cumulative time ("[[h:]m]m:ss.ss", 10 ms resolution). */
static void live_ws(Snap *s)
{
    int n = proc_listallpids(NULL, 0);
    if (n <= 0) return;
    pid_t *pids = calloc((size_t)n + 16, sizeof(pid_t));
    if (!pids) return;
    n = proc_listallpids(pids, (int)((size_t)(n + 16) * sizeof(pid_t)));
    pid_t ws = 0;
    for (int i = 0; i < n && !ws; i++) {
        struct proc_bsdshortinfo bi;
        if (proc_pidinfo(pids[i], PROC_PIDT_SHORTBSDINFO, 0, &bi, sizeof bi) == (int)sizeof bi &&
            !strcmp(bi.pbsi_comm, "WindowServer")) ws = pids[i];
    }
    free(pids);
    if (!ws) return;
    struct proc_taskinfo ti;
    if (proc_pidinfo(ws, PROC_PIDTASKINFO, 0, &ti, sizeof ti) == (int)sizeof ti) {
        s->ws = 1; s->ws_cpu_ns = (double)(ti.pti_total_user + ti.pti_total_system) * g_tb;
        return;
    }
    char cmd[64], line[64];
    snprintf(cmd, sizeof cmd, "/bin/ps -o time= -p %d", (int)ws);
    FILE *f = popen(cmd, "r");
    s->ws = -1;
    if (!f) return;
    if (fgets(line, sizeof line, f)) {
        double parts[3] = {0}; int k = 0; char *p = line;
        while (k < 3) { char *e; double v = strtod(p, &e); if (e == p) break; parts[k++] = v; if (*e != ':') break; p = e + 1; }
        double sec = k == 3 ? parts[0] * 3600 + parts[1] * 60 + parts[2] : k == 2 ? parts[0] * 60 + parts[1] : k == 1 ? parts[0] : -1;
        if (sec >= 0) { s->ws = 2; s->ws_cpu_ns = sec * 1e9; }
    }
    pclose(f);
}

/* AppleSMC user client, the layout every SMC client uses (80 bytes) */
typedef struct { uint8_t major, minor, build, reserved; uint16_t release; } SmcVers;
typedef struct { uint16_t version, length; uint32_t cpu, gpu, mem; } SmcPLimit;
typedef struct { uint32_t size, type; uint8_t attr; } SmcKeyInfo;
typedef struct {
    uint32_t key; SmcVers vers; SmcPLimit plimit; SmcKeyInfo info;
    uint8_t result, status, data8; uint32_t data32; uint8_t bytes[32];
} SmcParam;
_Static_assert(sizeof(SmcParam) == 80, "SMC parameter block");

static int smc_call(io_connect_t c, SmcParam *in, SmcParam *out)
{
    size_t n = sizeof *out;
    return IOConnectCallStructMethod(c, 2, in, sizeof *in, out, &n) == KERN_SUCCESS && out->result == 0;
}

static uint32_t fourcc(const char *k) { return (uint32_t)k[0] << 24 | (uint32_t)k[1] << 16 | (uint32_t)k[2] << 8 | (uint32_t)k[3]; }

/* -> 1 and *v for the types Stats decodes; same arithmetic as Stats' SMC/smc.swift */
static int smc_decode(const char *type, const uint8_t *b, uint32_t size, double *v)
{
    unsigned u16 = (unsigned)b[0] << 8 | b[1];
    int s16 = (int16_t)u16;
    if (!strcmp(type, "ui8 ") || !strcmp(type, "flag")) { *v = b[0]; return 1; }
    if (!strcmp(type, "ui16")) { *v = u16; return 1; }
    if (!strcmp(type, "ui32")) { *v = (double)((uint32_t)u16 << 16 | (uint32_t)b[2] << 8 | b[3]); return 1; }
    if (!strcmp(type, "flt ") && size == 4) { float f; memcpy(&f, b, 4); *v = f; return 1; }
    if (!strcmp(type, "fpe2")) { *v = u16 / 4.0; return 1; }
    if (!strcmp(type, "sp78")) { *v = s16 / 256.0; return 1; }
    if (!strcmp(type, "sp87")) { *v = s16 / 128.0; return 1; }
    if (!strcmp(type, "sp96")) { *v = s16 / 64.0; return 1; }
    if (!strcmp(type, "sp4b")) { *v = u16 / 2048.0; return 1; }
    if (!strcmp(type, "sp3c")) { *v = u16 / 4096.0; return 1; }
    if (!strcmp(type, "sp5a")) { *v = u16 / 1024.0; return 1; }
    if (!strcmp(type, "spb4")) { *v = s16 / 16.0; return 1; }
    if (!strcmp(type, "si16")) { *v = s16; return 1; }
    if (!strcmp(type, "si8 ")) { *v = (int8_t)b[0]; return 1; }
    return 0;
}

/* the keys Stats v3.0.26 reads on Intel for the CPU temperature, per-core temperature, package power and fans,
   and the thermal zones SAMTelemetry -sam-smc publishes (#220; key TZnC = SAMTelemetry SMCStatus "TZnC:<instance>") */
static const char *const kSmcKeys[] = {
    "TC0D", "TC0E", "TC0F", "TC0P", "TC0H", "TCAD", "TC0C", "TC1C", "TC2C", "TC3C", "TC4C", "TC5C", "TC6C", "TC7C",
    "TCGC", "PCPC", "PCPR", "PCPT", "PCTR", "PC0C", "PC0G", "PCPG", "PSTR", "PPBR", "PDTR", "VC0C", "FNum", "F0Ac",
    "F0Mn", "F0Mx", "TZ0C", "TZ1C", "TZ2C", "TZ3C", "TZ4C", "TZ5C", "TZ6C", "TZ7C", "TZ8C", "TZ9C",
};

static void live_smc(Snap *s)
{
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("AppleSMC"));
    if (!svc) { snprintf(s->smc_na, sizeof s->smc_na, "no AppleSMC service"); return; }
    io_connect_t c;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &c);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) { snprintf(s->smc_na, sizeof s->smc_na, "AppleSMC open failed 0x%x", kr); return; }
    s->smc = 1;
    for (size_t i = 0; i < sizeof kSmcKeys / sizeof *kSmcKeys && s->nsmc < MAXSMC; i++) {
        SmcParam in, out;
        memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
        in.key = fourcc(kSmcKeys[i]); in.data8 = 9;
        if (!smc_call(c, &in, &out) || !out.info.size || out.info.size > 32) continue;
        SmcKeyInfo info = out.info;
        memset(&in, 0, sizeof in); memset(&out, 0, sizeof out);
        in.key = fourcc(kSmcKeys[i]); in.info.size = info.size; in.data8 = 5;
        if (!smc_call(c, &in, &out)) continue;
        SmcVal *v = &s->smcv[s->nsmc];
        snprintf(v->key, 5, "%s", kSmcKeys[i]);
        v->type[0] = (char)(info.type >> 24); v->type[1] = (char)(info.type >> 16);
        v->type[2] = (char)(info.type >> 8); v->type[3] = (char)info.type; v->type[4] = 0;
        if (smc_decode(v->type, out.bytes, info.size, &v->v)) s->nsmc++;
    }
    IOServiceClose(c);
}

/* SAM reports a fan but the SMC says there is none: FNum 0 is VirtualSMC's stock value; the keys come from STATS.md S3 */
static int smc_fan_stale(const Snap *s)
{
    if (!s->fan_valid) return 0;
    for (int i = 0; i < s->nsmc; i++) if (!strcmp(s->smcv[i].key, "FNum")) return s->smcv[i].v == 0;
    return 0;
}

static void live_snapshot(Snap *s)
{
    memset(s, 0, sizeof *s);
    s->t_ns = (double)mach_absolute_time() * g_tb;
    live_power(s);
    live_load(s);
    live_gpu(s);
    live_flips(s);
    s->fb_searched = 1;
    each_service(s, "IOFramebuffer", fb_from_dict);
    each_service(s, "IOAccelerator", accel_from_dict);
    each_service(s, "IOPMPowerSource", batt_from_dict);
    each_service(s, "SAMTelemetry", sam_from_dict);
    live_ws(s);
    live_smc(s);
}

/* ---------------------------------------------------------------- replay readers */

typedef struct {
    char *power; size_t npower;                 /* power.txt */
    unsigned char *flips; size_t flips_len;
    char *gpu;
    char *ioreg;
    const char *dir;
    const char *names[5];
} Replay;

static char *find_file(const char *dir, const char *const *cands, size_t *len, const char **used)
{
    char path[2048];
    for (; *cands; cands++) {
        snprintf(path, sizeof path, "%s/%s", dir, *cands);
        char *b = readfile(path, len);
        if (b) { if (used) *used = *cands; return b; }
    }
    return NULL;
}

/* ioreg -l text: the property value text of key in the first object of class cls (NULL = none) */
static const char *ioreg_prop(const char *text, const char *cls, const char *key, int nth, char *out, size_t cap)
{
    char head[96], pk[96];
    snprintf(head, sizeof head, "<class %s,", cls);
    snprintf(pk, sizeof pk, "\"%s\" = ", key);
    const char *p = text;
    while ((p = strstr(p, head))) {
        const char *next = strstr(p + 1, "+-o ");
        const char *q = strstr(p, pk);
        p += strlen(head);
        if (!q || (next && q > next)) continue;
        if (nth-- > 0) continue;
        q += strlen(pk);
        const char *eol = strchr(q, '\n');
        size_t n = eol ? (size_t)(eol - q) : strlen(q);
        if (n >= cap) n = cap - 1;
        memcpy(out, q, n); out[n] = 0;
        return out;
    }
    return NULL;
}

static const char *ioreg_class_after(const char *text, const char *from, char *cls, size_t cap)
{
    const char *p = strstr(from, "<class ");
    if (!p) return NULL;
    p += 7;
    size_t n = strcspn(p, ",>");
    if (n >= cap) n = cap - 1;
    memcpy(cls, p, n); cls[n] = 0;
    (void)text;
    return p;
}

static long inner_num(const char *s, const char *key, int *ok)
{
    char k[64]; snprintf(k, sizeof k, "\"%s\"=", key);
    const char *p = strstr(s, k);
    *ok = 0;
    if (!p) return 0;
    p += strlen(k);
    if (*p == '"') p++;
    if (!strncmp(p, "Yes", 3)) { *ok = 1; return 1; }
    if (!strncmp(p, "No", 2)) { *ok = 1; return 0; }
    char *end; long v = strtol(p, &end, 10);
    *ok = end != p;
    return v;
}

static void replay_ioreg(Snap *s, const char *t)
{
    char buf[1 << 16], cls[64];
    /* framebuffers: every object whose block carries IOFBCurrentPixelClock */
    const char *p = t;
    while ((p = strstr(p, "\"IOFBCurrentPixelClock\" = ")) && s->nfb < MAXFB) {
        /* the object header before p */
        const char *h = p;
        while (h > t && strncmp(h, "+-o ", 4)) h--;
        if (!ioreg_class_after(t, h, cls, sizeof cls)) break;
        Fb *f = &s->fb[s->nfb]; memset(f, 0, sizeof *f);
        snprintf(f->cls, sizeof f->cls, "%s", cls);
        f->pclk = strtoull(p + 26, NULL, 10);
        const char *next = strstr(h + 4, "+-o ");
        const char *q;
        if ((q = strstr(h, "\"IOFBCurrentPixelCount\" = ")) && (!next || q < next)) f->pcnt = strtoull(q + 26, NULL, 10);
        if ((q = strstr(h, "\"BigSurfHeadSlot\" = ")) && (!next || q < next)) { f->head = 1; f->slot = atol(q + 20); }
        if ((q = strstr(h, "\"BigSurfPanelTiming\" = (")) && (!next || q < next)) {
            long x[7]; char *e = (char *)q + 24; int ok = 1;
            for (int i = 0; i < 7 && ok; i++) { x[i] = strtol(e, &e, 10); if (*e == ',') e++; else if (i < 6) ok = 0; }
            if (ok) { f->has_timing = 1; f->clock = (double)x[0]; f->ha = x[1]; f->ht = x[2]; f->va = x[5]; f->vt = x[6]; }
        }
        s->nfb++;
        p += 26;
    }
    s->fb_searched = 1;
    int ok;
    if (ioreg_prop(t, "BigSurfAccel", "PerformanceStatistics", 0, buf, sizeof buf)) {
        long v;
        s->accel = 1;
        if ((v = inner_num(buf, "inUseSysMemoryBytes", &ok)), ok) s->inuse = (uint64_t)v;
        if ((v = inner_num(buf, "gartUsedBytes", &ok)), ok) s->gart_used = (uint64_t)v;
        if ((v = inner_num(buf, "gartSizeBytes", &ok)), ok) s->gart_size = (uint64_t)v;
        if ((v = inner_num(buf, "Device Utilization %", &ok)), ok) { s->has_util = 1; s->util = v; }
    }
    if (ioreg_prop(t, "SAMTelemetry", "Telemetry", 0, buf, sizeof buf)) {
        s->sam = 1;
        long fv = inner_num(buf, "FanValid", &ok);
        if (ok && fv) { long r = inner_num(buf, "FanRPM", &ok); if (ok) { s->fan_valid = 1; s->fan = r; } }
        const char *q = buf;
        while ((q = strstr(q, "\"MilliCelsius\"=\"")) && s->nsamt < MAXSAMT) {
            s->samt[s->nsamt] = atol(q + 16);
            /* the entry's label, inside the same {...} */
            const char *open = q; while (open > buf && *open != '{') open--;
            const char *l = strstr(open, "\"FirmwareLabel\"=\"");
            if (l && l < q) { l += 17; size_t n = strcspn(l, "\""); if (n > 23) n = 23; memcpy(s->samtl[s->nsamt], l, n); s->samtl[s->nsamt][n] = 0; }
            else { const char *in = strstr(open, "\"Instance\"="); snprintf(s->samtl[s->nsamt], 24, "sensor %ld", in && in < q ? atol(in + 11) : 0L); }
            s->nsamt++; q += 16;
        }
    }
    const char *ps = strstr(t, "<class SAMPowerSource,");
    if (!ps) ps = strstr(t, "<class AppleSmartBattery,");
    if (ps) {
        ioreg_class_after(t, ps - 1, cls, sizeof cls);
        if (ioreg_prop(t, cls, "Voltage", 0, buf, sizeof buf)) {
            s->batt = 1; s->volt = atol(buf);
            if (ioreg_prop(t, cls, "Amperage", 0, buf, sizeof buf)) s->amp = (long)(int64_t)strtoull(buf, NULL, 10);
            if (ioreg_prop(t, cls, "CurrentCapacity", 0, buf, sizeof buf)) { s->cur = atol(buf); s->has_cur = 1; }
            if (ioreg_prop(t, cls, "MaxCapacity", 0, buf, sizeof buf)) s->max = atol(buf);
            if (ioreg_prop(t, cls, "IsCharging", 0, buf, sizeof buf)) s->charging = !strncmp(buf, "Yes", 3);
            if (ioreg_prop(t, cls, "ExternalConnected", 0, buf, sizeof buf)) s->external = !strncmp(buf, "Yes", 3);
        }
    }
    /* BigSurfPower root lines, when the dump has them */
    const char *r = t;
    while ((r = strstr(r, "\"BigSurfPower"))) {
        const char *ke = strchr(r + 1, '"');
        if (!ke || strncmp(ke, "\" = \"", 5)) { r++; continue; }
        char key[64]; size_t kn = (size_t)(ke - r - 1); if (kn >= sizeof key) kn = sizeof key - 1;
        memcpy(key, r + 1, kn); key[kn] = 0;
        const char *v = ke + 5, *ve = strchr(v, '"');
        if (!ve) break;
        size_t vn = (size_t)(ve - v); if (vn >= sizeof buf) vn = sizeof buf - 1;
        memcpy(buf, v, vn); buf[vn] = 0;
        parse_power_line(s, key, buf);
        r = ve;
    }
}

/* power.txt blocks -> snapshots; persistent state (CPU info, thermal, package) carries forward */
typedef struct { Snap *v; int n; } Snaps;

static void replay_power(Replay *R, Snaps *out, const Snap *base)
{
    Snap cur = *base;
    char *p = R->power;
    int inblock = 0;
    double up = 0;
    while (p && *p) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        if (!strncmp(p, "== ", 3)) {
            if (inblock) { out->v = realloc(out->v, sizeof(Snap) * (size_t)(out->n + 1)); out->v[out->n++] = cur; }
            inblock = 1;
            const char *u = strstr(p, " up ");
            up = u ? atof(u + 4) : 0;
            for (int i = 0; i < MAXCPU; i++) cur.cpu[i].sample = 0;
            cur.t_ns = up * 1e9;
        } else if (inblock) {
            char *k = strchr(p, '"');
            char *ke = k ? strchr(k + 1, '"') : NULL;
            if (ke && !strncmp(ke, "\" = \"", 5)) {
                *ke = 0;
                char *v = ke + 5, *ve = strrchr(v, '"');
                if (ve) *ve = 0;
                parse_power_line(&cur, k + 1, v);
                double tmax = 0;
                for (int i = 0; i < cur.ncpu; i++) if (cur.cpu[i].sample && cur.cpu[i].tns > tmax) tmax = (double)cur.cpu[i].tns;
                if (tmax > 0) cur.t_ns = tmax;
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    if (inblock) { out->v = realloc(out->v, sizeof(Snap) * (size_t)(out->n + 1)); out->v[out->n++] = cur; }
}

/* ---------------------------------------------------------------- output */

static void na(char *b, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void na(char *b, size_t n, const char *fmt, ...)
{
    va_list a; va_start(a, fmt);
    int k = snprintf(b, n, "n/a (");
    vsnprintf(b + k, n - (size_t)k, fmt, a);
    va_end(a);
    strlcat(b, ")", n);
}

static unsigned hwp_mhz(unsigned level, unsigned type)
{
    unsigned long khz = (unsigned long)level * (type == 0x40 ? 86957u : 100000u);
    return (unsigned)((khz + 500) / 1000);
}

static int json_first;
static void jkey(const char *k) { printf("%s\"%s\":", json_first ? "" : ",", k); json_first = 0; }
static void jnum(const char *k, double v, int prec) { jkey(k); printf("%.*f", prec, v); }
static void jstr(const char *k, const char *v)
{
    jkey(k); putchar('"');
    for (; *v; v++) { if (*v == '"' || *v == '\\') putchar('\\'); putchar(*v); }
    putchar('"');
}
static void jopen(const char *k, char c) { if (k) jkey(k); else if (!json_first) putchar(','); putchar(c); json_first = 1; }
static void jclose(char c) { putchar(c); json_first = 0; }

/* flip window statistics over (t0, t1] ns */
typedef struct { int ok; char na[96]; double count; double fps; int p1, p2, p3; double us_mean, us_max; } FlipStat;

static FlipStat flip_stat(const Snap *b, double t0, double t1)
{
    FlipStat r; memset(&r, 0, sizeof r);
    if (!b->flips) { na(r.na, sizeof r.na, "no debug.bigsurfxe_display_flips"); return r; }
    const unsigned char *h = b->flips;
    uint32_t hb, sb, cnt;
    memcpy(&hb, h + 8, 4); memcpy(&sb, h + 12, 4); memcpy(&cnt, h + 16, 4);
    if (memcmp(h, "BSXF", 4) || sb != 32 || hb + (size_t)sb * cnt > b->flips_len) { na(r.na, sizeof r.na, "flip dump header"); return r; }
    double prev = -1, sum = 0;
    for (uint32_t i = 0; i < cnt; i++) {
        uint64_t tick; uint32_t us;
        memcpy(&tick, h + hb + (size_t)i * sb, 8); memcpy(&us, h + hb + (size_t)i * sb + 12, 4);
        double t = (double)tick * g_tb;
        if (t > t0 && t <= t1) {
            r.count++; sum += us; if (us > r.us_max) r.us_max = us;
            if (prev >= 0 && g_period_ns > 0) {
                double per = (t - prev) / g_period_ns;
                if (per < 1.5) r.p1++; else if (per < 2.5) r.p2++; else r.p3++;
            }
        }
        prev = t;
    }
    if (cnt && r.count == 0) {
        uint64_t first, last;
        memcpy(&first, h + hb, 8); memcpy(&last, h + hb + (size_t)(cnt - 1) * sb, 8);
        if ((double)first * g_tb > t1 || (double)last * g_tb < t0) {
            r.ok = 2;   /* window outside the ring: 0 flips is not known */
            na(r.na, sizeof r.na, "ring holds %.1f-%.1f s", (double)first * g_tb / 1e9, (double)last * g_tb / 1e9);
            return r;
        }
    }
    r.ok = 1;
    r.fps = r.count / ((t1 - t0) / 1e9);
    r.us_mean = r.count ? sum / r.count : 0;
    return r;
}

static void print_frame(const Snap *a, const Snap *b, const char *source)
{
    double dt = (b->t_ns - a->t_ns) / 1e9;
    char t1[160];
    if (g_json) { json_first = 1; jopen(NULL, '{'); jstr("source", source); jnum("uptime_s", b->t_ns / 1e9, 3); jnum("interval_s", dt, 3); }
    else printf("bsurf-stat  %s  up %.1f s  interval %.2f s\n", source, b->t_ns / 1e9, dt);

    /* CPU */
    const char *cpu_na = !a->power_present && !b->power_present && b->ncpu == 0 ? "BigSurfPower not loaded"
                       : !b->telemetry ? "boot without -bsp-telemetry: no BigSurfPowerSample" : NULL;
    int ncpu = b->ncpu > b->nload ? b->ncpu : b->nload;
    if (g_json) jopen("cpus", '[');
    else printf("CPU type busyMHz   C0%%  load%%  temp  HWP min-max MHz / EPP\n");
    for (int i = 0; i < ncpu; i++) {
        const Cpu *x = &a->cpu[i], *y = &b->cpu[i];
        char type[8] = "?", mhz[96], c0[96], load[96], temp[96], hwp[96];
        if (y->info) snprintf(type, sizeof type, "%s", y->type == 0x40 ? "P" : y->type == 0x20 ? "E" : "?");
        double dA = 0, dM = 0, dT = 0; int have = 0;
        if (x->sample && y->sample && y->tns != x->tns && x->gen == y->gen && x->apic == y->apic &&
            y->m > x->m && y->t > x->t && y->a >= x->a) { dA = (double)(y->a - x->a); dM = (double)(y->m - x->m); dT = (double)(y->t - x->t); have = 1; }
        else if (y->sample && y->dvalid && y->dm && y->dt) { dA = (double)y->da; dM = (double)y->dm; dT = (double)y->dt; have = 1; }
        if (have && y->base) { snprintf(mhz, sizeof mhz, "%.0f", y->base * dA / dM); snprintf(c0, sizeof c0, "%.1f", 100 * dM / dT); }
        else { na(mhz, sizeof mhz, "%s", cpu_na ? cpu_na : "no valid APERF/MPERF interval"); snprintf(c0, sizeof c0, "n/a"); }
        if (a->load && b->load && i < b->nload) {
            double tot = 0, idle = (double)(b->ticks[i][CPU_STATE_IDLE] - a->ticks[i][CPU_STATE_IDLE]);
            for (int j = 0; j < CPU_STATE_MAX; j++) tot += (double)(b->ticks[i][j] - a->ticks[i][j]);
            snprintf(load, sizeof load, tot > 0 ? "%.1f" : "n/a", tot > 0 ? 100 * (1 - idle / tot) : 0.0);
        } else snprintf(load, sizeof load, "n/a");
        if (y->temp_valid) snprintf(temp, sizeof temp, "%ld", y->temp); else snprintf(temp, sizeof temp, "n/a");
        if (y->info && y->applied) {
            unsigned rb = (unsigned)y->readback;
            snprintf(hwp, sizeof hwp, "%u-%u / %u", hwp_mhz(rb & 255, y->type), hwp_mhz((rb >> 8) & 255, y->type), (rb >> 24) & 255);
        } else na(hwp, sizeof hwp, "%s", y->info ? "HWP request not applied (no -bsp-hwp)" : "no BigSurfPowerCPU");
        if (g_json) {
            jopen(NULL, '{'); jnum("cpu", i, 0); jstr("type", type);
            if (have && y->base) { jnum("busy_mhz", y->base * dA / dM, 0); jnum("c0_pct", 100 * dM / dT, 1); } else jstr("busy_mhz", mhz);
            if (load[0] != 'n') jnum("load_pct", atof(load), 1); else jstr("load_pct", "n/a (no Mach load ticks)");
            if (y->temp_valid) jnum("temp_c", (double)y->temp, 0); else jstr("temp_c", "n/a (no BigSurfPowerThermal)");
            if (y->info && y->applied) {
                unsigned rb = (unsigned)y->readback;
                jnum("hwp_min_mhz", hwp_mhz(rb & 255, y->type), 0); jnum("hwp_max_mhz", hwp_mhz((rb >> 8) & 255, y->type), 0);
                jnum("hwp_epp", (rb >> 24) & 255, 0);
            } else jstr("hwp", hwp);
            jclose('}');
        } else printf("%3d  %s  %-9s %5s  %5s  %4s  %s\n", i, type, have && y->base ? mhz : "n/a", c0, load, temp, hwp);
    }
    if (g_json) jclose(']');
    else if (cpu_na && ncpu) printf("     busy MHz/C0%%/temp: n/a (%s)\n", cpu_na);
    else if (!ncpu) printf("     n/a (no CPUs: %s)\n", cpu_na ? cpu_na : "no Mach load and no BigSurfPowerCPU");

    /* package */
    if (b->pkg) snprintf(t1, sizeof t1, "%ld C", b->pkg_c); else na(t1, sizeof t1, "%s", cpu_na ? cpu_na : "no BigSurfPowerPackage");
    char pw[128];
    if (b->pkg_pvalid) snprintf(pw, sizeof pw, "%.2f W", (double)b->pkg_mw / 1000); else na(pw, sizeof pw, "%s", cpu_na ? cpu_na : "RAPL power not valid");
    if (g_json) {
        if (b->pkg) jnum("package_c", (double)b->pkg_c, 0); else jstr("package_c", t1);
        if (b->pkg_pvalid) jnum("package_w", (double)b->pkg_mw / 1000, 2); else jstr("package_w", pw);
    } else printf("package  temp %s  power %s%s\n", t1, pw, b->pkg_pvalid ? " (RAPL, kernel's last sample= interval)" : "");

    /* GPU */
    if (!b->gpu || !b->gt[0].valid) {
        char g[160]; na(g, sizeof g, "%s", b->gpu_na[0] ? b->gpu_na : "no debug.bigsurfxe_gpu_power in capture");
        if (g_json) jstr("gpu", g); else printf("GPU      %s\n", g);
    } else {
        if (g_json) jopen("gpu", '[');
        for (int i = 0; i < MAXGT; i++) {
            const Gt *g = &b->gt[i];
            if (!g->valid) continue;
            char busy[96];
            double gdt = (b->gpu_t - a->gpu_t) / 1e9;
            int hb = a->gpu && a->gt[i].valid && a->gpu_t > 0 && gdt > 0;
            double used = hb ? (double)(uint32_t)((uint32_t)g->res - (uint32_t)a->gt[i].res) * 1.28e-6 : 0;
            /* GPU power level 0 keeps RC6 off: the residency stands still and says nothing about load */
            if (hb && g->res == a->gt[i].res) { hb = 0; na(busy, sizeof busy, "RC6 off at GPU power level %ld: no busy counter", b->gpu_level); }
            else if (hb) snprintf(busy, sizeof busy, "%.0f %% over %.1f s", fmax(0, 100 * (1 - used / gdt)), gdt);
            else na(busy, sizeof busy, "one reading");
            if (g_json) {
                jopen(NULL, '{'); jstr("gt", g->media ? "media" : "render"); jnum("act_mhz", g->act, 0);
                if (g->slpc) { jnum("min_mhz", g->min, 0); jnum("max_mhz", g->max, 0); }
                else { jstr("min_mhz", "n/a (SLPC off)"); jstr("max_mhz", "n/a (SLPC off)"); }
                jnum("rp0_mhz", g->rp0, 0);
                if (hb) jnum("busy_pct", fmax(0, 100 * (1 - used / gdt)), 0); else jstr("busy_pct", busy);
                jclose('}');
            } else {
                char lim[96];
                /* the SLPC task-state min/max exist only while xe runs the GuC with SLPC (GPU power level 1+) */
                if (g->slpc) snprintf(lim, sizeof lim, "%u-%u", g->min, g->max);
                else na(lim, sizeof lim, "SLPC off at GPU power level %ld", b->gpu_level);
                printf("GPU %-6s act %4u MHz%s  limits %s  RP0 %u  busy (1 - RC6) %s\n", g->media ? "media" : "render",
                       g->act, g->c6 ? " (C6)" : "", lim, g->rp0, busy);
            }
        }
        if (g_json) jclose(']');
    }
    if (b->accel) {
        if (g_json) { jnum("gpu_mem_inuse_mib", (double)b->inuse / 1048576, 0); jnum("gart_used_mib", (double)b->gart_used / 1048576, 0); }
        else printf("GPU mem  in use %.0f MiB  GART %.0f / %.0f MiB%s\n", (double)b->inuse / 1048576, (double)b->gart_used / 1048576,
                    (double)b->gart_size / 1048576, b->has_util ? "" : "  utilisation in PerformanceStatistics: n/a (no \"Device Utilization %\")");
    } else if (!g_json) printf("GPU mem  n/a (no IOAccelerator PerformanceStatistics)\n");

    /* displays */
    FlipStat fs = flip_stat(b, a->t_ns, b->t_ns);
    if (g_json) jopen("displays", '[');
    if (!b->nfb && !g_json) printf("display  n/a (%s)\n", b->fb_searched ? "no IOFramebuffer services" : "no ioreg capture");
    for (int i = 0; i < b->nfb; i++) {
        const Fb *f = &b->fb[i];
        double hz = f->has_timing && f->ht && f->vt ? f->clock / ((double)f->ht * f->vt) : f->pcnt ? (double)f->pclk / f->pcnt : 0;
        char mode[64];
        if (f->has_timing) snprintf(mode, sizeof mode, "%ldx%ld", f->ha, f->va); else snprintf(mode, sizeof mode, "?x?");
        int internal = !f->head;
        if (g_json) {
            jopen(NULL, '{'); jstr("framebuffer", f->cls); jstr("mode", mode); jnum("hz", hz, 3);
            if (internal && fs.ok == 1) { jnum("flips_per_s", fs.fps, 1); jnum("intervals_1p", fs.p1, 0); jnum("intervals_2p", fs.p2, 0);
                                          jnum("intervals_3p", fs.p3, 0); jnum("commit_us_mean", fs.us_mean, 0); jnum("commit_us_max", fs.us_max, 0); }
            else jstr("flips_per_s", internal ? fs.na : "n/a (external heads: no flip counter readable without root)");
            jstr("on_time", "n/a (accelerator present counters not published: STATS.md S6)");
            jclose('}');
        } else {
            if (hz > 0) printf("display  %-24s %-10s %7.3f Hz", f->cls, mode, hz);
            else printf("display  %-24s n/a (no current timing)", f->cls);
            if (!internal) printf("  flips n/a (external head: no live counter)\n");
            else if (fs.ok == 1) {
                printf("  flips/s %.1f  intervals 1p %d 2p %d 3+p %d  commit %.0f/%.0f us mean/max\n", fs.fps, fs.p1, fs.p2, fs.p3, fs.us_mean, fs.us_max);
                if (g_period_ns <= 0) printf("         intervals need the refresh period: n/a\n");
            } else printf("  flips %s\n", fs.na);
        }
    }
    if (!b->nfb && fs.ok == 1) {
        if (g_json) { jopen(NULL, '{'); jstr("framebuffer", "xe slot 0"); jnum("flips_per_s", fs.fps, 1); jnum("intervals_1p", fs.p1, 0);
                      jnum("intervals_2p", fs.p2, 0); jnum("intervals_3p", fs.p3, 0); jnum("commit_us_mean", fs.us_mean, 0); jclose('}'); }
        else printf("display  xe slot 0 (internal)  %.3f Hz  flips/s %.1f  intervals 1p %d 2p %d 3+p %d  commit %.0f/%.0f us mean/max\n",
                    g_period_ns > 0 ? 1e9 / g_period_ns : 0, fs.fps, fs.p1, fs.p2, fs.p3, fs.us_mean, fs.us_max);
    }
    if (g_json) jclose(']');
    else printf("         frames on time / late: n/a (accelerator present counters not published: STATS.md S6)\n");

    /* WindowServer */
    if (a->ws > 0 && b->ws > 0 && dt > 0) {
        double ms = (b->ws_cpu_ns - a->ws_cpu_ns) / 1e6 / dt;
        if (g_json) { jnum("windowserver_cpu_ms_per_s", ms, 1); if (fs.ok == 1 && fs.fps > 0) jnum("windowserver_cpu_ms_per_flip", ms / fs.fps, 2); }
        else if (fs.ok == 1 && fs.fps > 0) printf("WindowServer CPU %.0f ms/s  %.2f ms per flip\n", ms, ms / fs.fps);
        else printf("WindowServer CPU %.0f ms/s  per flip n/a (no flip rate)\n", ms);
    } else {
        char w[96]; na(w, sizeof w, "%s", b->replay ? "not in capture" : b->ws == -1 ? "proc_pidinfo needs root and /bin/ps failed" : "no WindowServer process");
        if (g_json) jstr("windowserver_cpu_ms_per_s", w); else printf("WindowServer CPU %s\n", w);
    }

    /* battery, SAM */
    if (b->batt) {
        double w = b->volt / 1000.0 * b->amp / 1000.0;
        if (g_json) { jnum("battery_v", b->volt / 1000.0, 3); jnum("battery_a", b->amp / 1000.0, 3); jnum("battery_w", w, 2); if (b->has_cur && b->max) jnum("battery_pct", 100.0 * b->cur / b->max, 0); }
        else printf("battery  %s%.0f %%  %.2f V  %.2f A  %.1f W  %s%s\n", "", b->has_cur && b->max ? 100.0 * b->cur / b->max : 0.0,
                    b->volt / 1000.0, b->amp / 1000.0, w, b->external ? "AC" : "on battery", b->charging ? ", charging" : "");
    } else if (g_json) jstr("battery", "n/a (no IOPMPowerSource)"); else printf("battery  n/a (no IOPMPowerSource)\n");
    if (b->sam) {
        long mx = -1000000; int mi = -1;
        for (int i = 0; i < b->nsamt; i++) if (b->samt[i] > mx) { mx = b->samt[i]; mi = i; }
        if (g_json) {
            if (b->fan_valid) jnum("fan_rpm", (double)b->fan, 0); else jstr("fan_rpm", "n/a (SAM fan not valid)");
            jopen("sam_temps_c", '{');
            for (int i = 0; i < b->nsamt; i++) jnum(b->samtl[i], b->samt[i] / 1000.0, 1);
            jclose('}');
        } else {
            printf("SAM      fan %s", b->fan_valid ? "" : "n/a");
            if (b->fan_valid) printf("%ld rpm", b->fan);
            if (mi >= 0) printf("  %d EC sensors, max %.1f C (%s)\n", b->nsamt, mx / 1000.0, b->samtl[mi]); else printf("  EC sensors n/a\n");
        }
    } else if (g_json) jstr("fan_rpm", "n/a (no SAMTelemetry)"); else printf("SAM      n/a (no SAMTelemetry)\n");

    /* SMC */
    if (g_json) {
        if (smc_fan_stale(b)) jstr("smc_fan", "n/a (FNum 0 is the stock key, SAM fan valid; STATS.md S3 not installed)");
        if (!b->smc) jstr("smc", b->replay ? "n/a (not in capture)" : b->smc_na);
        else { jopen("smc", '{'); for (int i = 0; i < b->nsmc; i++) jnum(b->smcv[i].key, b->smcv[i].v, 2); jclose('}'); }
        jclose('}'); putchar('\n');
    } else {
        if (!b->smc) printf("SMC      n/a (%s)\n", b->replay ? "not in capture" : b->smc_na);
        else if (!b->nsmc) printf("SMC      no CPU/GPU temperature, power or fan keys (what Stats reads; STATS.md S2)\n");
        else {
            printf("SMC     ");
            for (int i = 0; i < b->nsmc; i++) printf(" %s %.1f", b->smcv[i].key, b->smcv[i].v);
            printf("\n");
            if (smc_fan_stale(b)) printf("         FNum 0 is VirtualSMC's stock key while SAM reports a fan (%ld rpm): nothing publishes fan keys yet (STATS.md S3)\n", b->fan);
        }
        printf("\n");
    }
    fflush(stdout);
}

static void free_snap(Snap *s) { free(s->flips); s->flips = NULL; }

/* ---------------------------------------------------------------- main */

static void usage(void)
{
    fprintf(stderr, "usage: bsurf-stat [--once] [--json] [--interval S] [--count N]\n"
                    "       bsurf-stat --replay DIR [--at UP] [--once] [--json] [--interval S] [--panel-hz HZ]\n");
    exit(2);
}

int main(int argc, char **argv)
{
    int once = 0; long count = -1; double interval = 1.0, at = -1, panel_hz = 0;
    const char *replay = NULL;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--once")) once = 1;
        else if (!strcmp(argv[i], "--json")) g_json = 1;
        else if (!strcmp(argv[i], "--interval") && i + 1 < argc) interval = atof(argv[++i]);
        else if (!strcmp(argv[i], "--count") && i + 1 < argc) count = atol(argv[++i]);
        else if (!strcmp(argv[i], "--replay") && i + 1 < argc) replay = argv[++i];
        else if (!strcmp(argv[i], "--at") && i + 1 < argc) at = atof(argv[++i]);
        else if (!strcmp(argv[i], "--panel-hz") && i + 1 < argc) panel_hz = atof(argv[++i]);
        else usage();
    }
    if (!(interval >= 0.05 && interval <= 3600)) usage();
    if (once) count = 1;

    if (!replay) {
        mach_timebase_info_data_t tb; mach_timebase_info(&tb); g_tb = (double)tb.numer / tb.denom;
        Snap *a = malloc(sizeof(Snap)), *b = malloc(sizeof(Snap));
        if (!a || !b) return 1;
        live_snapshot(a);
        for (int k = 0; a->nfb > 0 && k < a->nfb; k++)
            if (!a->fb[k].head && a->fb[k].has_timing && a->fb[k].clock > 0)
                g_period_ns = 1e9 * (double)a->fb[k].ht * a->fb[k].vt / a->fb[k].clock;
        if (panel_hz > 0) g_period_ns = 1e9 / panel_hz;
        for (long n = 0; count < 0 || n < count; n++) {
            usleep((useconds_t)(interval * 1e6));
            live_snapshot(b);
            print_frame(a, b, "live");
            free_snap(a);
            Snap *t = a; a = b; b = t;
        }
        free_snap(a); free(a); free(b);
        return 0;
    }

    /* replay */
    Replay R; memset(&R, 0, sizeof R);
    static const char *const kPower[] = {"power.txt", "cpuclk/power.txt", NULL};
    static const char *const kFlips[] = {"flips.bin", "a1mid/flips-end.bin", "flips-end.bin", NULL};
    static const char *const kVbl[] = {"vblanks.bin", "a1mid/vblanks-workload-rate.bin", NULL};
    static const char *const kGpu[] = {"gpu-power.txt", NULL};
    static const char *const kIoreg[] = {"ioreg-l.txt", "xdr/ioreg-l.txt", NULL};
    const char *un[5] = {0};
    R.power = find_file(replay, kPower, &R.npower, &un[0]);
    R.flips = (unsigned char *)find_file(replay, kFlips, &R.flips_len, &un[1]);
    size_t vl = 0;
    unsigned char *vb = (unsigned char *)find_file(replay, kVbl, &vl, &un[2]);
    R.gpu = find_file(replay, kGpu, NULL, &un[3]);
    R.ioreg = find_file(replay, kIoreg, NULL, &un[4]);
    if (!R.power && !R.ioreg && !R.flips && !R.gpu) { fprintf(stderr, "bsurf-stat: nothing to replay in %s\n", replay); return 2; }
    if (!g_json) {
        printf("replay %s:", replay);
        const char *what[] = {"power", "flips", "vblanks", "gpu", "ioreg"};
        for (int i = 0; i < 5; i++) printf(" %s=%s", what[i], un[i] ? un[i] : "-");
        printf("\n");
    }
    g_tb = 1.0;   /* the Surface is x86_64: mach_absolute_time counts ns */
    if (vb && vl >= 32 && !memcmp(vb, "BSXV", 4)) {
        uint32_t hb, sb, cnt; memcpy(&hb, vb + 8, 4); memcpy(&sb, vb + 12, 4); memcpy(&cnt, vb + 16, 4);
        if (sb == 24 && hb + (size_t)sb * cnt <= vl && cnt > 1) {
            uint64_t n0 = 0, n1 = 0, c0 = 0, c1 = 0;
            /* An undated count still advances the pipe. Its dated neighbours bound the elapsed periods. */
            for (uint32_t i = 0; i < cnt; ++i) {
                const unsigned char *row = vb + hb + (size_t)i * sb;
                uint64_t ns, count;
                memcpy(&ns, row, 8);
                if (!ns) continue;
                memcpy(&count, row + 16, 8);
                if (!n0) { n0 = ns; c0 = count; }
                n1 = ns;
                c1 = count;
            }
            if (n1 > n0 && c1 > c0) g_period_ns = (double)(n1 - n0) / (double)(c1 - c0);
        }
    }
    free(vb);
    if (panel_hz > 0) g_period_ns = 1e9 / panel_hz;

    Snap *base = calloc(1, sizeof(Snap));
    if (!base) return 1;
    base->replay = 1; base->ws = 0;
    if (R.ioreg) replay_ioreg(base, R.ioreg);
    /* gpu-power.txt: one reading, or several each after an "up=<s>" line (the run scripts' format) */
    int ngb = 0; Snap *gb = NULL;
    if (R.gpu) {
        char *p = R.gpu;
        while ((p = strstr(p, "up="))) {
            if (p != R.gpu && p[-1] != '\n' && p[-1] != 0) { p += 3; continue; }
            double up = atof(p + 3);
            char *next = strstr(p + 3, "\nup=");
            if (next) *next = 0;
            gb = realloc(gb, sizeof(Snap) * (size_t)(ngb + 1));
            memset(&gb[ngb], 0, sizeof(Snap));
            parse_gpu_power(&gb[ngb], p);
            gb[ngb].gpu_t = up * 1e9;
            ngb++;
            if (!next) break;
            p = next + 1;
        }
        if (!ngb) parse_gpu_power(base, R.gpu);
        else { base->gpu = gb[0].gpu; base->gpu_level = gb[0].gpu_level; memcpy(base->gt, gb[0].gt, sizeof base->gt); base->gpu_t = gb[0].gpu_t; }
    }
    if (g_period_ns <= 0)
        for (int k = 0; k < base->nfb; k++)
            if (!base->fb[k].head && base->fb[k].has_timing && base->fb[k].clock > 0)
                g_period_ns = 1e9 * (double)base->fb[k].ht * base->fb[k].vt / base->fb[k].clock;
    Snaps S = {0};
    if (R.power) replay_power(&R, &S, base);
    if (!S.n && ngb > 1) {   /* GPU readings only: one snapshot per reading */
        S.v = calloc((size_t)ngb, sizeof(Snap)); S.n = ngb;
        for (int k = 0; k < ngb; k++) {
            S.v[k] = *base; S.v[k].gpu = gb[k].gpu; S.v[k].gpu_level = gb[k].gpu_level;
            memcpy(S.v[k].gt, gb[k].gt, sizeof base->gt); S.v[k].gpu_t = gb[k].gpu_t; S.v[k].t_ns = gb[k].gpu_t;
        }
    } else if (ngb > 1)   /* with a power capture: each snapshot takes the newest GPU reading at or before it */
        for (int k = 0; k < S.n; k++)
            for (int g = 0; g < ngb; g++)
                if (gb[g].gpu_t <= S.v[k].t_ns) { S.v[k].gpu = gb[g].gpu; memcpy(S.v[k].gt, gb[g].gt, sizeof base->gt); S.v[k].gpu_t = gb[g].gpu_t; }
    if (!S.n) {   /* no power capture: one window of --interval ending at the newest flip (or a single frame) */
        S.v = calloc(2, sizeof(Snap)); S.n = 2;
        S.v[0] = *base; S.v[1] = *base;
        double tend = 1e9;
        if (R.flips && R.flips_len >= 32) {
            uint32_t hb, cnt; memcpy(&hb, R.flips + 8, 4); memcpy(&cnt, R.flips + 16, 4);
            if (cnt && hb + 32 * (size_t)cnt <= R.flips_len) { uint64_t t; memcpy(&t, R.flips + hb + (size_t)(cnt - 1) * 32, 8); tend = (double)t; }
        }
        S.v[1].t_ns = tend; S.v[0].t_ns = tend - interval * 1e9;
    }
    for (int i = 0; i < S.n; i++) { S.v[i].flips = R.flips; S.v[i].flips_len = R.flips_len; S.v[i].replay = 1; }
    int printed = 0, start = 0;
    while (start < S.n && at >= 0 && S.v[start].t_ns / 1e9 < at) start++;
    for (int i = start, j = start + 1; j < S.n; j++) {
        if ((S.v[j].t_ns - S.v[i].t_ns) / 1e9 + 1e-3 < interval && j + 1 < S.n) continue;
        print_frame(&S.v[i], &S.v[j], "replay");
        printed++;
        if (count > 0 && printed >= count) break;
        i = j;
    }
    if (!printed && S.n == 1) print_frame(&S.v[0], &S.v[0], "replay");
    return 0;
}
