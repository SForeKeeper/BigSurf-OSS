// Record the clears and render area from nvmtl_vk_cmd_begin_pass. The framebuffer double can refuse an
// allocation so a retry can check that the skipped transfer never exposes the parked image's old contents.
// Build like ColourLayoutTests.m.
#include <assert.h>
#include "../plugin/NVMTLDevice.m"

static unsigned transfers, barriers, begins;
static VkClearColorValue transfer[2];
static VkImageSubresourceRange ranges[2];
static VkImageMemoryBarrier transitions[12];
static VkAttachmentDescription2 colour_attachment, resolve_attachment;
static VkRenderPass recorded_pass;
static unsigned copied_mip;
static VkClearColorValue load_colour;
static VkExtent2D extent, scissor;
static VkResult framebuffer_result;

static void capture_clear(VkCommandBuffer cb, VkImage img, VkImageLayout layout, const VkClearColorValue *colour,
                          uint32_t count, const VkImageSubresourceRange *range)
{
    assert(layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL && count == 1 && transfers < 2);
    transfer[transfers] = *colour;
    ranges[transfers++] = *range;
}

static void capture_barrier(VkCommandBuffer cb, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                            VkDependencyFlags flags, uint32_t nm, const VkMemoryBarrier *mem,
                            uint32_t nb, const VkBufferMemoryBarrier *buf, uint32_t ni, const VkImageMemoryBarrier *images)
{
    if (!ni) return;   // Readback also records command-wide memory barriers.
    assert(ni == 1 && barriers < sizeof transitions / sizeof transitions[0]);
    transitions[barriers++] = *images;
}

static VkResult framebuffer(VkDevice dev, const VkFramebufferCreateInfo *info, const VkAllocationCallbacks *alloc,
                            VkFramebuffer *out)
{
    if (framebuffer_result == VK_SUCCESS) *out = (VkFramebuffer)1;
    return framebuffer_result;
}

static void capture_begin(VkCommandBuffer cb, const VkRenderPassBeginInfo *info, VkSubpassContents contents)
{
    begins++;
    extent = info->renderArea.extent;
    recorded_pass = info->renderPass;
    load_colour = info->pClearValues[0].color;
}

static void end_pass(VkCommandBuffer cb) {}

