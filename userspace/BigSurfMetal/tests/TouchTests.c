// #110: cache-hit utimes stops for a folder after it is refused (plugin/nvmtl_touch.h).
#include <assert.h>
#include <stdio.h>
#include "../plugin/nvmtl_touch.h"

static int calls, result_errno;
static const char *last;
static int fake(const char *path, const struct timeval *tv) {
    (void)tv; calls++; last = path;
    if (!result_errno) return 0;
    errno = result_errno; return -1;
}
int main(void) {
    nvmtl_touch_set t = {0};
    // Success keeps calling (the warm-up's recency order).
    assert(nvmtl_touch(&t, "/c/ws/spvcache/a", fake) == 0 && nvmtl_touch(&t, "/c/ws/spvcache/a", fake) == 0 && calls == 2);
    // A missing file fails without refusing its folder.
    result_errno = ENOENT;
    assert(nvmtl_touch(&t, "/c/agent/spvcache/gone", fake) == -1 && errno == ENOENT);
    result_errno = 0; calls = 0;
    assert(nvmtl_touch(&t, "/c/agent/spvcache/b", fake) == 0 && calls == 1);
    // The sandbox's EPERM: the first call is made and fails, the folder's later ones are not made.
    result_errno = EPERM; calls = 0;
    assert(nvmtl_touch(&t, "/c/agent/spvcache/b", fake) == -1 && errno == EPERM && calls == 1);
    assert(nvmtl_touch(&t, "/c/agent/spvcache/c", fake) == 1 && calls == 1);
    // Another folder, even one whose name extends the refused one, is still tried.
    result_errno = 0;
    assert(nvmtl_touch(&t, "/c/agent/spvcache2/c", fake) == 0 && calls == 2);
    assert(nvmtl_touch(&t, "/c/agent/c", fake) == 0 && calls == 3);
    assert(nvmtl_touch(&t, "/c/ws/spvcache/a", fake) == 0 && calls == 4 && !strcmp(last, "/c/ws/spvcache/a"));
    // EACCES refuses too.
    result_errno = EACCES; calls = 0;
    assert(nvmtl_touch(&t, "/d/x", fake) == -1 && nvmtl_touch(&t, "/d/y", fake) == 1 && calls == 1);
    // Slots full: further refusing folders are tried every time, the remembered ones are still skipped.
    for (int i = 0; i < NVMTL_TOUCH_DIRS; i++) { char p[32]; snprintf(p, sizeof p, "/f%d/x", i); (void)nvmtl_touch(&t, p, fake); }
    calls = 0;
    assert(nvmtl_touch(&t, "/f7/x", fake) == -1 && nvmtl_touch(&t, "/f7/x", fake) == -1 && calls == 2);
    assert(nvmtl_touch(&t, "/c/agent/spvcache/z", fake) == 1 && calls == 2);
    assert(nvmtl_touch(&t, NULL, fake) == -1 && nvmtl_touch(&t, "", fake) == -1 && calls == 2);
    for (int i = 0; i < NVMTL_TOUCH_DIRS; i++) free(atomic_load(&t.dir[i]));
    printf("PASS TouchTests\n");
    return 0;
}
