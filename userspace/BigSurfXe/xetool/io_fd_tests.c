/*
 * Host test of io_fd.c's production sysctl parser. The scripted sysctl serves the three fixed BigSurfXeUapi binary
 * layouts so an older installed kext and the current kext take the same parser path without opening a device or
 * consulting the lagged registry fallback. Values encode their index; this checks the layout boundary and every name.
 */
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define sysctlbyname fake_sysctlbyname

#define V1_COUNT 31u
#define V2_COUNT 33u
#define V3_COUNT 36u
#define MALLOC_TABLE_BYTES (8u + 16u * 32u)

static uint8_t record[8u + V3_COUNT * 8u + MALLOC_TABLE_BYTES];
static size_t record_len;

static int fake_sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen)
{
    (void)newp;
    (void)newlen;
    if (strcmp(name, "debug.bigsurfxe_uapi_stats") != 0 || !oldp || !oldlenp || *oldlenp < record_len) {
        errno = ENOENT;
        return -1;
    }
    memcpy(oldp, record, record_len);
    *oldlenp = record_len;
    return 0;
}

#include "io_fd.c"

static unsigned pass_count, fail_count;

#define CHECK_EQ(a, b)                                                                                                 \
    do {                                                                                                               \
        long long got_ = (long long)(a), want_ = (long long)(b);                                                       \
        if (got_ == want_) {                                                                                           \
            pass_count++;                                                                                              \
        } else {                                                                                                       \
            fail_count++;                                                                                              \
            fprintf(stderr, "FAIL %s:%d: %s = %lld, want %lld\n", __FILE__, __LINE__, #a, got_, want_);              \
        }                                                                                                              \
    } while (0)

#define CHECK_NAME(index, expected)                                                                                    \
    do {                                                                                                               \
        if (strcmp(stats.items[index].name, expected) == 0) {                                                         \
            pass_count++;                                                                                              \
        } else {                                                                                                       \
            fail_count++;                                                                                              \
            fprintf(stderr, "FAIL %s:%d: name[%u] = %s, want %s\n", __FILE__, __LINE__, (unsigned)(index),           \
                    stats.items[index].name, expected);                                                                \
        }                                                                                                              \
    } while (0)

static void make_record(uint32_t version, unsigned count)
{
    memset(record, 0, sizeof(record));
    record_len = 8u + (size_t)count * 8u + MALLOC_TABLE_BYTES;
    uint32_t size = (uint32_t)record_len;
    memcpy(record, &version, sizeof(version));
    memcpy(record + 4, &size, sizeof(size));
    for (unsigned i = 0; i < count; i++) {
        uint64_t value = 1000u + i;
        memcpy(record + 8u + (size_t)i * 8u, &value, sizeof(value));
    }
}

static void check_layout(uint32_t version, unsigned count)
{
    make_record(version, count);
    struct bsxe_stats stats;
    memset(&stats, 0xa5, sizeof(stats));
    const int rc = sysctl_stats(&stats);
    CHECK_EQ(rc, 0);
    if (rc)
        return;
    CHECK_EQ(stats.count, count);
    CHECK_EQ(stats.lag_ms, 0);
    for (unsigned i = 0; i < count; i++)
        CHECK_EQ(stats.items[i].value, 1000u + i);
    CHECK_NAME(0, "opens-live");
    CHECK_NAME(23, "gt-resets");
    if (version >= 2) {
        CHECK_NAME(31, "suballocs");
        CHECK_NAME(32, "suballoc-fences");
    }
    if (version >= 3) {
        CHECK_NAME(33, "engine-resets");
        CHECK_NAME(34, "engine-reset-failures");
        CHECK_NAME(35, "gt-reset-failures");
    }
}

int main(void)
{
    struct bsxe_stats stats;
    check_layout(1, V1_COUNT);
    check_layout(2, V2_COUNT);
    check_layout(3, V3_COUNT);

    make_record(4, V3_COUNT);
    CHECK_EQ(sysctl_stats(&stats), ENOENT);

    printf("{\"PASS\":%u,\"FAIL\":%u}\n", pass_count, fail_count);
    return fail_count ? 1 : 0;
}