static VkResult make_pass(VkDevice dev, const VkRenderPassCreateInfo *info, const VkAllocationCallbacks *alloc,
                          VkRenderPass *out)
{
    assert(info->attachmentCount == 1 && info->pAttachments[0].loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
    *out = (VkRenderPass)1;
    return VK_SUCCESS;
}

static VkResult make_shape(VkDevice dev, const VkRenderPassCreateInfo2 *info, const VkAllocationCallbacks *alloc,
                           VkRenderPass *out)
{
    const VkSubpassDescription2 *subpass = info->pSubpasses;
    assert(subpass->colorAttachmentCount == 1);
    colour_attachment = info->pAttachments[subpass->pColorAttachments[0].attachment];
    if (subpass->pResolveAttachments)
        resolve_attachment = info->pAttachments[subpass->pResolveAttachments[0].attachment];
    *out = (VkRenderPass)3;
    return VK_SUCCESS;
}

static void copy_to_buffer(VkCommandBuffer cmd, VkImage img, VkImageLayout layout, VkBuffer buf,
                           uint32_t count, const VkBufferImageCopy *region)
{
    assert(layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL && count == 1);
    copied_mip = region->imageSubresource.mipLevel;
}

// Follow the sibling across the real render and readback commands. Automatic pass transitions
// cover mip zero only. An UNDEFINED old layout on the sibling would discard its first-use zero.
static void check_sibling(nvk_cmdbuf *cmd, nvk_image *img, nvk_pass *pass, nvk_pipeline *pipe, int widen)
{
    nvmtl_vk_cmd_end_render(cmd);
    img->park_dirty = 1;
    img->mips = 2;
    img->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    g_opt = widen ? NVMTL_OPT_WIDE_CLEAR : 0;
    transfers = barriers = 0;
    assert(nvmtl_vk_cmd_begin_pass(cmd, pass, pipe) == 0);
    assert(!img->park_dirty && img->layout == NVMTL_COLOUR_REST);
    assert(transfers == (widen ? 1u : 2u));
    assert(transfer[0].float32[0] == 0 && ranges[0].levelCount == VK_REMAINING_MIP_LEVELS);
    if (widen) {
        assert(recorded_pass == pipe->rp && load_colour.float32[0] == 0.75f);
    } else {
        assert(transfer[1].float32[0] == 0.75f && ranges[1].baseMipLevel == 0 && ranges[1].levelCount == 1);
        assert(recorded_pass == pipe->rpv[1]);
    }

    nvmtl_vk_cmd_end_render(cmd);
    nvk_buffer dst = { .buf = (void *)5, .size = 4 };
    assert(nvmtl_vk_cmd_copy_image_to_buffer_level_layer(cmd, img, 0, 0, 1, 1, &dst, 0, 4, 1, 0) == 0);
    assert(copied_mip == 1 && barriers > 2);
    VkImageLayout sibling = VK_IMAGE_LAYOUT_UNDEFINED;
    for (unsigned i = 0; i < barriers; i++) {
        const VkImageMemoryBarrier *b = &transitions[i];
        if (b->subresourceRange.levelCount < 2) continue;
        assert(b->image == (VkImage)img->img && b->subresourceRange.baseMipLevel == 0);
        assert(b->oldLayout == sibling);
        sibling = b->newLayout;
    }
    assert(transitions[barriers - 1].oldLayout == NVMTL_COLOUR_REST && sibling == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
}

static void *seal_on_worker(void *recording)
{
    @autoreleasepool {
        BigSurfMTLCommandBuffer *a = (__bridge BigSurfMTLCommandBuffer *)recording;
        [a nvmtlSealPartWithSignal:nil value:0 restart:NO];
    }
    return NULL;
}

// Commit seals the final part even if an earlier one was submitted while Metal was still recording.
static void check_command_ownership(nvk_pass *pass, nvk_pipeline *pipe)
{
    BigSurfMTLCommandBuffer *a = [BigSurfMTLCommandBuffer new], *b = [BigSurfMTLCommandBuffer new];
    bs_gpu_stats = true;
    pass->col[0]->park_dirty = 1;
    assert(nvmtl_vk_cmd_empty_pass(&a->_c, pass) == 0);
    [b nvmtlSealPartWithSignal:nil value:0 restart:NO];
    assert(!b->_parkClearFolded && a->_c.park_clear_folded == 1);
    free(a->_c.fbs);
    a->_c.fbs = NULL;
    [a nvmtlSealPartWithSignal:nil value:0 restart:NO];
    assert(a->_parkClearFolded == 1 && !a->_c.park_clear_folded);
    pass->col[0]->park_dirty = 1;
    assert(nvmtl_vk_cmd_begin_pass(&a->_c, pass, pipe) == 0);
    nvmtl_vk_cmd_end_render(&a->_c);
    free(a->_c.fbs);
    a->_c.fbs = NULL;
    pthread_t worker;
    assert(!pthread_create(&worker, NULL, seal_on_worker, (__bridge void *)a));
    assert(!pthread_join(worker, NULL));
    assert(a->_parkClearFolded == 2 && !b->_parkClearFolded);
    bs_gpu_stats = false;
}

static void viewport(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkViewport *v) {}
static void capture_scissor(VkCommandBuffer cb, uint32_t first, uint32_t count, const VkRect2D *r)
{
    scissor = r->extent;
}

int main(void)
{
    g_state = 1;
    g_opt = NVMTL_OPT_WIDE_CLEAR;
    pvkCmdClearColorImage = capture_clear;
    pvkCmdPipelineBarrier = capture_barrier;
    pvkCreateFramebuffer = framebuffer;
    pvkCmdBeginRenderPass = capture_begin;
    pvkCmdEndRenderPass = end_pass;
    pvkCreateRenderPass = make_pass;
    pvkCreateRenderPass2 = make_shape;
    pvkCmdCopyImageToBuffer = copy_to_buffer;
    pvkCmdSetViewport = viewport;
    pvkCmdSetScissor = capture_scissor;
    nvk_cmdbuf cmd = { .cb = (void *)1 };
    nvk_image img = { .img = (void *)1, .view = (void *)2, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .samples = 1,
                      .w = 2880, .h = 192, .mips = 1, .layers = 1, .mtl_type = 2,
                      .layout = NVMTL_COLOUR_REST, .park_dirty = 1 };
    nvk_pipeline pipe = { .rp = (void *)1, .rpv = { [1] = (void *)2 }, .cfmt = img.fmt, .samples = 1 };
    // WindowServer uses a 2880 x 179 drawing area on a 2880 x 192 tiled Clear target.
    nvk_pass pass = { .w = 2880, .h = 179, .col = { &img }, .colview = { img.view },
                      .colw = { img.w }, .colh = { img.h }, .clear = {{ 0.75f, 0, 0, 1 }} };

    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0);
    fprintf(stderr, "widened Clear: %u render passes, %u transfer clears, %u image barriers\n", begins, transfers, barriers);
    assert(begins == 1 && !transfers && !barriers && !img.park_dirty);
    assert(recorded_pass == pipe.rp && load_colour.float32[0] == 0.75f);
    assert(extent.width == img.w && extent.height == img.h && scissor.width == pass.w && scissor.height == pass.h);

    nvmtl_vk_cmd_end_render(&cmd);
    img.park_dirty = 1;
    framebuffer_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) != 0);
    assert(begins == 1 && !transfers && img.park_dirty);
    framebuffer_result = VK_SUCCESS;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0 && !img.park_dirty);

    check_sibling(&cmd, &img, &pass, &pipe, 1);
    check_sibling(&cmd, &img, &pass, &pipe, 0);

    // A 2D attachment view of a 3D mip shares its Vulkan layout with the other depth slices.
    img.mtl_type = 7;
    img.mips = 1;
    img.layers = 4;
    img.park_dirty = 1;
    img.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    transfers = barriers = 0;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0);
    assert(transfers == 1 && recorded_pass == (VkRenderPass)3 && colour_attachment.loadOp == VK_ATTACHMENT_LOAD_OP_CLEAR);
    assert(colour_attachment.initialLayout == NVMTL_COLOUR_REST && colour_attachment.finalLayout == NVMTL_COLOUR_REST);
    assert(barriers == 3 && transitions[2].subresourceRange.layerCount == 1);
    img.mtl_type = 2;
    img.layers = 1;

    // Without widening, Metal's whole-attachment clear is one transfer followed by a loading pass.
    nvmtl_vk_cmd_end_render(&cmd);
    g_opt = 0;
    img.park_dirty = 1;
    img.mips = 1;
    transfers = barriers = 0;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0);
    assert(transfers == 1 && barriers == 2 && !img.park_dirty && recorded_pass == pipe.rpv[1]);
    assert(transfer[0].float32[0] == 0.75f && ranges[0].levelCount == 1 && extent.height == pass.h);

    // A partial Load with no widening must initialize pixels outside the scissors too.
    nvmtl_vk_cmd_end_render(&cmd);
    img.park_dirty = 1;
    pass.load = NVMTL_LOAD_COLOUR(0);
    transfers = barriers = 0;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0);
    assert(transfers == 1 && transfer[0].float32[0] == 0 && recorded_pass == pipe.rpv[1]);
    assert(ranges[0].levelCount == VK_REMAINING_MIP_LEVELS && !img.park_dirty);

    // Empty encoders use the same attachment load operations as encoders with draws.
    nvmtl_vk_cmd_end_render(&cmd);
    g_opt = NVMTL_OPT_WIDE_CLEAR;
    pass.load = 0;
    img.park_dirty = 1;
    transfers = barriers = 0;
    assert(nvmtl_vk_cmd_empty_pass(&cmd, &pass) == 0);
    assert(!transfers && !barriers && !img.park_dirty && extent.height == img.h && load_colour.float32[0] == 0.75f);

    check_command_ownership(&pass, &pipe);

    // A partial MSAA resolve preserves the rest of the freshly taken destination as zero.
    nvk_image resolve = img;
    resolve.img = (void *)3;
    resolve.view = (void *)4;
    resolve.park_dirty = 1;
    resolve.layout = VK_IMAGE_LAYOUT_UNDEFINED;
    img.samples = pipe.samples = 4;
    pass.res[0] = &resolve;
    pass.resview[0] = resolve.view;
    pass.resw[0] = img.w;
    pass.resh[0] = img.h;
    pass.load = NVMTL_LOAD_COLOUR(0);
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0);
    assert(transfers == 1 && transfer[0].float32[0] == 0 && !resolve.park_dirty);
    assert(extent.height == 179 && recorded_pass == (VkRenderPass)3);
    assert(resolve_attachment.loadOp == VK_ATTACHMENT_LOAD_OP_LOAD && resolve_attachment.storeOp == VK_ATTACHMENT_STORE_OP_STORE);
    assert(resolve_attachment.initialLayout == NVMTL_COLOUR_REST && resolve_attachment.finalLayout == NVMTL_COLOUR_REST);
    assert(barriers == 3 && transitions[2].image == (VkImage)resolve.img);
    assert(transitions[2].oldLayout == VK_IMAGE_LAYOUT_GENERAL && transitions[2].newLayout == resolve_attachment.initialLayout);
    nvmtl_vk_cmd_end_render(&cmd);
    resolve.park_dirty = 1;
    pass.h = img.h;
    transfers = barriers = 0;
    framebuffer_result = VK_ERROR_OUT_OF_DEVICE_MEMORY;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) != 0 && resolve.park_dirty && !transfers);
    framebuffer_result = VK_SUCCESS;
    assert(nvmtl_vk_cmd_begin_pass(&cmd, &pass, &pipe) == 0 && !resolve.park_dirty && !transfers && recorded_pass == pipe.rpv[1]);

    nvmtl_vk_cmd_end_render(&cmd);
    free(cmd.fbs);
    return 0;
}
