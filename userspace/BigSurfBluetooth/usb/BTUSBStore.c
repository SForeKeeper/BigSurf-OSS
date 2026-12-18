/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "BTUSBStore.h"
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/acl.h>
#include <sys/stat.h>
#include <unistd.h>

/* Mode bits do not rule out macOS ACL grants: reject extended allow entries. */
static int private_acl(int fd) {
    acl_t acl = acl_get_fd_np(fd, ACL_TYPE_EXTENDED);
    if (!acl)
        return errno == ENOENT;
    acl_entry_t entry;
    int next = ACL_FIRST_ENTRY, ok = 1, status;
    while ((status = acl_get_entry(acl, next, &entry)) == 0) {
        acl_tag_t tag;
        if (acl_get_tag_type(entry, &tag) || tag == ACL_EXTENDED_ALLOW) {
            ok = 0;
            break;
        }
        next = ACL_NEXT_ENTRY;
    }
    if (status < 0 && errno != EINVAL)
        ok = 0;
    acl_free(acl);
    return ok;
}
static int ancestor_ok(int fd) {
    struct stat s;
    return !fstat(fd, &s) && S_ISDIR(s.st_mode) && (s.st_uid == 0 || s.st_uid == geteuid()) &&
           !(s.st_mode & 0022) && private_acl(fd);
}
static int private_dir_ok(int fd) {
    struct stat s;
    return !fstat(fd, &s) && S_ISDIR(s.st_mode) && s.st_uid == geteuid() && (s.st_mode & 07777) == 0700 &&
           private_acl(fd);
}
static int private_file_ok(int fd) {
    struct stat s;
    return !fstat(fd, &s) && S_ISREG(s.st_mode) && s.st_uid == geteuid() && (s.st_mode & 07777) == 0600 &&
           s.st_nlink == 1 && private_acl(fd);
}
static int name_ok(const char *name) {
    size_t n = strnlen(name, 65);
    if (!n || n > 64 || name[0] == '.')
        return 0;
    for (size_t i = 0; i < n; ++i)
        if (!((name[i] >= 'a' && name[i] <= 'z') || (name[i] >= '0' && name[i] <= '9') || name[i] == '-'))
            return 0;
    return 1;
}
int btusb_store_open(const char *root) {
    if (!root || root[0] != '/' || strnlen(root, PATH_MAX) >= PATH_MAX)
        return -1;
    int fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    const char *p = root + 1;
    while (*p) {
        const char *end = strchr(p, '/');
        size_t n = end ? (size_t)(end - p) : strlen(p);
        if (!ancestor_ok(fd) || !n || n > NAME_MAX || (n == 1 && p[0] == '.') ||
            (n == 2 && p[0] == '.' && p[1] == '.')) {
            close(fd);
            return -1;
        }
        char component[NAME_MAX + 1];
        memcpy(component, p, n);
        component[n] = 0;
        int next = openat(fd, component, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        close(fd);
        fd = next;
        if (fd < 0)
            return -1;
        if (!end || !end[1])
            break;
        p = end + 1;
    }
    if (!ancestor_ok(fd)) {
        close(fd);
        return -1;
    }
    if (mkdirat(fd, BTUSB_STATE_SUBDIR, 0700) && errno != EEXIST) {
        close(fd);
        return -1;
    }
    int state = openat(fd, BTUSB_STATE_SUBDIR, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    close(fd);
    if (state < 0)
        return -1;
    if (!private_dir_ok(state)) {
        close(state);
        return -1;
    }
    return state;
}
int btusb_store_read(int dir, const char *name, char *text, size_t capacity, int *absent) {
    if (absent)
        *absent = 0;
    if (!text || capacity < 2 || !name_ok(name) || !private_dir_ok(dir))
        return -1;
    text[0] = 0;
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno == ENOENT && absent)
            *absent = 1;
        return -1;
    }
    size_t used = 0;
    int ok = private_file_ok(fd);
    while (ok && used < capacity - 1) {
        ssize_t n = read(fd, text + used, capacity - 1 - used);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0)
            ok = 0;
        if (n <= 0)
            break;
        used += (size_t)n;
    }
    char extra;
    if (ok && used == capacity - 1 && read(fd, &extra, 1) != 0)
        ok = 0; /* oversized */
    close(fd);
    text[ok ? used : 0] = 0;
    return ok && used && !memchr(text, 0, used) ? 0 : -1;
}
int btusb_store_write(int dir, const char *name, const char *text) {
    size_t length = text ? strlen(text) : 0;
    if (!name_ok(name) || !length || !private_dir_ok(dir))
        return -1;
    int existing = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (existing >= 0) {
        int ok = private_file_ok(existing);
        close(existing);
        if (!ok)
            return -1; /* never silently replace an unexpected entry */
    } else if (errno != ENOENT)
        return -1;
    uint8_t random[8];
    arc4random_buf(random, sizeof(random));
    char temporary[32] = ".new-";
    for (size_t i = 0; i < sizeof(random); ++i)
        (void)snprintf(temporary + 5 + i * 2, 3, "%02x", random[i]);
    int fd = openat(dir, temporary, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0)
        return -1;
    int ok = !fchmod(fd, 0600);
    size_t written = 0;
    while (ok && written < length) {
        ssize_t n = write(fd, text + written, length - written);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            ok = 0;
        else
            written += (size_t)n;
    }
    if (ok)
        ok = !fsync(fd);
    if (close(fd))
        ok = 0;
    if (ok)
        ok = !renameat(dir, temporary, dir, name);
    if (!ok)
        (void)unlinkat(dir, temporary, 0);
    if (ok)
        ok = !fsync(dir);
    return ok ? 0 : -1;
}
int btusb_store_remove(int dir, const char *name) {
    if (!name_ok(name) || !private_dir_ok(dir))
        return -1;
    return unlinkat(dir, name, 0) && errno != ENOENT ? -1 : 0;
}
void btusb_address_text(const uint8_t a[6], char out[18]) {
    (void)snprintf(out, 18, "%02X:%02X:%02X:%02X:%02X:%02X", a[5], a[4], a[3], a[2], a[1], a[0]);
}
static int hex(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    return -1;
}
int btusb_address_parse(const char *s, uint8_t a[6]) {
    if (!s)
        return -1;
    uint8_t t[6];
    for (unsigned i = 0; i < 6; ++i) {
        int h = hex(s[3 * i]), l = h < 0 ? -1 : hex(s[3 * i + 1]);
        if (h < 0 || l < 0 || (i < 5 && s[3 * i + 2] != ':'))
            return -1;
        t[5 - i] = (uint8_t)(h << 4 | l);
    }
    memcpy(a, t, 6);
    return 0;
}
int btusb_static_random_valid(const uint8_t a[6]) {
    if ((a[5] & 0xc0) != 0xc0)
        return 0;
    unsigned nonzero = a[5] & 0x3f, notone = (a[5] & 0x3f) != 0x3f;
    for (unsigned i = 0; i < 5; ++i) {
        nonzero |= a[i];
        notone |= a[i] != 0xff;
    }
    return nonzero && notone;
}
void btusb_static_random_generate(uint8_t a[6]) {
    do {
        arc4random_buf(a, 6);
        a[5] = (uint8_t)((a[5] & 0x3f) | 0xc0);
    } while (!btusb_static_random_valid(a));
}
int btusb_store_random_address(int dir, uint8_t a[6], const char **how) {
    char text[32];
    int absent = 0;
    if (!btusb_store_read(dir, BTUSB_STORE_RANDOM, text, sizeof(text), &absent) && strlen(text) == 18 &&
        text[17] == '\n' && !btusb_address_parse(text, a) && btusb_static_random_valid(a)) {
        *how = "reused";
        return 0;
    }
    *how = absent ? "created" : "replaced";
    btusb_static_random_generate(a);
    btusb_address_text(a, text);
    text[17] = '\n';
    text[18] = 0;
    return btusb_store_write(dir, BTUSB_STORE_RANDOM, text);
}
/* "XX:XX:XX:XX:XX:XX random bonded\n": an address and state, never keys.
 * stale-repair-ready is a complete causal 0x06/0x16 event not yet consumed by
 * an automatic connection request; the older bonded/stale forms stay valid. */
