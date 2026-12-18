// SPDX-License-Identifier: MIT
/*
 * #416 E-NMX-PAGECACHE: NullMoth's malloc (shim/nullmoth/bsdcompat/src/nmx_malloc.c, malloc through malloc_aligned
 * and nmx_malloc_fini, fork edits applied or not) compiled against doubles of xnu's IOMalloc family that count the
 * page allocations reaching kernel_map (IOMallocAligned of a page is kernel_memory_allocate, IOFreeAligned is
 * kmem_free). tools/tests/test_xe_page_cache.py pastes the source in at ACTUAL_SHIM_SOURCES.
 *
 * Cases (argv[1]): exec-pair (1000 kvmalloc(PAGE_SIZE)/kvfree pairs, as drm_exec_init/fini do per exec ioctl),
 * bound (100 one-page blocks held then freed), sizes (blocks of 2049 bytes, a page, two pages; alignment, M_ZERO
 * on a dirtied reused block, usable size, byte accounting), fini (cached blocks go back at unload).
 * Each prints "page-cache <case> aligned=<n> freed=<n> ..." and exits 0, or fails an assertion.
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define PAGE_SHIFT 12
#define PAGE_SIZE 4096UL
#define PAGE_MASK (PAGE_SIZE - 1)
#define round_page(x) (((uintptr_t)(x) + PAGE_MASK) & ~PAGE_MASK)
#define roundup2(x, y) (((x) + ((y) - 1)) & (~((y) - 1)))
#define M_WAITOK 0x2
#define M_ZERO 0x100
#define ENOMEM 12
#define LCK_ATTR_NULL NULL
#define FALSE 0
#define nitems(x) (sizeof(x) / sizeof((x)[0]))

typedef int boolean_t;
typedef struct { int held; } lck_spin_t;
struct malloc_type { const char *ks_shortdesc; uint64_t ks_inuse; };
static int nmx_lck_grp_v;
static void *nmx_lck_grp = &nmx_lck_grp_v;

/* xnu doubles */
static long n_aligned, n_aligned_free, n_small, n_small_free, n_kmem_free, irq_off;
static void *t_IOMalloc(size_t n) { n_small++; return calloc(1, n); }
static void t_IOFree(void *p, size_t n) { (void)n; n_small_free++; free(p); }
static void *t_IOMallocAligned(size_t n, size_t a)
{
    void *p = NULL;
    n_aligned++;
    assert(posix_memalign(&p, a, n) == 0);
    memset(p, 0xa5, n);            /* kernel_memory_allocate without KMA_ZERO: stale contents */
    return p;
}
static void t_IOFreeAligned(void *p, size_t n) { (void)n; n_aligned_free++; free(p); }
static void t_kmem_free(void *p, size_t n) { (void)n; n_kmem_free++; free(p); }
static lck_spin_t *lck_spin_alloc_init(void *g, void *a) { (void)g; (void)a; return calloc(1, sizeof(lck_spin_t)); }
static void lck_spin_free(lck_spin_t *l, void *g) { (void)g; free(l); }
static void lck_spin_lock(lck_spin_t *l) { assert(!l->held); l->held = 1; }
static void lck_spin_unlock(lck_spin_t *l) { assert(l->held); l->held = 0; }
static boolean_t ml_set_interrupts_enabled(boolean_t on) { boolean_t was = !irq_off; irq_off = !on; return was; }
#define panic(...) do { fprintf(stderr, __VA_ARGS__); abort(); } while (0)

/* the shim's names shadow libc's */
#define IOMalloc t_IOMalloc
#define IOFree t_IOFree
#define IOMallocAligned t_IOMallocAligned
#define IOFreeAligned t_IOFreeAligned
#define kmem_free t_kmem_free
#define malloc nmx_t_malloc
#define free nmx_t_free
#define realloc nmx_t_realloc
#define reallocf nmx_t_reallocf
#define zfree nmx_t_zfree
#define malloc_usable_size nmx_t_usable
#define malloc_size nmx_t_malloc_size
#define malloc_aligned nmx_t_malloc_aligned
void *malloc(size_t size, struct malloc_type *type, int flags);
void free(void *addr, struct malloc_type *type);
size_t malloc_usable_size(const void *addr);
int nmx_malloc_init(void);
void nmx_malloc_fini(void);

// ACTUAL_SHIM_SOURCES

static struct malloc_type M_KMALLOC = {"kmalloc", 0};

static void say(const char *c)
{
    printf("page-cache %s aligned=%ld freed=%ld irq-off=%ld inuse=%llu\n", c, n_aligned, n_aligned_free, irq_off,
           (unsigned long long)M_KMALLOC.ks_inuse);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    const char *c = argv[1];
    assert(nmx_malloc_init() == 0);
    if (!strcmp(c, "exec-pair")) {
        for (int i = 0; i < 1000; i++) {
            void *p = nmx_t_malloc(PAGE_SIZE, &M_KMALLOC, M_WAITOK);
            assert(p && ((uintptr_t)p & PAGE_MASK) == 0);
            assert(M_KMALLOC.ks_inuse == PAGE_SIZE);
            nmx_t_free(p, &M_KMALLOC);
            assert(M_KMALLOC.ks_inuse == 0);
        }
    } else if (!strcmp(c, "bound")) {
        void *p[100];
        for (int i = 0; i < 100; i++)
            p[i] = nmx_t_malloc(PAGE_SIZE, &M_KMALLOC, M_WAITOK);
        for (int i = 0; i < 100; i++)
            nmx_t_free(p[i], &M_KMALLOC);
        say("bound-freed");
        for (int i = 0; i < 100; i++)
            p[i] = nmx_t_malloc(PAGE_SIZE, &M_KMALLOC, M_WAITOK);
        for (int i = 0; i < 100; i++)
            for (int j = i + 1; j < 100; j++)
                assert(p[i] != p[j]);
        for (int i = 0; i < 100; i++)
            nmx_t_free(p[i], &M_KMALLOC);
    } else if (!strcmp(c, "sizes")) {
        size_t sz[3] = {2049, PAGE_SIZE, 2 * PAGE_SIZE};
        for (int round = 0; round < 3; round++)
            for (int k = 0; k < 3; k++) {
                unsigned char *p = nmx_t_malloc(sz[k], &M_KMALLOC, M_WAITOK);
                assert(p);
                if (sz[k] >= PAGE_SIZE) {
                    assert(((uintptr_t)p & PAGE_MASK) == 0);
                    assert(nmx_t_usable(p) == round_page(sz[k]));
                }
                memset(p, 0x5a, sz[k]);
                nmx_t_free(p, &M_KMALLOC);
                unsigned char *z = nmx_t_malloc(sz[k], &M_KMALLOC, M_WAITOK | M_ZERO);
                for (size_t i = 0; i < sz[k]; i++)
                    assert(z[i] == 0);
                nmx_t_free(z, &M_KMALLOC);
            }
        assert(M_KMALLOC.ks_inuse == 0);
    } else if (!strcmp(c, "fini")) {
        void *p[8];
        for (int i = 0; i < 8; i++)
            p[i] = nmx_t_malloc(PAGE_SIZE, &M_KMALLOC, M_WAITOK);
        for (int i = 0; i < 8; i++)
            nmx_t_free(p[i], &M_KMALLOC);
    } else {
        return 2;
    }
    nmx_malloc_fini();
    assert(irq_off == 0);
    say(c);
    assert(n_aligned == n_aligned_free);    /* nothing kept after unload */
    assert(n_small == n_small_free);
    return 0;
}
