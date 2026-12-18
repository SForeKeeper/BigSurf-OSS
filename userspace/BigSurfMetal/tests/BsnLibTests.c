// #105 N6.3: the plugin's frontend loader (nvmtl_bsn_lib.h) and the NIR route's compile inputs (nvmtl_shader_route.h)
// against a real libbigsurf_air2nir.dylib, on the Surface's recorded recipes. The host build (arm64) has the C ABI of
// the kit's x86_64 one (byte-identical containers outside the build id).
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra -Werror tests/BsnLibTests.c -o BsnLibTests
// Run:   ./BsnLibTests <libbigsurf_air2nir.dylib> <recipes dir> <air dir (<bitcode sha256>.air)>
#include <assert.h>
#include <dirent.h>
#include <fcntl.h>
#include <stdlib.h>
#include <sys/stat.h>
#include "../plugin/nvmtl_bsn_lib.h"
#include "../plugin/nvmtl_shader_route.h"
#include "../plugin/nvmtl_shader_store.h"
#include "../plugin/nvmtl_recipe.h"

static void *slurp(const char *path, size_t *n)
{
    FILE *f = fopen(path, "rb"); if (!f) return NULL;
    fseek(f, 0, SEEK_END); long len = ftell(f); fseek(f, 0, SEEK_SET);
    void *b = malloc((size_t)len); *n = fread(b, 1, (size_t)len, f) == (size_t)len ? (size_t)len : 0; fclose(f);
    return b;
}
typedef struct { void *bytes; size_t len; char entry[256]; } kept;

