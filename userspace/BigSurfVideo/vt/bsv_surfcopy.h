// The vulkan back end's picture output (#441 Video V5): one vkCmdCopyImageToBuffer from the decoder's picture into a
// VkBuffer imported over the pool buffer's whole IOSurface (VK_EXT_external_memory_host), the import kept while the
// pool recycles the surface. Compared with av_hwframe_transfer_data (V3): no per-frame import and release of each
// plane (a userptr VM_BIND, page wiring and an unbind in the xe port per plane per frame), both planes in one command,
// and a conformance window with a left or top offset copied by the GPU too (V3 downloads it to memory and copies the
// window out on the CPU). Any failure leaves the picture untouched and the caller falls back to the V3 transfer.
#pragma once
#include "../dec/bsv_vk.h"
#include "bsv_surfplan.h"

#include <IOSurface/IOSurfaceRef.h>
#include <libavutil/frame.h>

typedef struct bsv_surfcopy bsv_surfcopy;

// For the Vulkan device of picture f (its hw_frames_ctx). NULL with *why when the device cannot import host memory.
bsv_surfcopy *bsv_surfcopy_new(const AVFrame *f, const char **why);
size_t bsv_surfcopy_align(const bsv_surfcopy *c);   // minImportedHostPointerAlignment
uint64_t bsv_surfcopy_wait_ns(const bsv_surfcopy *c);   // time waiting for the copies' fence (NULL: 0)

// Totals over every copy of c (NULL: all 0), for the decoder's tally: the fence wait (as bsv_surfcopy_wait_ns), the
// import lookup and new imports, the recording and submit (lock_frame to unlock_frame), the number of new imports and
// of imports released because their surface had left the pool.
typedef struct { uint64_t wait_ns, import_ns, submit_ns; unsigned imports, released; } bsv_surfcopy_time;
void bsv_surfcopy_times(const bsv_surfcopy *c, bsv_surfcopy_time *t);

// Copies picture f into surf (locked by the caller) as plan p says and waits for the copy. 0 on success, *imported 1
// when surf had no import yet; -1 with *why when nothing was submitted (the caller falls back); -2 with *why when the
// submitted copy could not be waited for (the picture is lost).
int bsv_surfcopy_run(bsv_surfcopy *c, const AVFrame *f, IOSurfaceRef surf, const bsv_surf_plan *p, int *imported,
                     const char **why);

void bsv_surfcopy_flush(bsv_surfcopy *c);           // releases every kept import (the pool changed)
void bsv_surfcopy_free(bsv_surfcopy **c);
