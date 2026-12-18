// #619 per-function SPIR-V override (nvmtl_route_override.h): the list file, the entries a process keeps, the match by
// name, process and AIR hash, and malformed lines and files.
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/RouteOverrideTests.c -o RouteOverrideTests && ./RouteOverrideTests DIR
#include <assert.h>
#include <stdlib.h>
#include "../plugin/nvmtl_route_override.h"

static void parse(const char *text, const char *program, nvmtl_route_override_list *l)
{
    nvmtl_route_override_parse(text, strlen(text), program, l);
}
int main(int argc, char **argv)
{
    assert(argc == 2);
    nvmtl_route_override_list *l = calloc(1, sizeof *l);
    uint8_t sha[32]; for (int i = 0; i < 32; i++) sha[i] = (uint8_t)(0xa0 + i);   // a0a1a2a3...
    uint8_t other[32]; memcpy(other, sha, 32); other[2] ^= 1;

    // Name only, name + process, name + AIR prefix; comments, blank lines, CRLF, tabs.
    parse("# pinned while #700 is open\n"
          "\n"
          "fragmentShader_blur\n"
          "  vertexMain\tprocess=WindowServer   # trailing comment\r\n"
          "kernel_k process=System_Settings\n"
          "kernel_h air=A0A1A2A3a4a5\n"
          "kernel_h process=Dock air=a0a1a2a3\n", "WindowServer", l);
    assert(l->n == 3 && l->other_process == 2 && !l->malformed && !l->dropped);
    assert(!strcmp(l->e[0].entry, "fragmentShader_blur") && l->e[0].line == 3 && !l->e[0].air_len);
    assert(!strcmp(l->e[1].entry, "vertexMain") && l->e[1].line == 4);
    assert(!strcmp(l->e[2].entry, "kernel_h") && l->e[2].air_len == 6 && l->e[2].line == 6);
    assert(nvmtl_route_override_find(l, "fragmentShader_blur", NULL) == 0);
    assert(nvmtl_route_override_find(l, "vertexMain", NULL) == 1);
    assert(nvmtl_route_override_find(l, "fragmentShader", NULL) == -1);    // whole names only
    assert(nvmtl_route_override_find(l, "kernel_k", NULL) == -1);          // another process's entry
    assert(nvmtl_route_override_find(l, "kernel_h", NULL) == -2);          // ask again with the AIR hash
    assert(nvmtl_route_override_find(l, "kernel_h", sha) == 2);
    assert(nvmtl_route_override_find(l, "kernel_h", other) == -1);         // another AIR of the same name stays NIR
    assert(nvmtl_route_override_find(NULL, "x", NULL) == -1 && nvmtl_route_override_find(l, NULL, NULL) == -1);

    // The program as the counter file spells it: "System Settings" is System_Settings.
    parse("kernel_k process=System_Settings\nvertexMain process=WindowServer\n", "System Settings", l);
    assert(l->n == 1 && l->other_process == 1 && nvmtl_route_override_find(l, "kernel_k", NULL) == 0);

    // A name entry and an AIR entry of the same name: the name entry moves every AIR.
    parse("kernel_h air=a0a1a2a3\nkernel_h\n", "x", l);
    assert(nvmtl_route_override_find(l, "kernel_h", NULL) == 1 && nvmtl_route_override_find(l, "kernel_h", other) == 1);

    // Malformed lines are skipped and counted; the first is named; the good ones stay.
    parse("good_a\n"
          "bad_a colour=red\n"          // unknown key
          "bad_b air=a0a1a2\n"          // 6 digits
          "bad_c air=a0a1a2a3a\n"       // odd
          "bad_d air=a0a1a2zz\n"        // not hex
          "bad_e process=Window Server\n"   // two names
          "process=WindowServer\n"      // no name
          "bad_f air=a0a1a2a3 air=a0a1a2a3\n"
          "bad_g process=a process=b\n"
          "bad_h process=a/b\n"
          "good_b air=a0a1a2a3a4a5a6a7a8a9aaabacadaeafb0b1b2b3b4b5b6b7b8b9babbbcbdbebf\n", "x", l);
    assert(l->n == 2 && l->malformed == 9 && l->first_bad_line == 2 && !strcmp(l->first_bad, "unknown key"));
    assert(nvmtl_route_override_find(l, "good_a", NULL) == 0 && nvmtl_route_override_find(l, "good_b", sha) == 1);
    assert(nvmtl_route_override_find(l, "bad_a", NULL) == -1 && nvmtl_route_override_find(l, "bad_e", NULL) == -1);
    { char longname[300]; memset(longname, 'n', 170); longname[170] = '\n'; longname[171] = 0;
      parse(longname, "x", l); assert(l->n == 0 && l->malformed == 1); }
    { char longline[700]; memset(longline, ' ', 600); memcpy(longline + 600, "kernel_x\n", 10);
      parse(longline, "x", l); assert(l->n == 0 && l->malformed == 1 && !strcmp(l->first_bad, "line longer than 511 bytes")); }
    { const char nul[] = "a\0b\nkernel_y\n";
      nvmtl_route_override_parse(nul, sizeof nul - 1, "x", l); assert(l->n == 1 && l->malformed == 1 && !strcmp(l->e[0].entry, "kernel_y")); }
    // No final newline; an empty text.
    parse("kernel_z", "x", l); assert(l->n == 1);
    parse("", "x", l); assert(l->n == 0 && !l->malformed);

    // More entries than the limit: the first NVMTL_ROUTE_OVERRIDE_MAX are kept, the rest counted.
    { const size_t cap = 32 * 200; char *t = calloc(1, cap); size_t at = 0;
      for (int i = 0; i < NVMTL_ROUTE_OVERRIDE_MAX + 5; i++) at += (size_t)snprintf(t + at, cap - at, "fn_%d\n", i);
      parse(t, "x", l); free(t);
      assert(l->n == NVMTL_ROUTE_OVERRIDE_MAX && l->dropped == 5);
      assert(nvmtl_route_override_find(l, "fn_0", NULL) == 0 && nvmtl_route_override_find(l, "fn_64", NULL) == -1); }

    // The file: missing, a directory, too large, a link, and a good one.
    char path[1024];
    snprintf(path, sizeof path, "%s/missing.conf", argv[1]);
    errno = 0; assert(nvmtl_route_override_load(path, "x", l) == -1 && errno == ENOENT && l->n == 0);
    assert(nvmtl_route_override_load(argv[1], "x", l) == -1 && errno == EINVAL);
    snprintf(path, sizeof path, "%s/big.conf", argv[1]);
    { FILE *f = fopen(path, "w"); assert(f);
      for (int i = 0; i < NVMTL_ROUTE_OVERRIDE_BYTES / 8 + 1; i++) fputs("fn_abcd\n", f);
      fclose(f); }
    assert(nvmtl_route_override_load(path, "x", l) == -1 && errno == EFBIG && l->n == 0);
    snprintf(path, sizeof path, "%s/good.conf", argv[1]);
    { FILE *f = fopen(path, "w"); assert(f); fputs("# list\nfragmentShader_blur process=WindowServer\nbad x=y\n", f); fclose(f); }
    assert(nvmtl_route_override_load(path, "WindowServer", l) == 0 && l->n == 1 && l->malformed == 1);
    assert(nvmtl_route_override_load(path, "Dock", l) == 0 && l->n == 0 && l->other_process == 1);
    char link[1024]; snprintf(link, sizeof link, "%s/link.conf", argv[1]);
    assert(!symlink(path, link));
    assert(nvmtl_route_override_load(link, "WindowServer", l) == -1 && l->n == 0);   // O_NOFOLLOW
    assert(nvmtl_route_override_load(NULL, "x", l) == -1 && errno == ENOENT);

    free(l);
    puts("RouteOverrideTests: ok");
    return 0;
}
