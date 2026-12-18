/*
 * Bounded CPU drawing into the framebuffer's VRAM mapping (#36), run as the on-console user's uid
 * (IOConsoleUsers kCGSSessionUserIDKey, 88 at the login window; e.g. `sudo -u '#88' fbwrite ...`).
 *
 * Opens the IOFramebuffer shared user client (kIOFBSharedConnectType) and maps memory type kIOFBVRAMMemory
 * (110, IOGraphicsTypesPrivate.h). IOFramebufferSharedUserClient::clientMemoryForType returns the owner's
 * getVRAMRange() for that type after checking local-user privilege (drivers/Display/ABI.md, "Normal/shared
 * framebuffer user clients"). On the baseline that is IONDRVFramebuffer's VRAM (BAR2, the positive control);
 * under BigSurfFramebuffer's RAM scanout it is the scattered system-RAM descriptor (RamAperture).
 *
 * Modes:
 *   info    map, print the mapping size and the chosen region, unmap; no load or store
 *   w       stores only: fill each row of the region with a per-pass colour (volatile 32-bit stores)
 *   scroll  a vcputc-style scroll: copy row r+LINE to row r for the region (volatile 64-bit loads and stores,
 *           as XNU's video_scroll_up moves the console's rows), then fill the last LINE rows
 *
 * Bounded: DURATION_S <= 1800, the region lies inside the visible WIDTH x HEIGHT frame at ROWBYTES pitch and
 * inside the mapping, rows <= 4096, row bytes <= 64 KiB. Without -o the mapping must be the frame itself
 * (size < 2 x HEIGHT x ROWBYTES); a larger VRAM range (a whole BAR) is refused until the frame's offset in it is
 * given with -o (run `info` first). Nothing is restored: the pixels stay until WindowServer or the console
 * redraws. Stops at the first row operation longer than STOP_MS (default 200 ms, the #36 H0 rule), on SIGINT or
 * SIGTERM, or at the end of the duration.
 *
 * usage: fbwrite MODE DURATION_S [-c CLASS] [-W WIDTH] [-H HEIGHT] [-R ROWBYTES] [-o OFFSET] [-t TOP] [-n ROWS]
 *                [-l LINE] [-s STOP_MS] [-u SLOW_US] [-p PAUSE_US] [-m default|wc|inhibit]
 *   CLASS      require this IOFramebuffer subclass (default: the only IOFramebuffer)
 *   WIDTH x HEIGHT, ROWBYTES   the visible frame (default 1024 x 768, ROWBYTES = WIDTH * 4)
 *   OFFSET     byte offset of the frame in the VRAM mapping (default 0)
 *   TOP, ROWS  the region: rows TOP .. TOP+ROWS-1 of the frame (default all rows)
 *   LINE       scroll step in rows (default 16, one console text line)
 *   SLOW_US    report row operations at least this long (default 1000)
 *   PAUSE_US   sleep between passes (default 0)
 *   -m         IOConnectMapMemory64 cache option (default kIOMapDefaultCache)
 * Output (timestamps are CLOCK_UPTIME_RAW ns, as tools/issue36/cfgread.c):
 *   "start <uptime_ns> wall_us <epoch_us> pid <pid> mode <m> class <c> map_size <s> offset <o> width <w>
 *    height <h> rowbytes <r> top <t> rows <n> line <l> duration_s <d> stop_ms <ms> cache <m>"
 *   "tick <uptime_ns> passes <p> rows <r> max_row_ns <x>" once a second (max over that second)
 *   "slow <uptime_ns> pass <p> row <r> ns <ns>" (first 10000), "stall <uptime_ns> pass <p> row <r> ns <ns>"
 *   "summary mode=<m> passes=P rows=R bytes=B max_row_ns=M over1ms=K over200ms=S stalled=0|1 elapsed_ns=E"
 * Exit: 0 done, 1 setup error, 2 usage or refused region, 3 stopped on a stall.
 *
 * cc -arch x86_64 -mmacosx-version-min=26.0 -O2 -Wall fbwrite.c -o fbwrite -framework IOKit -framework CoreFoundation
 */
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/graphics/IOGraphicsTypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>

enum { kVRAMMemory = 110 };   /* kIOFBVRAMMemory, IOGraphicsTypesPrivate.h (not in the public SDK) */
enum { kMaxRows = 4096, kMaxRowBytes = 65536, kMaxDuration = 1800, kMaxSlowLines = 10000 };

static volatile sig_atomic_t stop_requested;

static void on_signal(int sig)
{
    (void)sig;
    stop_requested = 1;
}

