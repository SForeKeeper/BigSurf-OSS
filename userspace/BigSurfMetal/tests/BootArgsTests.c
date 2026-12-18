// The plugin's boot-args reader (plugin/nvmtl_boot_args.h nvmtl_boot_args_get, nvmtl_boot_once_run) with doubles of
// its two sources: kern.bootargs as a sandbox answers it (EPERM) or not, and BigSurfXe's BSXE_DRM_IOCTL_BOOT_ARGS
// answered from the node (bsxe_boot_args_answer, the kernel's own fill), refused by a BigSurfXe without the query
// (ENOTTY), or unreachable because no DRM file opens (the driver not started).
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/BootArgsTests.c -o BootArgsTests && ./BootArgsTests
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "../plugin/nvmtl_boot_args.h"
#include "../plugin/nvmtl_opt.h"

static const char kBoot[] = "keepsyms=1 bigsurf-metal-opt=0xffff bigsurf-gpu-power=2";

static int sysctl_ok, sysctl_calls;
static int sysctl_double(char *buf, size_t *len)
{
    sysctl_calls++;
    if (!sysctl_ok) { errno = EPERM; return -1; }
    assert(*len >= sizeof kBoot);
    memcpy(buf, kBoot, sizeof kBoot);
    *len = sizeof kBoot;
    return 0;
}

enum { DRIVER_ANSWERS, DRIVER_WITHOUT_QUERY, NO_DRM_FILE };
static int driver = DRIVER_ANSWERS, query_calls;
static int query_double(struct bsxe_boot_args *arg)
{
    query_calls++;
    if (driver == NO_DRM_FILE) return -1;
    if (driver == DRIVER_WITHOUT_QUERY) return ENOTTY;
    assert(arg->size == BSXE_BOOT_ARGS_MAX);
    return bsxe_boot_args_answer(kBoot, arg);
}
static const nvmtl_boot_src src = { sysctl_double, query_double };

static void reset(nvmtl_boot_cache *c, int ok, int drv)
{
    const nvmtl_boot_cache fresh = NVMTL_BOOT_CACHE_INIT;
    *c = fresh;
    sysctl_ok = ok; driver = drv; sysctl_calls = query_calls = 0;
}

int main(void)
{
    nvmtl_boot_cache c;
    char out[NVMTL_BOOT_ARGS_BYTES];

    // A readable sysctl is the answer, kept for the process; the driver is never asked.
    reset(&c, 1, DRIVER_ANSWERS);
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_READ && !strcmp(out, kBoot));
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_READ && !strcmp(out, kBoot));
    assert(sysctl_calls == 1 && query_calls == 0 && c.queries == 0);

    // Sandboxed: the sysctl is refused once and not asked again; the driver's string is the answer, asked once.
    reset(&c, 0, DRIVER_ANSWERS);
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_READ && !strcmp(out, kBoot));
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_READ && !strcmp(out, kBoot));
    assert(sysctl_calls == 1 && query_calls == 1);
    assert(nvmtl_opt_decide(out, NULL) == 0xffffu);

    // A short out buffer gets a cut, terminated copy.
    char small[8];
    assert(nvmtl_boot_args_get(&c, &src, small, sizeof small) == NVMTL_BOOT_READ && !strcmp(small, "keepsym"));

    // Sandboxed and no DRM file yet: undecided, nothing kept; the next call asks the driver again and succeeds.
    reset(&c, 0, NO_DRM_FILE);
    memset(out, 'x', sizeof out);
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_UNDECIDED && out[0] == '\0');
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_UNDECIDED);
    assert(sysctl_calls == 1 && query_calls == 2);
    driver = DRIVER_ANSWERS;
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_READ && !strcmp(out, kBoot));
    assert(sysctl_calls == 1 && query_calls == 3);

    // Sandboxed with a BigSurfXe that has no query: unreadable, final, asked once.
    reset(&c, 0, DRIVER_WITHOUT_QUERY);
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_UNREADABLE && out[0] == '\0');
    assert(nvmtl_boot_args_get(&c, &src, out, sizeof out) == NVMTL_BOOT_UNREADABLE);
    assert(query_calls == 1);

    // A once-decided option (the shape of g_opt, the shader route, the vtdec mode): not latched while undecided,
    // latched from the driver's string once a DRM file opens, never decided again.
    {
        reset(&c, 0, NO_DRM_FILE);
        nvmtl_boot_once_t once = NVMTL_BOOT_ONCE_INIT;
        __block uint32_t opt = 0;
        __block int runs = 0;
        void (^decide)(const char *) = ^(const char *args) { runs++; opt = nvmtl_opt_decide(args, NULL); };
        assert(nvmtl_boot_once_run(&once, &c, &src, decide) == 0 && runs == 0 && opt == 0);
        assert(nvmtl_boot_once_run(&once, &c, &src, decide) == 0 && runs == 0);
        driver = DRIVER_ANSWERS;
        assert(nvmtl_boot_once_run(&once, &c, &src, decide) == 1 && runs == 1 && opt == 0xffffu);
        driver = DRIVER_WITHOUT_QUERY;
        assert(nvmtl_boot_once_run(&once, &c, &src, decide) == 1 && runs == 1 && opt == 0xffffu);
        assert(query_calls == 3);
    }
    // ...and latched as an empty boot line (args NULL) when the driver answers without a string.
    {
        reset(&c, 0, DRIVER_WITHOUT_QUERY);
        nvmtl_boot_once_t once = NVMTL_BOOT_ONCE_INIT;
        __block int runs = 0, saw_null = 0;
        assert(nvmtl_boot_once_run(&once, &c, &src, ^(const char *args) { runs++; saw_null = args == NULL; }) == 1);
        assert(runs == 1 && saw_null);
    }

    puts("BootArgsTests: ok");
    return 0;
}
