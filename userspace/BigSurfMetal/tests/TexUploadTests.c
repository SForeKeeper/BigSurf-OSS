// The asynchronous texture upload decisions (plugin/nvmtl_tex_upload.h) driven against a small model of an image's
// memory: an async copy is "in flight" until its handle is finished; freeing, overwriting or reading the memory
// outside the GPU queue while a copy is in flight is a fault.
#include <assert.h>
#include <stddef.h>
#include <stdint.h>
#include "../plugin/nvmtl_tex_upload.h"

typedef struct {
    nvmtl_up_state up;
    int placed;            // memory inside a buffer or heap the CPU maps
    int landed, inflight;  // texel value in memory; value of the copy in flight (0: none)
    int freed, faults;
} img_t;
static uint64_t g_next = 1;
static uint64_t g_handle_value[64];   // the value each handle's copy writes

static void finish(img_t *im, uint64_t h) {   // fence wait: the copy lands
    if (!h) return;
    if (im->freed) im->faults++;
    assert(im->inflight == (int)g_handle_value[h]);
    im->landed = im->inflight; im->inflight = 0;
    nvmtl_up_clear(&im->up);
}
// replaceRegion: nvmtl_vk_image_write_region_level_layer, then the ObjC settle step.
static void upload(img_t *im, int flag, int value) {
    uint64_t first = 0;
    const nvmtl_up_submit mode = nvmtl_up_before_upload(&im->up, flag, &first);
    if (first) finish(im, first);
    if (im->inflight) im->faults++;   // overwriting memory a copy is still writing
    if (mode == NVMTL_UP_SUBMIT_WAIT) { im->landed = value; }
    else { const uint64_t h = g_next++; g_handle_value[h] = (uint64_t)value; im->inflight = value; nvmtl_up_set(&im->up, h); }
    if (nvmtl_up_finish_at_once(im->placed)) finish(im, nvmtl_up_before_consume(&im->up));
}
// Destroy, readback, CPU map, surface-out, migrate: finish what is pending, then touch the memory.
static int consume(img_t *im) {
    finish(im, nvmtl_up_before_consume(&im->up));
    if (im->inflight) im->faults++;
    return im->landed;
}
static void destroy(img_t *im) { consume(im); im->freed = 1; }

int main(void) {
    assert(nvmtl_up_async_flag(NULL) && nvmtl_up_async_flag("1") && !nvmtl_up_async_flag("0"));
    {   // Flag off: submit-and-wait, nothing pending, the consume guard is a no-op.
        img_t im = {0};
        upload(&im, 0, 42);
        assert(im.up.infl == 0 && nvmtl_up_before_consume(&im.up) == 0 && im.landed == 42);
        destroy(&im);
        assert(im.faults == 0);
    }
    {   // Flag on: the upload stays in flight; a second upload to the image finishes the first.
        img_t im = {0};
        upload(&im, 1, 1);
        const uint64_t first = im.up.infl;
        assert(first && im.inflight == 1 && im.landed == 0);
        upload(&im, 1, 2);
        assert(im.landed == 1 && im.inflight == 2 && im.up.infl && im.up.infl != first);
        assert(consume(&im) == 2 && im.faults == 0);
    }
    {   // Destroy, readback, map and surface-out each finish a pending upload before touching the memory.
        for (int k = 0; k < 4; k++) {
            img_t im = {0};
            upload(&im, 1, 7);
            if (k == 0) destroy(&im); else assert(consume(&im) == 7);
            assert(im.up.infl == 0 && im.inflight == 0 && im.faults == 0);
        }
    }
    {   // A draw that samples the image does not finish the upload (queue order covers it).
        img_t im = {0};
        upload(&im, 1, 9);
        assert(im.inflight == 9 && im.up.infl);
        destroy(&im);
        assert(im.faults == 0);
    }
    {   // Placed in a buffer or heap: the CPU reads the buffer right after replaceRegion, so the upload has landed.
        img_t im = {0}; im.placed = 1;
        upload(&im, 1, 5);
        assert(im.landed == 5 && im.inflight == 0 && im.up.infl == 0);
    }
    {   // Migrate: the barrier before it leaves no handle to copy into the graveyard's image.
        img_t im = {0};
        upload(&im, 1, 3);
        consume(&im);
        img_t old = im;
        assert(old.up.infl == 0 && old.landed == 3);
        destroy(&old);
        assert(old.faults == 0);
    }
    {   // Pending cap: the 65th upload finishes the oldest; so does one that takes the bytes past 64 MB; the
        // newest alone is never finished, whatever its size; finishing brings the list back under both caps.
        nvmtl_up_pending p = {0, 0};
        for (unsigned i = 0; i < NVMTL_UP_PENDING_MAX_N; i++) { nvmtl_up_pending_add(&p, 4096); assert(!nvmtl_up_pending_over(&p)); }
        nvmtl_up_pending_add(&p, 4096);
        assert(nvmtl_up_pending_over(&p));
        nvmtl_up_pending_remove(&p, 4096);
        assert(!nvmtl_up_pending_over(&p) && p.n == NVMTL_UP_PENDING_MAX_N);
        nvmtl_up_pending q = {0, 0};
        nvmtl_up_pending_add(&q, NVMTL_UP_PENDING_MAX_BYTES + 1);
        assert(!nvmtl_up_pending_over(&q));
        nvmtl_up_pending_add(&q, 16);
        assert(nvmtl_up_pending_over(&q));
        nvmtl_up_pending_remove(&q, NVMTL_UP_PENDING_MAX_BYTES + 1);
        assert(!nvmtl_up_pending_over(&q) && q.n == 1 && q.bytes == 16);
        assert(nvmtl_up_async_flag(NULL) && nvmtl_up_async_flag("1") && !nvmtl_up_async_flag("0"));
    }
    return 0;
}
