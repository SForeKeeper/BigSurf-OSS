// Capture the Vulkan calls made by the Metal plugin. ANV can emit identical
// sampler state for different layouts, so pixels alone cannot detect a wrong
// finalLayout or a descriptor written with a transfer layout.
// Build with the plugin's clang flags and frameworks from build.py, replacing
// -bundle and plugin/NVMTLDevice.m with tests/ColourLayoutTests.m.
#include <assert.h>
#include "../plugin/NVMTLDevice.m"

static VkImageLayout sampled_layout;
static VkImageLayout expected_initial, expected_subpass;
static int expect_resolve;

static void capture_descriptor(VkDevice device, uint32_t count, const VkWriteDescriptorSet *writes,
                               uint32_t copies, const VkCopyDescriptorSet *copy)
{
    assert(count == 1 && writes[0].descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE);
    sampled_layout = writes[0].pImageInfo[0].imageLayout;
}

static VkResult capture_pass(VkDevice device, const VkRenderPassCreateInfo *info,
                             const VkAllocationCallbacks *allocator, VkRenderPass *out)
{
    const VkSubpassDescription *sp = info->pSubpasses;
    const VkAttachmentReference colour = sp->pColorAttachments[0];
    assert(colour.layout == expected_subpass);
    const VkAttachmentDescription *att = &info->pAttachments[colour.attachment];
    assert(att->initialLayout == expected_initial && att->finalLayout == sampled_layout);
    if (expect_resolve) {
        const VkAttachmentDescription *res = &info->pAttachments[sp->pResolveAttachments[0].attachment];
        assert(res->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED && res->finalLayout == sampled_layout);
    }
    *out = (VkRenderPass)1;
    return VK_SUCCESS;
}

static VkResult capture_shape(VkDevice device, const VkRenderPassCreateInfo2 *info,
                              const VkAllocationCallbacks *allocator, VkRenderPass *out)
{
    // Both MSAA colours are present, but Metal only requests the second resolve.
    const VkSubpassDescription2 *sp = info->pSubpasses;
    assert(sp->colorAttachmentCount == 2 && sp->pResolveAttachments[0].attachment == VK_ATTACHMENT_UNUSED);
    const VkAttachmentDescription2 *load = &info->pAttachments[sp->pColorAttachments[0].attachment];
    const VkAttachmentDescription2 *clear = &info->pAttachments[sp->pColorAttachments[1].attachment];
    const VkAttachmentDescription2 *resolve = &info->pAttachments[sp->pResolveAttachments[1].attachment];
    assert(load->initialLayout == sampled_layout && load->finalLayout == sampled_layout);
    assert(clear->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED && clear->finalLayout == sampled_layout);
    assert(resolve->initialLayout == VK_IMAGE_LAYOUT_UNDEFINED && resolve->finalLayout == sampled_layout);
    *out = (VkRenderPass)1;
    return VK_SUCCESS;
}

int main(void)
{
    g_descriptor_state = 1;
    g_heapSet = (VkDescriptorSet)1;
    g_bindless = 1;
    g_coverage_feedback = 1;
    pvkUpdateDescriptorSets = capture_descriptor;
    nvk_image image = { .view = (void *)1, .fmt = VK_FORMAT_B8G8R8A8_UNORM, .samples = 1,
                        .usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT };
    nvk_image next_target = {0};
    nvk_pass producer = { .col = { &image }, .colfmt = { image.fmt } };
    nvk_pass consumer = { .col = { &next_target }, .colfmt = { image.fmt } };
    nvk_cmdbuf cmd = {0};
    assert(nvmtl_vk_bind_fragment_texture(&cmd, 0, image.view, &image, &producer) == 0);
    assert(sampled_layout == VK_IMAGE_LAYOUT_ATTACHMENT_FEEDBACK_LOOP_OPTIMAL_EXT);
    expected_subpass = sampled_layout;
    assert(nvmtl_vk_bind_fragment_texture(&cmd, 0, image.view, &image, &consumer) == 0);
    assert(sampled_layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    free(cmd.table);

    pvkCreateRenderPass = capture_pass;
    pvkCreateRenderPass2 = capture_shape;
    nvk_pipeline p = { .samples = 1, .cfmt = VK_FORMAT_B8G8R8A8_UNORM };
    VkRenderPass pass = VK_NULL_HANDLE;
    expected_initial = VK_IMAGE_LAYOUT_UNDEFINED;
    assert(nvmtl_make_render_pass(&p, 0, &pass) == VK_SUCCESS && pass);

    p.samples = 4;
    expected_initial = sampled_layout;
    expected_subpass = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    expect_resolve = 1;
    pass = VK_NULL_HANDLE;
    assert(nvmtl_make_render_pass(&p, NVMTL_LOAD_COLOUR(0), &pass) == VK_SUCCESS && pass);

    p.ncol = 2;
    p.cfmts[0] = p.cfmts[1] = p.cfmt;
    p.rmask = 3;
    pass = VK_NULL_HANDLE;
    assert(nvmtl_make_render_pass_shape(&p, NVMTL_LOAD_COLOUR(0), 2, 0, 0, 0, 0, &pass) == VK_SUCCESS && pass);
    return 0;
}
