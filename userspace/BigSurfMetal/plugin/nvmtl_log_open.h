// The shared diagnostic log (/tmp/nvmtl.log) is appended to by every Metal client, under different uids
// (WindowServer runs with euid 88 _windowserver, daemons as root, apps as the user). Whoever creates it must leave
// it writable for the others: a file created 0644 by a root process locks WindowServer out for the whole boot.
// Plain C; also included by libdrm's bs_drm_diag.h.
#pragma once
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

// Opens `path` for appending. A file this call creates gets mode 0666 regardless of the umask; an existing file
// keeps its mode. The last component must not be a symbolic link (the default lives in the sticky /tmp).
static inline FILE *nvmtl_log_open(const char *path) {
    int fd = open(path, O_WRONLY | O_APPEND | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666);
    if (fd >= 0) fchmod(fd, 0666);
    else if (errno == EEXIST) fd = open(path, O_WRONLY | O_APPEND | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return NULL;
    FILE *f = fdopen(fd, "a");
    if (!f) close(fd);
    return f;
}
