#ifndef NVMTL_LOGIN_TRIAL_H
#define NVMTL_LOGIN_TRIAL_H

#include <errno.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include "nvmtl_early.h"

// #368: the same ID names the cold and warm boots of one WindowServer trial.
#define NVMTL_LOGIN_TRIAL_KEY "bigsurf-spirv-login="
enum { NVMTL_LOGIN_ID_LEN = 16, NVMTL_LOGIN_SECONDS = 120, NVMTL_LOGIN_EVENTS = 8192 };

static inline int nvmtl_login_trial_id(const char *args, char id[NVMTL_LOGIN_ID_LEN + 1])
{
    const char *value = nvmtl_early_boot_value(args, NVMTL_LOGIN_TRIAL_KEY);
    if (!value) return 0;
    const size_t n = strspn(value, "0123456789abcdef");
    if (n != NVMTL_LOGIN_ID_LEN || (value[n] && !strchr(" \t\n", value[n]))) return -1;
    memcpy(id, value, n);
    id[n] = '\0';
    return 1;
}

// A pre-existing directory can only be reused by the same user. Reject symlinks.
static inline int nvmtl_login_trial_dir(const char *path)
{
    if (mkdir(path, 0700) == 0) return 1;
    if (errno != EEXIST) return -1;
    struct stat st;
    if (lstat(path, &st) < 0 || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 077) || access(path, W_OK | X_OK) != 0) return -1;
    return 0;
}

#endif
