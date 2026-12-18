/* Run the shim's segment load, ownership transfer and unload against both platform mapper contracts. */
#include <assert.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint64_t bus_addr_t, bus_size_t, vm_paddr_t;
typedef struct bus_dma_tag *bus_dma_tag_t;
typedef struct bus_dmamap *bus_dmamap_t;
typedef struct { bus_addr_t ds_addr; bus_size_t ds_len; } bus_dma_segment_t;
enum { M_BUSDMA, M_ZERO = 1, M_WAITOK = 2, M_NOWAIT = 4, BUS_DMA_NOWAIT = 8 };

static int allocations, fail_alloc, translated, maps, refuse, unaligned, releases;
static int seen[32];
static int tokens[32];
static void *host_alloc(size_t size, int flags)
{
    allocations++;
    if (fail_alloc)
        return NULL;
    return flags & M_ZERO ? calloc(1, size) : malloc(size);
}
static int nmx_xnu_dma_map(void *pci, uint64_t pa, size_t size, uint64_t mask, uint64_t *addr, void **h)
{
    (void)pci; (void)size; (void)mask;
    maps++;
    if (refuse)
        return ENODEV;
    *h = translated ? &tokens[maps] : NULL;
    *addr = pa + (translated ? 0x100000 : 0) + unaligned;
    return 0;
}
static void nmx_xnu_dma_unmap(void *h)
{
    if (h) {
        unsigned long index = (int *)h - tokens;
        assert(index < 32 && seen[index]++ == 0);
        releases++;
    }
}
#define malloc(size, type, flags) host_alloc(size, flags)
#define free(p, type) free(p)
#include "busdma.inc"
#undef malloc
#undef free

static struct bus_dma_tag tag = { .alignment = 4096, .maxsize = UINT64_MAX, .maxsegsz = 4096,
                                  .lowaddr = UINT64_MAX, .nsegments = 1 };
static int load(bus_dmamap_t m, uint64_t pa)
{
    bus_dma_segment_t seg;
    int nseg = -1;
    int err = _bus_dmamap_load_phys(&tag, m, pa, 4096, BUS_DMA_NOWAIT, &seg, &nseg);
    if (err)
        assert(nseg == -1);
    else
        assert(nseg == 0 && seg.ds_addr == pa + (translated ? 0x100000 : 0) && seg.ds_len == 4096);
    return err;
}
int main(void)
{
    bus_dmamap_t m;
    assert(bus_dmamap_create(&tag, 0, &m) == 0);
    allocations = 0;
    for (int i = 0; i < 5400; i++)
        assert(load(m, 0x1000000ULL + ((i * 11ULL) << 12)) == 0);
    assert(maps == 5400 && bus_dmamap_destroy(&tag, m) == EBUSY);
#ifdef EDITED
    assert(allocations == 0);
#else
    assert(allocations == 11);
#endif
    printf("5400 identity mappings: %d handle-vector allocations\n", allocations);
    bus_dmamap_unload(&tag, m);
    assert(releases == 0 && bus_dmamap_destroy(&tag, m) == 0);

#ifdef EDITED
    assert(bus_dmamap_create(&tag, 0, &m) == 0);
    maps = allocations = 0;
    for (int i = 1; i <= 8; i++) {
        translated = i & 1;
        assert(load(m, 0x2000) == 0);
    }
    assert(allocations == 0);
    translated = 1;
    fail_alloc = 1;
    assert(load(m, 0x2000) == ENOMEM && seen[9] && releases == 1);
    fail_alloc = 0;
    assert(load(m, 0x2000) == 0 && allocations == 2);
    unaligned = 1;
    assert(load(m, 0x2000) == EFBIG && seen[11]);
    unaligned = 0;
    refuse = 1;
    assert(load(m, 0x2000) == ENODEV);
    refuse = 0;
    bus_dmamap_unload(&tag, m);
    assert(releases == 7 && seen[1] && seen[3] && seen[5] && seen[7] && seen[10]);
    assert(load(m, 0x2000) == 0);
    bus_dmamap_unload(&tag, m);
    assert(releases == 8 && seen[13] && bus_dmamap_destroy(&tag, m) == 0);
#endif
    return 0;
}
