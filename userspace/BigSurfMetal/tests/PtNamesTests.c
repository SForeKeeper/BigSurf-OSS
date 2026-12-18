// The pass timer's fragment-function names (plugin/nvmtl_pt_names.h, #716), driven as setRenderPipelineState drives
// them through nvmtl_vk_pt_name: one registration per pipeline state, lookups from the gpu functions line.
// Build and run: xcrun clang -O1 -g -fsanitize=address,undefined -Wall -Wextra tests/PtNamesTests.c -o /tmp/ptn && /tmp/ptn
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "../plugin/nvmtl_pt_names.h"

int main(void)
{
    nvmtl_pt_names *t = calloc(1, sizeof *t);
    assert(t);
    assert(!nvmtl_pt_names_get(t, 0x744aaf78u));
    // A named function keeps its first name; hash 0 is "no fragment function" and is never stored.
    nvmtl_pt_names_put(t, 0x744aaf78u, "fixed_frag_lph_cph", "fixed_vert");
    nvmtl_pt_names_put(t, 0x744aaf78u, "other", "fixed_vert");
    nvmtl_pt_names_put(t, 0, "zero", NULL);
    assert(!strcmp(nvmtl_pt_names_get(t, 0x744aaf78u), "fixed_frag_lph_cph"));
    assert(!nvmtl_pt_names_get(t, 0) && t->n == 1);
    // A function without a name is told from one that was never registered, and names its vertex function.
    nvmtl_pt_names_put(t, 0xa3ea4a65u, "", "blit_vert");
    nvmtl_pt_names_put(t, 0x5aa94627u, NULL, NULL);
    assert(!strcmp(nvmtl_pt_names_get(t, 0xa3ea4a65u), "unnamed (vs blit_vert)"));
    assert(!strcmp(nvmtl_pt_names_get(t, 0x5aa94627u), "unnamed (vs ?)"));
    assert(!nvmtl_pt_names_get(t, 0x0a75ba15u));
    // A name longer than the entry is cut, not overrun.
    char longname[200]; memset(longname, 'x', sizeof longname - 1); longname[sizeof longname - 1] = 0;
    nvmtl_pt_names_put(t, 0x11111111u, longname, NULL);
    assert(strlen(nvmtl_pt_names_get(t, 0x11111111u)) == NVMTL_PT_NAME_LEN - 1);
    // Every function a process registers is kept up to the table's size, also when all their hashes start at one
    // slot (the same low 10 bits).
    const char *first = nvmtl_pt_names_get(t, 0x744aaf78u);
    unsigned before = t->n;
    for (uint32_t k = 1; k <= NVMTL_PT_NAMES - before; k++) {
        char name[32]; snprintf(name, sizeof name, "f%u", k);
        nvmtl_pt_names_put(t, k << 12 | 0x777u, name, NULL);   // slot 0x377 for every k
    }
    assert(t->n == NVMTL_PT_NAMES && !t->dropped);
    assert(!strcmp(nvmtl_pt_names_get(t, 65u << 12 | 0x777u), "f65"));
    assert(nvmtl_pt_names_get(t, 0x744aaf78u) == first);     // entries do not move
    // Full: a further function is counted, not stored, and the lookup of an absent hash ends.
    nvmtl_pt_names_put(t, 0xdeadbeefu, "late", NULL);
    assert(t->dropped == 1 && !nvmtl_pt_names_get(t, 0xdeadbeefu));
    assert(!strcmp(nvmtl_pt_names_get(t, 0xa3ea4a65u), "unnamed (vs blit_vert)"));
    free(t);
    return 0;
}
