// #1045 the tiled-texture copy counter (plugin/nvmtl_tiled_copy.h): what a copy adds, and when a line is due, with
// eight threads adding at once (WindowServer makes textures on several threads).
// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra tests/TiledCopyTests.c -o TiledCopyTests && ./TiledCopyTests
#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include "../plugin/nvmtl_tiled_copy.h"

static nvmtl_tiled_copy shared;
static _Atomic uint64_t lines, newest;

static void *adder(void *arg) {
    (void)arg;
    for (int i = 0; i < 100000; i++) {
        const uint64_t due = nvmtl_tiled_copy_add(&shared, 4096, 1000, i & 1, 500);
        if (due) {
            atomic_fetch_add(&lines, 1);
            uint64_t seen = atomic_load(&newest);
            while (due > seen && !atomic_compare_exchange_weak(&newest, &seen, due)) {}
        }
    }
    return NULL;
}

int main(void) {
    nvmtl_tiled_copy c = { 0 };
    // A line is due at copies 1, 2, 4, 8 and not between.
    uint64_t due[9];
    for (int i = 1; i <= 8; i++) due[i] = nvmtl_tiled_copy_add(&c, 100, 2000000, 0, 123);
    assert(due[1] == 1 && due[2] == 2 && !due[3] && due[4] == 4 && !due[5] && !due[6] && !due[7] && due[8] == 8);
    // Without a mip chain the second time is part of the copy's length only; with one it is the mip time.
    assert(c.copies == 8 && c.with_mips == 0 && c.bytes == 800 && c.copy_ns == 16000000 && c.mip_ns == 0);
    assert(c.max_ns == 2000123);
    assert(!nvmtl_tiled_copy_add(&c, 50, 1000000, 1, 7000000));
    assert(c.copies == 9 && c.with_mips == 1 && c.mip_ns == 7000000 && c.max_ns == 8000000 && c.bytes == 850);
    assert(!nvmtl_tiled_copy_add(&c, 50, 10, 1, 10) && c.max_ns == 8000000);   // a shorter copy leaves the longest
    // Eight threads: nothing is lost, and exactly the powers of two up to 800000 were due (2^0 .. 2^19).
    pthread_t t[8];
    for (int i = 0; i < 8; i++) pthread_create(&t[i], NULL, adder, NULL);
    for (int i = 0; i < 8; i++) pthread_join(t[i], NULL);
    assert(shared.copies == 800000 && shared.with_mips == 400000 && shared.bytes == 800000ull * 4096);
    assert(shared.copy_ns == 800000ull * 1000 && shared.mip_ns == 400000ull * 500 && shared.max_ns == 1500);
    assert(lines == 20 && newest == 524288);
    printf("tiled copy all PASS\n");
    return 0;
}
