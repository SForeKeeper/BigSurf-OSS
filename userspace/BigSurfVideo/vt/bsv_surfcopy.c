// The vulkan back end's picture output into a pool buffer's IOSurface (#441 Video V5): bsv_surfcopy.h.
//
// Synchronisation is FFmpeg's own for a download (hwcontext_vulkan.c vulkan_transfer_frame, ff_vk_frame_barrier):
// under the frames context's lock_frame the copy waits on the picture's timeline semaphore at sem_value and signals
// sem_value + 1, the barrier goes from the frame's recorded layout and access to TRANSFER_SRC, and the frame records
// the new layout, access and value, so libavcodec's next decode that uses the picture as a reference orders after it.
// The submit is waited on before the pool buffer goes back to VideoToolbox, as av_hwframe_transfer_data waits.
#include "bsv_surfcopy.h"

#include <CoreFoundation/CoreFoundation.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>

// Imports kept. VideoToolbox's pool cycles more buffers than a player shows at once: Music's 310x414 pool cycled 10
// (run Z5's picture ring), and with 8 kept a round-robin pool deeper than 8 missed on every picture, so each picture
// paid an import and an eviction (in the xe port a userptr VM_BIND, the wiring and DMA mapping of every page, then
// the unbind and unwiring; ~13 ms for a 4K P010 surface, QuickTime run Z5). 32 holds any pool seen; an import whose
// surface only this copy still holds (the pool let it go) is released at the next miss, so retired surfaces do not
// stay wired.
enum { KEEP = 32 };

typedef struct {
    IOSurfaceRef surf;          // retained while imported, so its pages stay the ones the GPU maps
    const void *base;
    uint64_t len, used;
    VkBuffer buf;
    VkDeviceMemory mem;
} kept;

struct bsv_surfcopy {
    AVBufferRef *dev_ref;
    AVVulkanDeviceContext *vk;
    VkDevice dev;
    uint32_t qf;
    VkQueue queue;
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;
    size_t align;
    VkPhysicalDeviceMemoryProperties mp;
    uint64_t tick;
    uint64_t wait_ns;                   // time in WaitForFences, over every copy
    uint64_t import_ns;                 // time in import(): lookups, releases of retired imports, new imports
    uint64_t submit_ns;                 // lock_frame to unlock_frame: recording the copy and vkQueueSubmit2
    unsigned imports, released;         // new imports; imports released because only this copy held the surface
    kept k[KEEP];
    PFN_vkGetMemoryHostPointerPropertiesEXT GetMemoryHostPointerPropertiesEXT;
    PFN_vkCreateBuffer CreateBuffer;
    PFN_vkDestroyBuffer DestroyBuffer;
    PFN_vkGetBufferMemoryRequirements GetBufferMemoryRequirements;
    PFN_vkAllocateMemory AllocateMemory;
    PFN_vkFreeMemory FreeMemory;
    PFN_vkBindBufferMemory BindBufferMemory;
    PFN_vkDestroyCommandPool DestroyCommandPool;
    PFN_vkResetCommandBuffer ResetCommandBuffer;
    PFN_vkBeginCommandBuffer BeginCommandBuffer;
    PFN_vkEndCommandBuffer EndCommandBuffer;
    PFN_vkCmdPipelineBarrier2 CmdPipelineBarrier2;
    PFN_vkCmdCopyImageToBuffer CmdCopyImageToBuffer;
    PFN_vkQueueSubmit2 QueueSubmit2;
    PFN_vkWaitForFences WaitForFences;
    PFN_vkResetFences ResetFences;
    PFN_vkDestroyFence DestroyFence;
};

static int has_dev_ext(const AVVulkanDeviceContext *vk, const char *name)
{
    for (int i = 0; i < vk->nb_enabled_dev_extensions; i++) if (!strcmp(vk->enabled_dev_extensions[i], name)) return 1;
    return 0;
}

