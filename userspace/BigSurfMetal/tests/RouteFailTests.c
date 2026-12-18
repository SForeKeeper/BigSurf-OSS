// #619 follow-up: the refusal-record decisions of nvmtl_route_fail.h: which compiles are the same one (the id), that a
// process records each once and stops at its cap, and the code a refusal carries.
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/RouteFailTests.c -o RouteFailTests
#include <assert.h>
#include <stdlib.h>
#include "../plugin/nvmtl_route_fail.h"

static void id_of(const nvmtl_route_fail *f, uint8_t id[16]) { nvmtl_route_fail_id(f, id); }

int main(void)
{
    // Codes: the frontend's "[code @site] text", the plugin's "[code] text", and a reason without one.
    char code[NVMTL_ROUTE_FAIL_CODE], site[64]; const char *detail;
    assert(nvmtl_route_fail_parse("[unsupported-intrinsic @translator_calls.cpp:472] AIR intrinsic not implemented in prototype: air.fast_tanh.v4f32",
                                  code, site, sizeof site, &detail) == 1);
    assert(!strcmp(code, "unsupported-intrinsic") && !strcmp(site, "translator_calls.cpp:472") &&
           !strcmp(detail, "AIR intrinsic not implemented in prototype: air.fast_tanh.v4f32"));
    assert(nvmtl_route_fail_parse("[route.spirv-path] its module is SPIR-V", code, site, sizeof site, &detail) == 1);
    assert(!strcmp(code, "route.spirv-path") && !site[0] && !strcmp(detail, "its module is SPIR-V"));
    assert(nvmtl_route_fail_parse("[translator_args.lambda @translator_args.cpp:86] output kind", code, site, sizeof site, &detail) == 1 &&
           !strcmp(code, "translator_args.lambda"));
    assert(nvmtl_route_fail_parse("bsn_compile -2: constant buffer(30)", code, site, sizeof site, &detail) == 0 &&
           !strcmp(code, "uncoded") && !strcmp(detail, "bsn_compile -2: constant buffer(30)"));
    assert(nvmtl_route_fail_parse("[no close", code, site, sizeof site, &detail) == 0 && !strcmp(code, "uncoded"));
    assert(nvmtl_route_fail_parse("[a b] x", code, site, sizeof site, &detail) == 0);
    assert(!strcmp(nvmtl_route_fail_status_code(-2), "frontend") && !strcmp(nvmtl_route_fail_status_code(-6), "linked-extern"));

    // The id: the same compile is the same record; another specialization, option set or linked function is not; the
    // reason, process and library are not part of it.
    const uint8_t c0[4] = { 1, 0, 0, 0 }, c1[4] = { 2, 0, 0, 0 }; const uint32_t opts[4] = { 1, 2, 3, 4 }, opts2[4] = { 1, 2, 3, 5 };
    nvmtl_route_fail_constant k0 = { 0, 29, 4, c0 }, k1 = { 0, 29, 4, c1 };
    nvmtl_route_fail a = { .stage = "fragment", .entry = "f", .reason = "[x] one", .program = "WindowServer", .n_constants = 1, .constants = &k0,
                           .options = opts, .options_len = sizeof opts };
    memset(a.air_sha, 7, 32);
    nvmtl_route_fail b = a; b.reason = "[y] two"; b.program = "Dock"; b.library = "/System/Library/x.metallib";
    uint8_t ia[16], ib[16];
    id_of(&a, ia); id_of(&b, ib); assert(!memcmp(ia, ib, 16));
    b = a; b.constants = &k1; id_of(&b, ib); assert(memcmp(ia, ib, 16));
    b = a; b.options = opts2; id_of(&b, ib); assert(memcmp(ia, ib, 16));
    b = a; b.options = NULL; b.options_len = 0; id_of(&b, ib); assert(memcmp(ia, ib, 16));
    b = a; b.air_sha[31] = 8; id_of(&b, ib); assert(memcmp(ia, ib, 16));
    b = a; b.entry = "g"; id_of(&b, ib); assert(memcmp(ia, ib, 16));
    nvmtl_route_fail_linked l = { "vf", "vf", { 0 } };
    b = a; b.n_linked = 1; b.linked = &l; id_of(&b, ib); assert(memcmp(ia, ib, 16));

    // Once per process, up to the cap; past it, counted only.
    nvmtl_route_fail_seen *s = calloc(1, sizeof *s);
    assert(nvmtl_route_fail_admit(s, ia) == 1 && nvmtl_route_fail_admit(s, ia) == 0 && s->n == 1);
    uint8_t id[16] = { 0 };
    for (unsigned i = 1; i < NVMTL_ROUTE_FAIL_MAX; i++) { id[0] = (uint8_t)i; id[1] = 0xEE; assert(nvmtl_route_fail_admit(s, id) == 1); }
    id[0] = 0; id[1] = 0xFF;
    assert(nvmtl_route_fail_admit(s, id) == -1 && s->dropped == 1 && nvmtl_route_fail_admit(s, ia) == 0);

    // The record names its code; a reason without one takes the status's.
    char *text = malloc(NVMTL_ROUTE_FAIL_TEXT);
    b = a; b.reason = "constant buffer(30) is past UBO 15"; b.status = -2;
    assert(nvmtl_route_fail_format(&b, text, NVMTL_ROUTE_FAIL_TEXT) > 0 && strstr(text, "\ncode=frontend\n") && strstr(text, "\nstatus=-2\n"));
    assert(nvmtl_route_fail_format(&a, text, NVMTL_ROUTE_FAIL_TEXT) > 0 && strstr(text, "\ncode=x\n") && strstr(text, "\nstatus=-\n"));
    assert(nvmtl_route_fail_format(&a, text, 64) == -1);
    free(text); free(s);
    puts("route fail tests passed");
    return 0;
}
