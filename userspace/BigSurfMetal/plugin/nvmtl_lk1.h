#ifndef NVMTL_LK1_H
#define NVMTL_LK1_H
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

// The library key memo's record (aircache/lk1-<path hash>.bin): the stat of the file when its content key was taken,
// a hash of its first and last 64 KiB, and the key (SHA-256 of the whole file). PLAN-icons IC-3: st_dev is recorded
// but not compared. A system file's record was stored again in every boot although the file did not change.
typedef struct { char magic[8]; uint64_t dev, ino, size; int64_t mts, mtn, cts, ctn; uint8_t edge[32], key[32]; } nvmtl_lk1_rec;
#define NVMTL_LK1_MAGIC "NVLK1\0\0\0"

enum {
    NVMTL_LK1_BAD = 1u << 0,      // not a record: wrong size or magic
    NVMTL_LK1_INO = 1u << 1, NVMTL_LK1_SIZE = 1u << 2, NVMTL_LK1_MTIME = 1u << 3, NVMTL_LK1_MTIME_NS = 1u << 4,
    NVMTL_LK1_CTIME = 1u << 5, NVMTL_LK1_EDGE = 1u << 6,
    NVMTL_LK1_DEV = 1u << 7,      // reported, never refuses a record
};
// The fields of the record bytes that differ from the file now (a bit set of NVMTL_LK1_*).
static inline unsigned nvmtl_lk1_diff(const void *bytes, size_t len, const struct stat *st, const uint8_t edge[32]) {
    nvmtl_lk1_rec r;
    if (!bytes || len != sizeof r) return NVMTL_LK1_BAD;
    memcpy(&r, bytes, sizeof r);
    if (memcmp(r.magic, NVMTL_LK1_MAGIC, 8)) return NVMTL_LK1_BAD;
    unsigned d = 0;
    if (r.dev != (uint64_t)st->st_dev) d |= NVMTL_LK1_DEV;
    if (r.ino != (uint64_t)st->st_ino) d |= NVMTL_LK1_INO;
    if (r.size != (uint64_t)st->st_size) d |= NVMTL_LK1_SIZE;
    if (r.mts != st->st_mtimespec.tv_sec) d |= NVMTL_LK1_MTIME;
    if (r.mtn != st->st_mtimespec.tv_nsec) d |= NVMTL_LK1_MTIME_NS;
    if (r.cts != st->st_ctimespec.tv_sec || r.ctn != st->st_ctimespec.tv_nsec) d |= NVMTL_LK1_CTIME;
    if (memcmp(r.edge, edge, sizeof r.edge)) d |= NVMTL_LK1_EDGE;
    return d;
}
// The record answers for the file: inode, size, mtime, ctime and the edge hash equal; the device is not compared.
// ignore: further bits a test option leaves out.
static inline int nvmtl_lk1_matches(const void *bytes, size_t len, const struct stat *st, const uint8_t edge[32], unsigned ignore) {
    return !(nvmtl_lk1_diff(bytes, len, st, edge) & ~(NVMTL_LK1_DEV | (ignore & ~NVMTL_LK1_BAD)));
}
static inline void nvmtl_lk1_record(nvmtl_lk1_rec *r, const struct stat *st, const uint8_t edge[32], const uint8_t key[32]) {
    memset(r, 0, sizeof *r); memcpy(r->magic, NVMTL_LK1_MAGIC, 8);
    r->dev = (uint64_t)st->st_dev; r->ino = (uint64_t)st->st_ino; r->size = (uint64_t)st->st_size;
    r->mts = st->st_mtimespec.tv_sec; r->mtn = st->st_mtimespec.tv_nsec; r->cts = st->st_ctimespec.tv_sec; r->ctn = st->st_ctimespec.tv_nsec;
    memcpy(r->edge, edge, 32); memcpy(r->key, key, 32);
}
// #110: a record taken in this process answers for the file again while every stat field, the device included, is
// equal. ctime moves with every write to the file, so the edge hash is not taken again for it.
static inline int nvmtl_lk1_same_file(const nvmtl_lk1_rec *r, const struct stat *st) {
    return nvmtl_lk1_diff(r, sizeof *r, st, r->edge) == 0;
}
// The names of the bits set in d, comma-separated, into out.
static inline const char *nvmtl_lk1_names(unsigned d, char *out, size_t n) {
    static const char *const names[] = { "record", "ino", "size", "mtime", "mtime_ns", "ctime", "edge", "dev" };
    size_t at = 0; if (n) out[0] = 0;
    for (unsigned i = 0; i < sizeof names / sizeof *names; ++i)
        if (d & (1u << i) && at < n) {
            const int w = snprintf(out + at, n - at, "%s%s", at ? "," : "", names[i]);
            if (w > 0) at += (size_t)w;
        }
    return out;
}
#endif
