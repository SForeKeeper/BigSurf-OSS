#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../plugin/nvmtl_tdr_crumb.h"

// Build: clang -std=gnu11 -Wall -Wextra -Werror -fsanitize=address,undefined tests/TdrCrumbTests.c
// #731: what the plugin writes into its job-timeout breadcrumb, read the way BigSurfXe's capture reads it
// (kexts/BigSurfXe/glue/xe/bsxe_tdr_capture.c bsxe_cap_crumb_text: the slot seq % 16 whose seq equals `started`).
static const struct bsxe_tdr_crumb_slot *started_slot(const struct bsxe_tdr_crumb *k)
{
    const struct bsxe_tdr_crumb_slot *s = &k->slot[k->started % BSXE_TDR_CRUMB_SLOTS];
    return k->started && s->seq == k->started ? s : NULL;
}

int main(void)
{
    static struct bsxe_tdr_crumb k;
    memset(&k, 0xa5, sizeof k);
    nvmtl_crumb_init(&k);
    assert(k.magic == BSXE_TDR_CRUMB_MAGIC && k.version == BSXE_TDR_CRUMB_VERSION && !k.started && !k.submitted);
    for (unsigned i = 0; i < BSXE_TDR_CRUMB_SLOTS; i++) assert(k.slot[i].seq == 0);
    assert(sizeof k == 32 + BSXE_TDR_CRUMB_SLOTS * 88);
    assert(offsetof(struct bsxe_tdr_crumb, started) == 8);   // the marker's 4-byte write lands on started alone

    // names: "a", "a/b", cut to 47 characters and terminated
    char n[BSXE_TDR_CRUMB_NAME];
    nvmtl_crumb_name(n, "blurVertex", "blurFragment");
    assert(!strcmp(n, "blurVertex/blurFragment"));
    nvmtl_crumb_name(n, "reduce", NULL);
    assert(!strcmp(n, "reduce"));
    nvmtl_crumb_name(n, NULL, NULL);
    assert(!strcmp(n, ""));
    char longer[100];
    memset(longer, 'x', sizeof longer - 1); longer[sizeof longer - 1] = 0;
    nvmtl_crumb_name(n, longer, "frag");
    assert(strlen(n) == BSXE_TDR_CRUMB_NAME - 1 && !strchr(n, '/'));
    nvmtl_crumb_name(n, "v", longer);
    assert(strlen(n) == BSXE_TDR_CRUMB_NAME - 1 && !strncmp(n, "v/xx", 4));

    // numbers start at 1 and skip 0 at the wrap
    _Atomic uint32_t counter = 0;
    assert(nvmtl_crumb_next(&counter) == 1 && nvmtl_crumb_next(&counter) == 2);
    atomic_store(&counter, UINT32_MAX - 1);
    assert(nvmtl_crumb_next(&counter) == UINT32_MAX && nvmtl_crumb_next(&counter) == 1);

    // submits 1..20: the GPU started 19 (marker), 20 is queued behind it; slot 19 % 16 holds 19
    for (uint32_t seq = 1; seq <= 20; seq++) {
        char fn[16]; snprintf(fn, sizeof fn, "fn%u", seq);
        const nvmtl_crumb_bind b = { seq & 1 ? BSXE_TDR_CRUMB_KIND_RENDER : BSXE_TDR_CRUMB_KIND_COMPUTE,
                                     { seq & 1 ? 0 : 8, seq & 1 ? 0 : 4, seq & 1 ? 0 : 1 }, 0x9000 + seq, fn };
        nvmtl_crumb_submit(&k, seq, 0xc0b0000 + seq, &b);
        assert(k.submitted == seq && k.started == 0);   // the CPU never writes started
    }
    k.started = 19;
    const struct bsxe_tdr_crumb_slot *s = started_slot(&k);
    assert(s && s->seq == 19 && s->cmdbuf == 0xc0b0013 && s->pipeline == 0x9013 && s->kind == BSXE_TDR_CRUMB_KIND_RENDER);
    // #731: a render slot's identity is its function name; all three variant words stay 0 (the plugin has
    // no stable key for a vertex+fragment pair, so none is invented).
    assert(!strcmp(s->function, "fn19") && s->variant[0] == 0 && s->variant[1] == 0 && s->variant[2] == 0);
    assert(k.slot[20 % BSXE_TDR_CRUMB_SLOTS].seq == 20 && k.slot[20 % BSXE_TDR_CRUMB_SLOTS].variant[0] == 8 &&
           k.slot[20 % BSXE_TDR_CRUMB_SLOTS].variant[1] == 4 && k.slot[20 % BSXE_TDR_CRUMB_SLOTS].variant[2] == 1);
    // 3 was overwritten by 19: a GPU stuck on 3 finds no slot
    k.started = 3;
    assert(!started_slot(&k));
    // a submit with no pipeline bound records kind none and an empty name
    nvmtl_crumb_submit(&k, 21, 0xc0b0015, NULL);
    assert(k.slot[21 % BSXE_TDR_CRUMB_SLOTS].kind == BSXE_TDR_CRUMB_KIND_NONE &&
           k.slot[21 % BSXE_TDR_CRUMB_SLOTS].function[0] == 0 && k.slot[21 % BSXE_TDR_CRUMB_SLOTS].pipeline == 0);
    puts("TdrCrumbTests PASS");
    return 0;
}
