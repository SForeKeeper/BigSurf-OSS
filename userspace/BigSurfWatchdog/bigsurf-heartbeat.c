// bigsurf-heartbeat: root LaunchDaemon that feeds kern.bigsurf_watchdog (#113).
//
// Every 10 s one round checks, in order: the disk (write and fsync a small file
// on the data volume), the network stack (UDP datagram to itself over
// loopback), launchd (a bootstrap lookup it must answer) and process creation
// (posix_spawn /usr/bin/true). The kernel learns which phase it entered before
// each check and gets a beat only after all four pass, so a check that hangs or
// keeps failing lets the kext's timeout run out; the panic then names the phase.
// SIGTERM (shutdown, launchctl bootout) disarms the watchdog until the next beat.
//
// After each round it also collects BigSurfXe's job-timeout capture (#728, tdr_spool.h): a complete
// debug.bigsurfxe_tdr_capture is written to /Library/Logs/BigSurf/xe-tdr/tdr-capture-<boot uuid>-<seq>.txt with a
// full fsync and only then cleared (debug.bigsurfxe_tdr_capture_clear=1), so the next timeout can be captured; at most
// 16 files are kept. Without kern.bigsurf_watchdog only the capture collection runs.
#include <errno.h>
#include <fcntl.h>
#include <mach/mach.h>
#include <netinet/in.h>
#include <servers/bootstrap.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "tdr_spool.h"

#define INTERVAL_S 10
#define TDR_DIR_PARENT "/Library/Logs/BigSurf"
#define TDR_DIR TDR_DIR_PARENT "/xe-tdr"
#define TDR_KEEP 16
#define FAILURE_FLAG 0x10000

extern char **environ;
static volatile sig_atomic_t stopping;
// mtime and content survive a hard reset: the time of the last round that wrote.
static const char HeartbeatFile[] = "/private/var/db/bigsurf-heartbeat";

static int tell(int value) { return sysctlbyname("kern.bigsurf_watchdog.beat", NULL, NULL, &value, sizeof value); }

static int disk(void) {
    int fd = open(HeartbeatFile, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);
    int err = 0;
    if (fd < 0) {
        err = errno;
    } else {
        char line[32];
        int n = snprintf(line, sizeof line, "%020lld\n", (long long)time(NULL));
        if (pwrite(fd, line, (size_t)n, 0) != n) err = errno;
        else if (fsync(fd)) err = errno;
        close(fd);
    }
    // A full volume still answered: that is progress, not a stall.
    return err == ENOSPC || err == EDQUOT ? 0 : err;
}

static int net(unsigned round) {
    int s = socket(AF_INET, SOCK_DGRAM, 0);
    if (s < 0) return errno;
    struct sockaddr_in address = {.sin_len = sizeof address, .sin_family = AF_INET,
                                  .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof address;
    struct timeval timeout = {5, 0};
    unsigned got = 0;
    int err = 0;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) ||
        bind(s, (struct sockaddr *)&address, sizeof address) ||
        getsockname(s, (struct sockaddr *)&address, &length)) {
        err = errno;
    } else if (sendto(s, &round, sizeof round, 0, (struct sockaddr *)&address, sizeof address) != sizeof round) {
        err = errno;
    } else {
        ssize_t n = recv(s, &got, sizeof got, 0);
        if (n < 0) err = errno;
        else if (n != sizeof got || got != round) err = EPROTO;
    }
    close(s);
    return err;
}

static int launchd(void) {
    mach_port_t port = MACH_PORT_NULL;
    if (bootstrap_look_up(bootstrap_port, "com.apple.system.notification_center", &port) != KERN_SUCCESS)
        return ESRCH;
    mach_port_deallocate(mach_task_self(), port);
    return 0;
}

static int spawn(void) {
    char *const argv[] = {"/usr/bin/true", NULL};
    pid_t pid;
    int status = 0, err = posix_spawn(&pid, argv[0], NULL, NULL, argv, environ);
    if (err) return err;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return errno;
    return WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : ECHILD;
}

static void onTerm(int signal) { (void)signal; stopping = 1; }

static int tdrRead(void *ctx, char *buf, size_t size, size_t *len) {
    (void)ctx;
    *len = size;
    if (sysctlbyname("debug.bigsurfxe_tdr_capture", buf, len, NULL, 0)) return errno;
    return 0;
}

static int tdrClear(void *ctx) {
    (void)ctx;
    int one = 1;
    return sysctlbyname("debug.bigsurfxe_tdr_capture_clear", NULL, NULL, &one, sizeof one) ? errno : 0;
}

static void tdrDir(void) {
    mkdir(TDR_DIR_PARENT, 0755);
    mkdir(TDR_DIR, 0755);
}

