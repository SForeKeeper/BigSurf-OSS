// SPDX-License-Identifier: MIT
/* The CPU-map shim reserves, places and pins a xe BO. TTM cannot
 * change a pinned resource. A failed placement must leave it unpinned. */
#include <assert.h>
#include <errno.h>
#include <stdbool.h>
#include <stddef.h>

#define BSXE_UAPI 1

struct ttm_buffer_object { bool xe, reserved, pinned; };
struct xe_bo { struct ttm_buffer_object ttm; bool placed; };
static int placement_error;

static bool xe_bo_is_xe_bo(struct ttm_buffer_object *tbo)
{
    return tbo->xe;
}

static struct xe_bo *ttm_to_xe_bo(struct ttm_buffer_object *tbo)
{
    assert(tbo->xe);
    return (struct xe_bo *)tbo;
}

static int ttm_bo_reserve(struct ttm_buffer_object *tbo, bool interruptible, bool nowait, void *ctx)
{
    assert(!tbo->reserved);
    tbo->reserved = true;
    return 0;
}

static int xe_bo_validate(struct xe_bo *bo, void *vm, bool allow_res_evict)
{
    assert(bo->ttm.reserved && !bo->ttm.pinned);
    if (!placement_error)
        bo->placed = true;
    return placement_error;
}

static void ttm_bo_unreserve(struct ttm_buffer_object *tbo)
{
    assert(tbo->reserved);
    tbo->reserved = false;
}

static void ttm_bo_pin(struct ttm_buffer_object *tbo)
{
    assert(tbo->reserved && (!tbo->xe || ttm_to_xe_bo(tbo)->placed));
    tbo->pinned = true;
}

static void ttm_bo_unpin(struct ttm_buffer_object *tbo)
{
    assert(tbo->reserved && tbo->pinned);
    tbo->pinned = false;
}

/* Production mmap placement and pin callbacks */

int main(void)
{
    struct xe_bo bo = { .ttm.xe = true };
    placement_error = -ENOMEM;
    assert(nmx_ttm_pin(&bo.ttm, true) == -ENOMEM);
    assert(!bo.ttm.reserved && !bo.ttm.pinned);
    placement_error = 0;
    assert(!nmx_ttm_pin(&bo.ttm, true) && bo.ttm.pinned && !bo.ttm.reserved);
    assert(!nmx_ttm_pin(&bo.ttm, false) && !bo.ttm.pinned && !bo.ttm.reserved);

    /* xe_evict_flags can send an ordinary BO back to SYSTEM between maps. */
    bo.placed = false;
    assert(!nmx_ttm_pin(&bo.ttm, true) && bo.placed);
    assert(!nmx_ttm_pin(&bo.ttm, false));

    struct ttm_buffer_object foreign = {0};
    assert(!nmx_ttm_pin(&foreign, true) && foreign.pinned);
    assert(!nmx_ttm_pin(&foreign, false));
}