int btusb_store_load_keyboard(int dir, struct btusb_keyboard_record *r) {
    memset(r, 0, sizeof(*r));
    char text[64];
    if (btusb_store_read(dir, BTUSB_STORE_KEYBOARD, text, sizeof(text), NULL) || strlen(text) < 18 ||
        text[17] != ' ' || btusb_address_parse(text, r->address))
        return -1;
    const char *rest = text + 18;
    if (!strncmp(rest, "random ", 7))
        r->type = 1;
    else if (strncmp(rest, "public ", 7))
        return -1;
    rest += 7;
    if (!strcmp(rest, "bonded\n"))
        r->stale = 0;
    else if (!strcmp(rest, "stale\n"))
        r->stale = 1;
    else if (!strcmp(rest, "stale-repair-ready\n"))
        r->stale = r->repairReady = 1;
    else
        return -1;
    r->valid = 1;
    return 0;
}
int btusb_store_save_keyboard(int dir, const struct btusb_keyboard_record *r) {
    if (!r->valid)
        return btusb_store_remove(dir, BTUSB_STORE_KEYBOARD);
    char address[18], text[64];
    btusb_address_text(r->address, address);
    const char *state = r->repairReady ? "stale-repair-ready" : r->stale ? "stale" : "bonded";
    (void)snprintf(text, sizeof(text), "%s %s %s\n", address, r->type ? "random" : "public", state);
    return btusb_store_write(dir, BTUSB_STORE_KEYBOARD, text);
}