// One poll per round: a few bytes when no capture is kept. Logs the first poll's state, then only changes and
// captures (an empty first poll would otherwise never be logged: it equals the starting state).
static void tdrPoll(const struct tdr_spool *spool, unsigned *written) {
    static enum tdr_spool_result last = TDR_SPOOL_NONE;
    static int lastErr, polled;
    struct tdr_spool_report r;
    enum tdr_spool_result result = tdr_spool_step(spool, &r);
    if (result == TDR_SPOOL_WRITE_FAILED && r.err == ENOENT) tdrDir();
    if (result == TDR_SPOOL_WRITTEN) {
        ++*written;
        fprintf(stderr, "bigsurf-heartbeat: tdr capture seq=%llu written to %s (%zu bytes, %u old removed), cleared; "
                "%u this boot\n", r.seq, r.path, r.bytes, r.removed, *written);
    } else if (!polled || result != last || r.err != lastErr) {
        switch (result) {
        case TDR_SPOOL_NONE:
            fprintf(stderr, "bigsurf-heartbeat: tdr poll: debug.bigsurfxe_tdr_capture present, no capture kept; "
                    "%u written this boot\n", *written);
            break;
        case TDR_SPOOL_ABSENT:
            fprintf(stderr, "bigsurf-heartbeat: tdr poll: debug.bigsurfxe_tdr_capture absent\n");
            break;
        case TDR_SPOOL_READ_FAILED:
            fprintf(stderr, "bigsurf-heartbeat: tdr poll: read failed: %s\n", strerror(r.err));
            break;
        case TDR_SPOOL_WRITE_FAILED:
            fprintf(stderr, "bigsurf-heartbeat: tdr capture seq=%llu: write of %s failed: %s; kept in the kernel\n",
                    r.seq, r.path, strerror(r.err));
            break;
        case TDR_SPOOL_CLEAR_FAILED:
            fprintf(stderr, "bigsurf-heartbeat: tdr capture seq=%llu written to %s, clear failed: %s\n", r.seq,
                    r.path, strerror(r.err));
            break;
        case TDR_SPOOL_WRITTEN:
            break;
        }
    }
    last = result;
    lastErr = r.err;
    polled = 1;
}

int main(void) {
    size_t size = 0;
    const int watchdog = sysctlbyname("kern.bigsurf_watchdog.status", NULL, &size, NULL, 0) == 0;
    if (!watchdog)
        fprintf(stderr, "bigsurf-heartbeat: kern.bigsurf_watchdog is absent (%s); collecting tdr captures only\n",
                strerror(errno));
    char boot[64] = "unknown-boot";
    size = sizeof boot;
    if (sysctlbyname("kern.bootsessionuuid", boot, &size, NULL, 0)) snprintf(boot, sizeof boot, "unknown-boot");
    tdrDir();
    const struct tdr_spool spool = {.dir = TDR_DIR, .boot = boot, .keep = TDR_KEEP, .read = tdrRead,
                                    .clear = tdrClear};
    unsigned tdrWritten = 0;
    fprintf(stderr, "bigsurf-heartbeat: boot %s: tdr capture poll every %d s into %s (%u files, at most %d)\n", boot,
            INTERVAL_S, TDR_DIR, tdr_spool_count(TDR_DIR), TDR_KEEP);
    struct sigaction action = {.sa_handler = onTerm};  // no SA_RESTART: the sleep ends at once
    sigaction(SIGTERM, &action, NULL);
    signal(SIGPIPE, SIG_IGN);
    int lastPhase = 0, lastErr = 0;
    for (unsigned round = 1; !stopping; ++round) {
        int phase, err = 0;
        for (phase = 1; watchdog && phase <= 4 && !err; ++phase) {
            if (tell(phase) && !lastErr) fprintf(stderr, "bigsurf-heartbeat: sysctl write failed: %s\n", strerror(errno));
            err = phase == 1 ? disk() : phase == 2 ? net(round) : phase == 3 ? launchd() : spawn();
        }
        --phase;
        if (watchdog && err) {
            tell(FAILURE_FLAG | phase << 12 | (err & 0xfff));
            if (phase != lastPhase || err != lastErr)
                fprintf(stderr, "bigsurf-heartbeat: round %u: phase %d failed: %s\n", round, phase, strerror(err));
            lastPhase = phase; lastErr = err;
        } else if (watchdog) {
            tell(0);
            if (lastErr) fprintf(stderr, "bigsurf-heartbeat: round %u: all checks pass again\n", round);
            lastPhase = lastErr = 0;
        }
        tdrPoll(&spool, &tdrWritten);
        struct timespec rest = {INTERVAL_S, 0};
        while (!stopping && nanosleep(&rest, &rest) && errno == EINTR) {}
    }
    if (!watchdog) return 0;
    int one = 1;
    sysctlbyname("kern.bigsurf_watchdog.stop", NULL, NULL, &one, sizeof one);
    fprintf(stderr, "bigsurf-heartbeat: SIGTERM: watchdog disarmed until the next beat\n");
    return 0;
}