bsv_surfcopy *bsv_surfcopy_new(const AVFrame *f, const char **why)
{
    if (!f->hw_frames_ctx) { *why = "the picture has no Vulkan frames context"; return NULL; }
    AVHWDeviceContext *dc = ((AVHWFramesContext *)f->hw_frames_ctx->data)->device_ctx;
    AVVulkanDeviceContext *vk = dc->hwctx;
    if (!has_dev_ext(vk, VK_EXT_EXTERNAL_MEMORY_HOST_EXTENSION_NAME)) { *why = "no VK_EXT_external_memory_host"; return NULL; }
    int qf = -1;
    for (int i = 0; i < vk->nb_qf && qf < 0; i++)
        if (vk->qf[i].flags & (VK_QUEUE_GRAPHICS_BIT | VK_QUEUE_COMPUTE_BIT | VK_QUEUE_TRANSFER_BIT)) qf = vk->qf[i].idx;
    if (qf < 0) { *why = "no transfer queue family"; return NULL; }
    PFN_vkGetDeviceProcAddr gdpa = (PFN_vkGetDeviceProcAddr)vk->get_proc_addr(vk->inst, "vkGetDeviceProcAddr");
    PFN_vkGetPhysicalDeviceProperties2 gpp2 = (PFN_vkGetPhysicalDeviceProperties2)vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties2");
    PFN_vkGetPhysicalDeviceMemoryProperties gmp = (PFN_vkGetPhysicalDeviceMemoryProperties)vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceMemoryProperties");
    if (!gdpa || !gpp2 || !gmp) { *why = "no instance functions"; return NULL; }
    bsv_surfcopy *c = calloc(1, sizeof *c);
    if (!c) { *why = "out of memory"; return NULL; }
    c->vk = vk; c->dev = vk->act_dev; c->qf = (uint32_t)qf;
#define DF(n) (c->n = (PFN_vk##n)gdpa(c->dev, "vk" #n))
    DF(GetMemoryHostPointerPropertiesEXT); DF(CreateBuffer); DF(DestroyBuffer); DF(GetBufferMemoryRequirements);
    DF(AllocateMemory); DF(FreeMemory); DF(BindBufferMemory); DF(DestroyCommandPool); DF(ResetCommandBuffer);
    DF(BeginCommandBuffer); DF(EndCommandBuffer); DF(CmdPipelineBarrier2); DF(CmdCopyImageToBuffer); DF(QueueSubmit2);
    DF(WaitForFences); DF(ResetFences); DF(DestroyFence);
#undef DF
    PFN_vkGetDeviceQueue GetDeviceQueue = (PFN_vkGetDeviceQueue)gdpa(c->dev, "vkGetDeviceQueue");
    PFN_vkCreateCommandPool CreateCommandPool = (PFN_vkCreateCommandPool)gdpa(c->dev, "vkCreateCommandPool");
    PFN_vkAllocateCommandBuffers AllocateCommandBuffers = (PFN_vkAllocateCommandBuffers)gdpa(c->dev, "vkAllocateCommandBuffers");
    PFN_vkCreateFence CreateFence = (PFN_vkCreateFence)gdpa(c->dev, "vkCreateFence");
    if (!c->GetMemoryHostPointerPropertiesEXT || !c->CmdPipelineBarrier2 || !c->QueueSubmit2 || !c->CmdCopyImageToBuffer
        || !GetDeviceQueue || !CreateCommandPool || !AllocateCommandBuffers || !CreateFence) {
        free(c); *why = "no device functions"; return NULL;
    }
    VkPhysicalDeviceExternalMemoryHostPropertiesEXT hp = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTERNAL_MEMORY_HOST_PROPERTIES_EXT };
    VkPhysicalDeviceProperties2 p2 = { .sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, .pNext = &hp };
    gpp2(vk->phys_dev, &p2);
    gmp(vk->phys_dev, &c->mp);
    c->align = (size_t)hp.minImportedHostPointerAlignment;
    GetDeviceQueue(c->dev, c->qf, 0, &c->queue);
    const VkCommandPoolCreateInfo pci = { .sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
                                          .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = c->qf };
    const VkFenceCreateInfo fci = { .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    if (!c->align || CreateCommandPool(c->dev, &pci, vk->alloc, &c->pool) != VK_SUCCESS) { free(c); *why = "no command pool"; return NULL; }
    const VkCommandBufferAllocateInfo cai = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, .commandPool = c->pool,
                                              .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1 };
    if (AllocateCommandBuffers(c->dev, &cai, &c->cmd) != VK_SUCCESS || CreateFence(c->dev, &fci, vk->alloc, &c->fence) != VK_SUCCESS) {
        c->DestroyCommandPool(c->dev, c->pool, vk->alloc); free(c); *why = "no command buffer or fence"; return NULL;
    }
    c->dev_ref = av_buffer_ref(((AVHWFramesContext *)f->hw_frames_ctx->data)->device_ref);
    return c;
}

size_t bsv_surfcopy_align(const bsv_surfcopy *c) { return c->align; }
uint64_t bsv_surfcopy_wait_ns(const bsv_surfcopy *c) { return c ? c->wait_ns : 0; }

void bsv_surfcopy_times(const bsv_surfcopy *c, bsv_surfcopy_time *t)
{
    *t = c ? (bsv_surfcopy_time){ c->wait_ns, c->import_ns, c->submit_ns, c->imports, c->released } : (bsv_surfcopy_time){ 0 };
}