static uint64_t now_ns(void)
{
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static int usage(const char *argv0)
{
    fprintf(stderr, "usage: %s info|w|scroll DURATION_S [-c CLASS] [-W WIDTH] [-H HEIGHT] [-R ROWBYTES] [-o OFFSET]"
                    " [-t TOP] [-n ROWS] [-l LINE] [-s STOP_MS] [-u SLOW_US] [-p PAUSE_US] [-m default|wc|inhibit]\n",
            argv0);
    return 2;
}

static int parse_u64(const char *text, uint64_t *out)
{
    char *end = 0;
    unsigned long long v = strtoull(text, &end, 0);
    if (!*text || *end) return -1;
    *out = v;
    return 0;
}

/* The IOFramebuffer to use: the one of class `want`, or the only IOFramebuffer. */
static io_service_t find_framebuffer(const char *want, char *name, size_t name_size)
{
    io_iterator_t it = 0;
    if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOFramebuffer"), &it)) return 0;
    io_service_t found = 0, s;
    unsigned count = 0;
    while ((s = IOIteratorNext(it))) {
        io_name_t cls;
        if (IOObjectGetClass(s, cls) || (want && strcmp(cls, want))) {
            IOObjectRelease(s);
            continue;
        }
        count++;
        if (!found) {
            found = s;
            snprintf(name, name_size, "%s", cls);
        } else {
            IOObjectRelease(s);
        }
    }
    IOObjectRelease(it);
    if (count != 1) {
        fprintf(stderr, "%u matching IOFramebuffer services (want exactly 1%s%s)\n", count, want ? " of class " : "",
                want ? want : "");
        if (found) IOObjectRelease(found);
        return 0;
    }
    return found;
}

static inline void fill_row(volatile uint32_t *row, uint64_t words, uint32_t value)
{
    for (uint64_t i = 0; i < words; i++) row[i] = value;
}

static inline void copy_row(volatile uint64_t *dst, volatile const uint64_t *src, uint64_t words)
{
    for (uint64_t i = 0; i < words; i++) dst[i] = src[i];
}

int main(int argc, char **argv)
{
    if (argc < 3) return usage(argv[0]);
    const char *mode = argv[1];
    int info = !strcmp(mode, "info"), wmode = !strcmp(mode, "w"), scroll = !strcmp(mode, "scroll");
    if (!info && !wmode && !scroll) return usage(argv[0]);
    double duration = atof(argv[2]);
    if (!(duration > 0 && duration <= kMaxDuration)) {
        fprintf(stderr, "DURATION_S must be in (0, %d]\n", kMaxDuration);
        return 2;
    }
    const char *want = 0, *cache_name = "default";
    uint64_t width = 1024, height = 768, rowbytes = 0, offset = 0, top = 0, rows = 0, line = 16;
    uint64_t stop_ms = 200, slow_us = 1000, pause_us = 0;
    optind = 3;
    int ch;
    while ((ch = getopt(argc, argv, "c:W:H:R:o:t:n:l:s:u:p:m:")) != -1) {
        uint64_t *target = 0;
        switch (ch) {
        case 'c': want = optarg; continue;
        case 'm': cache_name = optarg; continue;
        case 'W': target = &width; break;
        case 'H': target = &height; break;
        case 'R': target = &rowbytes; break;
        case 'o': target = &offset; break;
        case 't': target = &top; break;
        case 'n': target = &rows; break;
        case 'l': target = &line; break;
        case 's': target = &stop_ms; break;
        case 'u': target = &slow_us; break;
        case 'p': target = &pause_us; break;
        default: return usage(argv[0]);
        }
        if (parse_u64(optarg, target)) return usage(argv[0]);
    }
    if (optind != argc) return usage(argv[0]);
    IOOptionBits cache;
    if (!strcmp(cache_name, "default")) cache = kIOMapDefaultCache;
    else if (!strcmp(cache_name, "wc")) cache = kIOMapWriteCombineCache;
    else if (!strcmp(cache_name, "inhibit")) cache = kIOMapInhibitCache;
    else return usage(argv[0]);
    if (!rowbytes) rowbytes = width * 4;
    if (!rows && top < height) rows = height - top;
    if (!width || width % 2 || !height || height > kMaxRows || rowbytes < width * 4 || rowbytes > kMaxRowBytes || rowbytes % 8 ||
        offset % 8 || top >= height || !rows || rows > height - top || !stop_ms || stop_ms > 10000 ||
        (scroll && (!line || line >= rows))) {
        fprintf(stderr, "refused geometry: width %llu height %llu rowbytes %llu offset %llu top %llu rows %llu "
                        "line %llu stop_ms %llu (rows <= %d, rowbytes <= %d, even width, 8-byte aligned, scroll LINE < ROWS)\n",
                width, height, rowbytes, offset, top, rows, line, stop_ms, kMaxRows, kMaxRowBytes);
        return 2;
    }
    char cls[128] = "";
    io_service_t fb = find_framebuffer(want, cls, sizeof(cls));
    if (!fb) return 1;
    io_connect_t c = 0;
    kern_return_t kr = IOServiceOpen(fb, mach_task_self(), kIOFBSharedConnectType, &c);
    IOObjectRelease(fb);
    if (kr) {
        fprintf(stderr, "IOServiceOpen shared framebuffer client: 0x%x\n", kr);
        return 1;
    }
    mach_vm_address_t base = 0;
    mach_vm_size_t size = 0;
    kr = IOConnectMapMemory64(c, kVRAMMemory, mach_task_self(), &base, &size, kIOMapAnywhere | cache);
    if (kr || !base || !size) {
        fprintf(stderr, "IOConnectMapMemory64 kIOFBVRAMMemory: 0x%x (run as an on-console user's uid, IOConsoleUsers)\n", kr);
        IOServiceClose(c);
        return 1;
    }
    /* height, rowbytes and top + rows are bounded above; only -o can be huge: never add to it. */
    uint64_t frame = height * rowbytes, region_bytes = (top + rows) * rowbytes;
    int refused = 0;
    if (offset > size || frame > size - offset || region_bytes > size - offset) {
        fprintf(stderr, "refused: frame 0x%llx + 0x%llx exceeds the mapping (0x%llx bytes)\n", offset, frame,
                (unsigned long long)size);
        refused = 1;
    } else if (!info && offset == 0 && size >= 2 * frame) {
        fprintf(stderr, "refused: the mapping (0x%llx bytes) is larger than the frame (0x%llx): give the frame's "
                        "offset with -o after checking it (fbwrite info)\n", (unsigned long long)size, frame);
        refused = 1;
    }
    struct timeval tv;
    gettimeofday(&tv, 0);
    uint64_t start = now_ns();
    printf("start %llu wall_us %llu pid %d mode %s class %s map_size %llu offset %llu width %llu height %llu "
           "rowbytes %llu top %llu rows %llu line %llu duration_s %g stop_ms %llu cache %s\n",
           start, (unsigned long long)tv.tv_sec * 1000000ULL + tv.tv_usec, getpid(), mode, cls,
           (unsigned long long)size, offset, width, height, rowbytes, top, rows, line, duration, stop_ms, cache_name);
    fflush(stdout);
    if (info || refused) {
        printf("summary mode=%s passes=0 rows=0 bytes=0 max_row_ns=0 over1ms=0 over200ms=0 stalled=0 "
               "elapsed_ns=0%s\n", mode, refused ? " refused=1" : "");
        IOConnectUnmapMemory64(c, kVRAMMemory, mach_task_self(), base);
        IOServiceClose(c);
        return refused ? 2 : 0;
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);
    volatile uint8_t *region = (volatile uint8_t *)(uintptr_t)base + offset + top * rowbytes;
    const uint64_t words32 = width, words64 = width / 2, stop_ns = stop_ms * 1000000ULL, slow_ns = slow_us * 1000ULL;
    const uint64_t end = start + (uint64_t)(duration * 1e9);
    uint64_t passes = 0, done_rows = 0, bytes = 0, max_ns = 0, over1 = 0, over200 = 0, slow_lines = 0;
    uint64_t tick_at = start + 1000000000ULL, tick_max = 0;
    int stalled = 0;
    while (!stalled && !stop_requested && now_ns() < end) {
        uint32_t colour = 0xff000000u | (uint32_t)((passes * 0x00030507u) & 0x00ffffffu);
        uint64_t moved = scroll ? rows - line : 0;
        for (uint64_t r = 0; r < rows && !stalled; r++) {
            uint64_t t0 = now_ns();
            if (scroll && r < moved) {
                copy_row((volatile uint64_t *)(region + r * rowbytes),
                         (volatile const uint64_t *)(region + (r + line) * rowbytes), words64);
                bytes += 2 * words64 * 8;
            } else {
                fill_row((volatile uint32_t *)(region + r * rowbytes), words32, colour);
                bytes += words32 * 4;
            }
            uint64_t t1 = now_ns(), ns = t1 - t0;
            done_rows++;
            if (ns > max_ns) max_ns = ns;
            if (ns > tick_max) tick_max = ns;
            over1 += ns > 1000000ULL;
            over200 += ns > 200000000ULL;
            if (ns >= slow_ns && slow_lines < kMaxSlowLines) {
                printf("slow %llu pass %llu row %llu ns %llu\n", t0, passes, top + r, ns);
                slow_lines++;
            }
            if (ns > stop_ns) {
                printf("stall %llu pass %llu row %llu ns %llu\n", t0, passes, top + r, ns);
                stalled = 1;
            }
            if (t1 >= tick_at) {
                printf("tick %llu passes %llu rows %llu max_row_ns %llu\n", t1, passes, done_rows, tick_max);
                fflush(stdout);
                tick_max = 0;
                tick_at = t1 + 1000000000ULL;
            }
            if (stop_requested || t1 >= end) break;
        }
        passes++;
        if (pause_us) usleep((useconds_t)(pause_us > 1000000 ? 1000000 : pause_us));
    }
    printf("summary mode=%s passes=%llu rows=%llu bytes=%llu max_row_ns=%llu over1ms=%llu over200ms=%llu "
           "stalled=%d elapsed_ns=%llu\n", mode, passes, done_rows, bytes, max_ns, over1, over200, stalled,
           now_ns() - start);
    fflush(stdout);
    IOConnectUnmapMemory64(c, kVRAMMemory, mach_task_self(), base);
    IOServiceClose(c);
    return stalled ? 3 : 0;
}
