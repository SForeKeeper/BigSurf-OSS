// tdr_spool.h (#728): bigsurf-heartbeat's collection of BigSurfXe job-timeout captures.
//
// The kernel keeps one capture (debug.bigsurfxe_tdr_capture: the text once it is complete, "" otherwise) and holds
// later timeouts back until it is cleared (debug.bigsurfxe_tdr_capture_clear=1), as Linux's devcoredump keeps its
// data file until it is written. tdr_spool_step takes a complete capture, writes it to
// <dir>/tdr-capture-<boot uuid>-<seq>.txt durably (temporary file, F_FULLFSYNC, rename, directory fsync), and only
// then clears it: a failed write leaves the capture in the kernel for the next round. <seq> is the kernel's seq= of
// the capture, so a rewrite after a crash between write and clear lands on the same name. The directory keeps at
// most `keep` capture files; the oldest (mtime, then name) are removed before a new one is written.
//
// The sysctl access is the read/clear seam, so host tests drive this file with doubles.
#ifndef BIGSURF_TDR_SPOOL_H
#define BIGSURF_TDR_SPOOL_H

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define TDR_SPOOL_PREFIX "tdr-capture-"
#define TDR_SPOOL_MAX_TEXT 8192  // the kernel handler's buffer; captures are at most 3.7 KB

struct tdr_spool {
    const char *dir;
    const char *boot;  // kern.bootsessionuuid
    unsigned keep;     // at most this many capture files in dir
    // Fills buf with the capture text and its length (0: none complete); errno-style result, ENOENT: no sysctl.
    int (*read)(void *ctx, char *buf, size_t size, size_t *len);
    int (*clear)(void *ctx);  // errno-style
    void *ctx;
};

enum tdr_spool_result {
    TDR_SPOOL_NONE,          // no complete capture
    TDR_SPOOL_ABSENT,        // the sysctl does not exist (BigSurfXe not loaded)
    TDR_SPOOL_READ_FAILED,
    TDR_SPOOL_WRITE_FAILED,  // nothing cleared
    TDR_SPOOL_CLEAR_FAILED,  // file written, the kernel still holds the capture
    TDR_SPOOL_WRITTEN,       // file written and capture cleared
};

struct tdr_spool_report {
    char path[1024];
    unsigned long long seq;
    size_t bytes;
    unsigned removed;  // old files removed by the bound
    int err;
};

// seq= from the capture's first line; 0 when it has none.
static unsigned long long tdr_spool_seq(const char *text) {
    const char *eol = strchr(text, '\n');
    const char *p = strstr(text, " seq=");
    if (!p || (eol && p > eol)) return 0;
    return strtoull(p + 5, NULL, 10);
}

static int tdr_spool_is_capture(const char *name) {
    size_t n = strlen(name);
    return strncmp(name, TDR_SPOOL_PREFIX, sizeof TDR_SPOOL_PREFIX - 1) == 0 && n > 4 &&
           strcmp(name + n - 4, ".txt") == 0;
}

// Removes the oldest capture files other than `except` until at most `limit` remain; returns the count removed.
static unsigned tdr_spool_prune(const char *dir, const char *except, unsigned limit) {
    unsigned removed = 0;
    for (;;) {
        DIR *d = opendir(dir);
        if (!d) return removed;
        unsigned count = 0;
        char oldest[256] = "";
        struct timespec oldestTime = {0, 0};
        struct dirent *e;
        while ((e = readdir(d))) {
            if (!tdr_spool_is_capture(e->d_name) || strcmp(e->d_name, except) == 0) continue;
            char path[1024];
            struct stat st;
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            if (lstat(path, &st) || !S_ISREG(st.st_mode)) continue;
            ++count;
            if (!oldest[0] || st.st_mtimespec.tv_sec < oldestTime.tv_sec ||
                (st.st_mtimespec.tv_sec == oldestTime.tv_sec &&
                 (st.st_mtimespec.tv_nsec < oldestTime.tv_nsec ||
                  (st.st_mtimespec.tv_nsec == oldestTime.tv_nsec && strcmp(e->d_name, oldest) < 0)))) {
                snprintf(oldest, sizeof oldest, "%s", e->d_name);
                oldestTime = st.st_mtimespec;
            }
        }
        closedir(d);
        if (count <= limit) return removed;
        char path[1024];
        snprintf(path, sizeof path, "%s/%s", dir, oldest);
        if (unlink(path)) return removed;
        ++removed;
    }
}

// Number of capture files in dir.
static unsigned tdr_spool_count(const char *dir) {
    unsigned count = 0;
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d)))
        if (tdr_spool_is_capture(e->d_name)) ++count;
    closedir(d);
    return count;
}

static int tdr_spool_sync(int fd) {
#ifdef F_FULLFSYNC
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
#endif
    return fsync(fd) ? errno : 0;
}

// Writes text to dir/name through a temporary file; 0 once file and directory entry are on the disk.
static int tdr_spool_write(const char *dir, const char *name, const char *text, size_t len) {
    char tmp[1024], path[1024];
    snprintf(tmp, sizeof tmp, "%s/.%s.tmp", dir, name);
    snprintf(path, sizeof path, "%s/%s", dir, name);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0644);
    if (fd < 0) return errno;
    int err = 0;
    for (size_t done = 0; done < len && !err;) {
        ssize_t n = write(fd, text + done, len - done);
        if (n > 0) done += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else err = n < 0 ? errno : EIO;
    }
    if (!err) err = tdr_spool_sync(fd);
    if (close(fd) && !err) err = errno;
    if (!err && rename(tmp, path)) err = errno;
    if (err) {
        unlink(tmp);
        return err;
    }
    int dfd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dfd < 0) return errno;
    err = tdr_spool_sync(dfd);
    close(dfd);
    return err;
}

static enum tdr_spool_result tdr_spool_step(const struct tdr_spool *s, struct tdr_spool_report *r) {
    static char text[TDR_SPOOL_MAX_TEXT];
    size_t len = 0;
    memset(r, 0, sizeof *r);
    r->err = s->read(s->ctx, text, sizeof text - 1, &len);
    if (r->err == ENOENT) return TDR_SPOOL_ABSENT;
    if (r->err) return TDR_SPOOL_READ_FAILED;
    if (len >= sizeof text) len = sizeof text - 1;
    text[len] = '\0';
    len = strlen(text);  // the sysctl string ends in a NUL
    if (len == 0) return TDR_SPOOL_NONE;
    r->seq = tdr_spool_seq(text);
    r->bytes = len;
    char name[256];
    snprintf(name, sizeof name, TDR_SPOOL_PREFIX "%s-%llu.txt", s->boot, r->seq);
    snprintf(r->path, sizeof r->path, "%s/%s", s->dir, name);
    r->removed = tdr_spool_prune(s->dir, name, s->keep ? s->keep - 1 : 0);
    r->err = tdr_spool_write(s->dir, name, text, len);
    if (r->err) return TDR_SPOOL_WRITE_FAILED;
    r->err = s->clear(s->ctx);
    return r->err ? TDR_SPOOL_CLEAR_FAILED : TDR_SPOOL_WRITTEN;
}

#endif