static void drop(bsv_surfcopy *c, kept *k)
{
    if (!k->surf) return;
    c->DestroyBuffer(c->dev, k->buf, c->vk->alloc);
    c->FreeMemory(c->dev, k->mem, c->vk->alloc);
    CFRelease(k->surf);
    memset(k, 0, sizeof *k);
}

// The kept import of surf, made now when there is none: first the imports of surfaces nobody else holds any more
// are released, then the new one takes a free slot, else the least recently used. Releasing is never wrong (the
// surface is imported again if it comes back), so a retain count read while another thread retains is harmless.
static kept *import(bsv_surfcopy *c, IOSurfaceRef surf, uint64_t len, int *imported, const char **why)
{
    const void *base = IOSurfaceGetBaseAddress(surf);
    for (int i = 0; i < KEEP; i++) {
        kept *k = &c->k[i];
        if (k->surf == surf && k->base == base && k->len == len) { k->used = ++c->tick; return k; }
    }
    kept *lru = &c->k[0];
    for (int i = 0; i < KEEP; i++) {
        kept *k = &c->k[i];
        if (k->surf && k->surf != surf && CFGetRetainCount(k->surf) == 1) { drop(c, k); c->released++; }
        if (k->used < lru->used) lru = k;
    }
    drop(c, lru);
    VkMemoryHostPointerPropertiesEXT hpp = { .sType = VK_STRUCTURE_TYPE_MEMORY_HOST_POINTER_PROPERTIES_EXT };
    if (c->GetMemoryHostPointerPropertiesEXT(c->dev, VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT, base, &hpp) != VK_SUCCESS
        || !hpp.memoryTypeBits) { *why = "the surface's pages cannot be imported"; return NULL; }
    const VkExternalMemoryBufferCreateInfo ext = { .sType = VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO,
                                                   .handleTypes = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT };
    const VkBufferCreateInfo bci = { .sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .pNext = &ext, .size = len,
                                     .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT, .sharingMode = VK_SHARING_MODE_EXCLUSIVE };
    kept k = { .surf = surf, .base = base, .len = len };
    if (c->CreateBuffer(c->dev, &bci, c->vk->alloc, &k.buf) != VK_SUCCESS) { *why = "vkCreateBuffer failed"; return NULL; }
    VkMemoryRequirements req;
    c->GetBufferMemoryRequirements(c->dev, k.buf, &req);
    const uint32_t types = req.memoryTypeBits & hpp.memoryTypeBits;
    uint32_t type = 0;
    while (type < c->mp.memoryTypeCount && !(types & (1u << type))) type++;
    const VkImportMemoryHostPointerInfoEXT imp = { .sType = VK_STRUCTURE_TYPE_IMPORT_MEMORY_HOST_POINTER_INFO_EXT,
                                                   .handleType = VK_EXTERNAL_MEMORY_HANDLE_TYPE_HOST_ALLOCATION_BIT_EXT,
                                                   .pHostPointer = (void *)base };
    const VkMemoryAllocateInfo mai = { .sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .pNext = &imp, .allocationSize = len,
                                       .memoryTypeIndex = type };
    if (type >= c->mp.memoryTypeCount || req.size > len || c->AllocateMemory(c->dev, &mai, c->vk->alloc, &k.mem) != VK_SUCCESS) {
        c->DestroyBuffer(c->dev, k.buf, c->vk->alloc); *why = "the host-pointer import failed"; return NULL;
    }
    if (c->BindBufferMemory(c->dev, k.buf, k.mem, 0) != VK_SUCCESS) {
        c->DestroyBuffer(c->dev, k.buf, c->vk->alloc); c->FreeMemory(c->dev, k.mem, c->vk->alloc);
        *why = "vkBindBufferMemory failed"; return NULL;
    }
    CFRetain(surf);
    k.used = ++c->tick;
    *lru = k;
    *imported = 1;
    c->imports++;
    return lru;
}