int main(int argc, char **argv)
{
    if (argc != 4) { fprintf(stderr, "usage: BsnLibTests <dylib> <recipes dir> <air dir>\n"); return 2; }
    nvmtl_bsn_lib l, other;
    // Missing library, another build: a reason, no handle.
    assert(nvmtl_bsn_lib_open(&l, "/nonexistent/libbigsurf_air2nir.dylib", NULL, NULL, NULL) == -1 && strstr(l.why, "dlopen") && !l.handle);
    assert(nvmtl_bsn_lib_open(&l, argv[1], NULL, NULL, "0000000000000000000000000000000000000000+0000000000000000") == -1 &&
           strstr(l.why, "the ICD is build") && !l.handle);
    // The library, its build id and tag; the tag names the build.
    assert(nvmtl_bsn_lib_open(&l, argv[1], NULL, NULL, NULL) == 0 && nvmtl_bsn_build_id_ok(l.build_id) && !strncmp(l.tag, "sha256-", 7));
    assert(nvmtl_bsn_lib_open(&other, argv[1], NULL, NULL, l.build_id) == 0 && !strcmp(other.tag, l.tag));
    char t2[80]; nvmtl_bsn_tag_of("sha256-00", l.build_id, t2, sizeof t2); assert(strcmp(t2, l.tag));
    char p[PATH_MAX]; assert(!nvmtl_bsn_lib_path("/L/B.bundle/Contents/MacOS/libvulkan_intel.dylib", p, sizeof p) &&
                             !strcmp(p, "/L/B.bundle/Contents/MacOS/libbigsurf_air2nir.dylib"));
    assert(!nvmtl_bsn_build_id_ok("") && !nvmtl_bsn_build_id_ok("abc") && !nvmtl_bsn_build_id_ok("+x") && nvmtl_bsn_build_id_ok("a+b"));
    printf("library build %s tag %s\n", l.build_id, l.tag);

    // Every recorded recipe compiled as the seam compiles it (nvmtl_shader_module / nvmtl_bsn_module).
    DIR *d = opendir(argv[2]); assert(d);
    const int dfd = dirfd(d); struct dirent *e;
    unsigned total = 0, compiled = 0, refused = 0; kept vs = { 0 }, fs = { 0 };
    while ((e = readdir(d))) {
        nvmtl_recipe r; struct stat st;
        if (e->d_name[0] == '.' || nvmtl_recipe_load(dfd, e->d_name, &r, &st)) continue;
        total++;
        char hex[65], ap[PATH_MAX]; nvmtl_recipe_hex(r.bitcode_sha, 32, hex);
        snprintf(ap, sizeof ap, "%s/%s.air", argv[3], hex);
        size_t bn = 0; void *bc = slurp(ap, &bn); assert(bc && bn);
        assert(nvmtl_blob_kind(bc, bn) == NVMTL_BLOB_OTHER);
        const int stage = nvmtl_bsn_stage_of(r.stage); assert(stage >= 0);
        bsn_constant cs[NVMTL_RECIPE_CONSTANTS_MAX];
        for (uint32_t i = 0; i < r.n_constants; i++) cs[i] = (bsn_constant){ r.constants[i].index, r.constants[i].type, r.constants[i].bytes, r.constants[i].length };
        static const uint32_t one[3] = { 1, 1, 1 }, zero[32] = { 0 };
        bsn_options o; nvmtl_bsn_options_for(stage, one, zero, stage == BSN_STAGE_KERNEL ? 32 : 0, 0, &o);
        void *out = NULL; size_t len = 0; char why[512] = "";
        const int rc = l.compile(bc, bn, r.entry, (uint32_t)stage, r.n_constants ? cs : NULL, r.n_constants, &o, &out, &len, why, sizeof why);
        free(bc);
        if (rc != BSN_OK) { refused++; printf("refused %s (%s): %d %s\n", r.entry, r.stage, rc, why); continue; }
        compiled++;
        nvmtl_bsn_facts f;
        assert(nvmtl_blob_kind(out, len) == NVMTL_BLOB_CONTAINER && nvmtl_store_accept_container(out, len) && !nvmtl_store_accept_spirv(out, len));
        assert(nvmtl_bsn_facts_of(out, len, l.build_id, (uint32_t)stage, &f) == BSN_OK && f.entry);
        assert(nvmtl_bsn_facts_of(out, len, "0+0", (uint32_t)stage, &f) == BSN_E_BUILD_ID);
        assert(!f.heap && !f.tess && !f.index1);                       // rules R2, contract rows 4 and 9
        assert(!(f.slot_mask[0] & 0xffffffffu));                       // rule R1: no buffer binding 0-31, only the table
        if (stage == BSN_STAGE_FRAGMENT) assert(((const bsn_sidecar *)((const char *)out + ((const bsn_container_header *)out)->sidecar_offset))->flags & BSN_SC_SAFE_ALIGN);
        kept *k = !strcmp(r.entry, "primitive_image_vertex") && !vs.bytes ? &vs : !strcmp(r.entry, "primitive_image_fragment") && !fs.bytes ? &fs : NULL;
        if (k) { k->bytes = malloc(len); memcpy(k->bytes, out, len); k->len = len; snprintf(k->entry, sizeof k->entry, "%s", r.entry); }
        l.release(out, len);
    }
    closedir(d);
    printf("recipes %u: %u compiled, %u refused\n", total, compiled, refused);
    assert(total && compiled);
    // Rule R9 on a real pair: bsn_link of RenderBox primitive_image_vertex and primitive_image_fragment gives a fragment container (or
    // none when nothing moves) of the same build.
    if (vs.bytes && fs.bytes) {
        void *out = NULL; size_t len = 0; char why[512] = "";
        const int rc = l.link(vs.bytes, vs.len, fs.bytes, fs.len, &out, &len, why, sizeof why);
        printf("bsn_link %s -> %s: %d %s (%zu B)\n", vs.entry, fs.entry, rc, out ? "linked" : "nothing moves", len);
        assert(rc == BSN_OK);
        nvmtl_bsn_facts f;
        if (out) { assert(nvmtl_bsn_facts_of(out, len, l.build_id, BSN_STAGE_FRAGMENT, &f) == BSN_OK); l.release(out, len); }
    }
    free(vs.bytes); free(fs.bytes);
    puts("BsnLibTests: ok");
    return 0;
}
