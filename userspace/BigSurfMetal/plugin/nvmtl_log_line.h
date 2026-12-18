// Record lines for the shared plugin log (PLAN-rest R3): each line is formatted into a stack buffer and written with
// one write(2) to an O_APPEND descriptor, so lines from several processes appending at once never interleave
// (stdio flushes at its buffer size, mid-line).
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

// The log for appending, created 0666 as nvmtl_log_open does; -1 when it cannot be opened.
static inline int nvmtl_log_fd(const char *path) {
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd >= 0) fchmod(fd, 0666);
    else if (errno == EEXIST) fd = open(path, O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
    return fd;
}
typedef struct { size_t n; char b[2048]; } nvmtl_log_line;
static inline void nvmtl_log_add(nvmtl_log_line *l, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline void nvmtl_log_add(nvmtl_log_line *l, const char *fmt, ...) {
    if (l->n >= sizeof l->b - 1) return;
    va_list a; va_start(a, fmt);
    const int k = vsnprintf(l->b + l->n, sizeof l->b - l->n, fmt, a);
    va_end(a);
    if (k > 0) l->n = l->n + (size_t)k < sizeof l->b - 1 ? l->n + (size_t)k : sizeof l->b - 1;
}
// Writes the line (ending it with a newline if the buffer cut it short) and empties it.
static inline void nvmtl_log_put(int fd, nvmtl_log_line *l) {
    if (!l->n) return;
    if (l->b[l->n - 1] != '\n') l->b[l->n++] = '\n';
    if (fd >= 0) (void)!write(fd, l->b, l->n);
    l->n = 0;
}