int bsv_surfcopy_run(bsv_surfcopy *c, const AVFrame *f, IOSurfaceRef surf, const bsv_surf_plan *p, int *imported,
                     const char **why)
{
    *imported = 0;
    AVHWFramesContext *fc = (AVHWFramesContext *)f->hw_frames_ctx->data;
    AVVulkanFramesContext *vfc = fc->hwctx;
    AVVkFrame *vkf = (AVVkFrame *)f->data[0];
    if (fc->device_ref->data != c->dev_ref->data) { *why = "the picture is on another Vulkan device"; return -1; }
    if (!vkf->img[0] || vkf->img[1]) { *why = "the picture is not one multi-planar image"; return -1; }
    const uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    kept *k = import(c, surf, p->map_len, imported, why);
    const uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    c->import_ns += t1 - t0;
    if (!k) return -1;
    vfc->lock_frame(fc, vkf);
    if (vkf->queue_family[0] != VK_QUEUE_FAMILY_IGNORED && vkf->queue_family[0] != c->qf) {
        vfc->unlock_frame(fc, vkf); *why = "the picture is owned by another queue family"; return -1;
    }
    VkResult r = c->ResetCommandBuffer(c->cmd, 0);
    const VkCommandBufferBeginInfo bi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                          .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT };
    if (r == VK_SUCCESS) r = c->BeginCommandBuffer(c->cmd, &bi);
    if (r == VK_SUCCESS) {
        const VkImageMemoryBarrier2 bar = {
            .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, .srcAccessMask = vkf->access[0],
            .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
            .oldLayout = vkf->layout[0], .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            .srcQueueFamilyIndex = vkf->queue_family[0], .dstQueueFamilyIndex = vkf->queue_family[0],
            .image = vkf->img[0],
            .subresourceRange = { .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT, .levelCount = 1, .layerCount = 1 },
        };
        c->CmdPipelineBarrier2(c->cmd, &(VkDependencyInfo){ .sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO,
                                                            .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &bar });
        VkBufferImageCopy reg[2];
        for (int i = 0; i < 2; i++)
            reg[i] = (VkBufferImageCopy){
                .bufferOffset = p->p[i].offset, .bufferRowLength = p->p[i].row_texels,
                .imageSubresource = { .aspectMask = i ? VK_IMAGE_ASPECT_PLANE_1_BIT : VK_IMAGE_ASPECT_PLANE_0_BIT, .layerCount = 1 },
                .imageOffset = { (int32_t)p->p[i].x, (int32_t)p->p[i].y, 0 }, .imageExtent = { p->p[i].w, p->p[i].h, 1 },
            };
        c->CmdCopyImageToBuffer(c->cmd, vkf->img[0], VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, k->buf, 2, reg);
        r = c->EndCommandBuffer(c->cmd);
    }
    if (r == VK_SUCCESS) {
        const VkSemaphoreSubmitInfo wait = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = vkf->sem[0],
                                             .value = vkf->sem_value[0], .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
        const VkSemaphoreSubmitInfo sig = { .sType = VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, .semaphore = vkf->sem[0],
                                            .value = vkf->sem_value[0] + 1, .stageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT };
        const VkCommandBufferSubmitInfo cbi = { .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, .commandBuffer = c->cmd };
        const VkSubmitInfo2 si = { .sType = VK_STRUCTURE_TYPE_SUBMIT_INFO_2, .waitSemaphoreInfoCount = 1, .pWaitSemaphoreInfos = &wait,
                                   .commandBufferInfoCount = 1, .pCommandBufferInfos = &cbi,
                                   .signalSemaphoreInfoCount = 1, .pSignalSemaphoreInfos = &sig };
        AVHWDeviceContext *dc = fc->device_ctx;
        // The queue lock libavcodec itself takes around every submit (vulkan.c ff_vk_exec_submit) in FFmpeg 9.0; it is
        // deprecated for VK_KHR_internally_synchronized_queues, which this device does not enable.
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
        c->vk->lock_queue(dc, c->qf, 0);
        r = c->QueueSubmit2(c->queue, 1, &si, c->fence);
        c->vk->unlock_queue(dc, c->qf, 0);
#pragma clang diagnostic pop
        if (r == VK_SUCCESS) {
            vkf->sem_value[0]++;
            vkf->layout[0] = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
            vkf->access[0] = VK_ACCESS_2_TRANSFER_READ_BIT;
        }
    }
    vfc->unlock_frame(fc, vkf);
    const uint64_t t = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    c->submit_ns += t - t1;
    if (r != VK_SUCCESS) { *why = "recording or submitting the copy failed"; return -1; }
    r = c->WaitForFences(c->dev, 1, &c->fence, VK_TRUE, UINT64_MAX);
    c->wait_ns += clock_gettime_nsec_np(CLOCK_UPTIME_RAW) - t;
    c->ResetFences(c->dev, 1, &c->fence);
    // A failed wait (device lost) leaves the picture unknown; the caller reports the frame as an error then.
    if (r != VK_SUCCESS) { *why = "waiting for the copy failed"; return -2; }
    return 0;
}

void bsv_surfcopy_flush(bsv_surfcopy *c)
{
    if (c) for (int i = 0; i < KEEP; i++) drop(c, &c->k[i]);
}

void bsv_surfcopy_free(bsv_surfcopy **cp)
{
    bsv_surfcopy *c = *cp;
    if (!c) return;
    bsv_surfcopy_flush(c);
    c->DestroyFence(c->dev, c->fence, c->vk->alloc);
    c->DestroyCommandPool(c->dev, c->pool, c->vk->alloc);
    av_buffer_unref(&c->dev_ref);
    free(c);
    *cp = NULL;
}
