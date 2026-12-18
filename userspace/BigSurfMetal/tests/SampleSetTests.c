// #763: the sampled-surface set the BigSurfEncode record carries (plugin/nvmtl_samples.h): one entry per IOSurface a
// command buffer reads, duplicates dropped, a fixed size with an overflow mark, sizes clamped, the IOSurface name kept
// up to the field. Host build and run:
//   xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/SampleSetTests.c -o SampleSetTests
//   ./SampleSetTests
#include <assert.h>
#include <stdint.h>
#include <string.h>

#include "../plugin/nvmtl_samples.h"

int main(void)
{
    nvmtl_samples x;
    nvmtl_samples_reset(&x);
    assert(x.n == 0 && x.overflow == 0);

    assert(nvmtl_samples_add(&x, 0, 0, 1, 1, "zero") == -1);                 // no IOSurface: not an entry
    assert(nvmtl_samples_add(&x, 11, 0x42475241u, 2880, 1920, "WS:display") == 0);
    assert(nvmtl_samples_add(&x, 11, 0, 1, 1, "dup") == -1);                 // one entry per IOSurface
    assert(x.n == 1 && x.s[0].id == 11 && x.s[0].fcc == 0x42475241u);
    assert(x.s[0].w == 2880 && x.s[0].h == 1920 && !strcmp(x.s[0].name, "WS:display"));

    char longname[80];
    memset(longname, 'A', sizeof longname - 1);
    longname[sizeof longname - 1] = 0;
    assert(nvmtl_samples_add(&x, 12, 0, 70000, 70000, longname) == 1);       // sizes clamp to uint16
    assert(x.s[1].w == 65535 && x.s[1].h == 65535);
    assert(strlen(x.s[1].name) == NVMTL_SAMPLE_NAME - 1);                     // the name field truncates

    for (unsigned id = 13; id < 13 + (NVMTL_SAMPLE_MAX - 2); id++)
        assert(nvmtl_samples_add(&x, id, id, 1, (uint32_t)(100 + id), NULL) >= 0);
    assert(x.n == NVMTL_SAMPLE_MAX && x.overflow == 0);
    assert(nvmtl_samples_add(&x, 99, 0, 1, 1, NULL) == -1 && x.overflow == 1);   // full: marked, not stored
    assert(nvmtl_samples_add(&x, 99, 0, 1, 1, NULL) == -1 && x.overflow == 1);

    char text[512];
    nvmtl_samples_text(&x, text, sizeof text);
    assert(strstr(text, "12@65535x65535"));
    assert(strstr(text, "+more"));
    nvmtl_samples_reset(&x);
    nvmtl_samples_text(&x, text, sizeof text);
    assert(!strcmp(text, "-"));
    return 0;
}
