#include <assert.h>
#include <stdint.h>
#include <vulkan/vulkan_core.h>
#include "../plugin/nvmtl_feedback.h"

// Build: xcrun clang -fsanitize=address,undefined -Wall -Wextra -I <userland>/src/mesa/include tests/FeedbackUsageTests.c -o FeedbackUsageTests && ./FeedbackUsageTests

#define FB VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT

// The create info of a colour texture as nvmtl_vk.c builds it.
static VkImageCreateInfo image(VkFormat format, uint32_t samples, VkImageCreateFlags flags, VkImageUsageFlags usage)
{
    VkImageCreateInfo i = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, NULL, flags, VK_IMAGE_TYPE_2D, format, { 1942, 1360, 1 }, 1, 1,
        (VkSampleCountFlagBits)samples, VK_IMAGE_TILING_OPTIMAL, usage, VK_SHARING_MODE_EXCLUSIVE, 0, NULL, VK_IMAGE_LAYOUT_UNDEFINED };
    return i;
}
// Every 1-sample format a texture created in `format` can be drawn in: its own, and its pair's when it is mutable.
// The image the pass rule is asked about must be one the pass may begin on.
static void drawable_everywhere(VkFormat format, VkImageCreateFlags flags, VkImageUsageFlags usage)
{
    const VkImageCreateInfo i = image(format, 1, flags, usage);
    const VkImageUsageFlags made = nvmtl_feedback_usage(1, &i);
    assert(nvmtl_feedback_pass(1, format, 1, made) >= 0);
    const uint32_t pair = nvmtl_vk_srgb_pair(format);
    if (pair && (flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)) assert(nvmtl_feedback_pass(1, (VkFormat)pair, 1, made) >= 0);
}

int main(void) {
    const VkImageUsageFlags target = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    const VkImageCreateFlags mutable = VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    {   // #952: an OpenGL window's drawable. The IOSurface texture is BGRA8Unorm_sRGB, and AppleMetalOpenGLRenderer
        // draws the frame into it through a BGRA8Unorm view. That pass is a feedback pass and begins.
        const VkImageCreateInfo i = image(VK_FORMAT_B8G8R8A8_SRGB, 1, mutable, target);
        const VkImageUsageFlags made = nvmtl_feedback_usage(1, &i);
        assert(made == (target | FB));
        assert(nvmtl_feedback_pass(1, VK_FORMAT_B8G8R8A8_UNORM, 1, made) == 1);
        // Drawn in its own format it is a plain pass, and sampling it there is a plain binding.
        assert(nvmtl_feedback_pass(1, VK_FORMAT_B8G8R8A8_SRGB, 1, made) == 0);
        assert(!nvmtl_feedback_bind(1, VK_FORMAT_B8G8R8A8_SRGB, 1, made));
        // Sampled inside the pass that draws it through the linear view, it is bound in the layout that pass holds it in.
        assert(nvmtl_feedback_bind(1, VK_FORMAT_B8G8R8A8_UNORM, 1, made));
    }
    {   // A buffer texture whose pair the driver refused stays single-format: no view in the pair's format exists, so
        // it keeps its usage.
        const VkImageCreateInfo i = image(VK_FORMAT_B8G8R8A8_SRGB, 1, 0, target);
        assert(nvmtl_feedback_usage(1, &i) == target);
    }
    {   // The formats RenderBox reads in place, as before: WindowServer's BGRA8Unorm surfaces and its coverage targets.
        const VkFormat own[3] = { VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R16G16_SFLOAT, VK_FORMAT_R16G16B16A16_SFLOAT };
        for (int k = 0; k < 3; k++) for (int m = 0; m < 2; m++) {
            const VkImageCreateInfo i = image(own[k], 1, m ? mutable : 0, target);
            const VkImageUsageFlags made = nvmtl_feedback_usage(1, &i);
            assert(made == (target | FB));
            assert(nvmtl_feedback_pass(1, own[k], 1, made) == 1 && nvmtl_feedback_bind(1, own[k], 1, made));
        }
        // A BGRA8Unorm image drawn through its sRGB view is a plain pass.
        const VkImageCreateInfo i = image(VK_FORMAT_B8G8R8A8_UNORM, 1, mutable, target);
        assert(!nvmtl_feedback_bind(1, VK_FORMAT_B8G8R8A8_SRGB, 1, nvmtl_feedback_usage(1, &i)));
    }
    {   // Formats whose pair is not read in place keep their usage.
        const VkFormat plain[4] = { VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8_SRGB, VK_FORMAT_R32G32B32A32_SFLOAT };
        for (int k = 0; k < 4; k++) { const VkImageCreateInfo i = image(plain[k], 1, mutable, target); assert(nvmtl_feedback_usage(1, &i) == target); }
    }
    {   // The layout needs an image that is both drawn and sampled; a multisample target is never a feedback attachment.
        VkImageCreateInfo i = image(VK_FORMAT_B8G8R8A8_SRGB, 1, mutable, VK_IMAGE_USAGE_SAMPLED_BIT);
        assert(nvmtl_feedback_usage(1, &i) == VK_IMAGE_USAGE_SAMPLED_BIT);
        i = image(VK_FORMAT_B8G8R8A8_SRGB, 1, mutable, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        assert(nvmtl_feedback_usage(1, &i) == VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
        i = image(VK_FORMAT_B8G8R8A8_SRGB, 2, mutable, target);
        assert(nvmtl_feedback_usage(1, &i) == target);
        assert(nvmtl_feedback_pass(1, VK_FORMAT_B8G8R8A8_UNORM, 2, target) == 0);
    }
    {   // Without the device feature nothing carries the usage and no pass asks for it.
        const VkImageCreateInfo i = image(VK_FORMAT_B8G8R8A8_SRGB, 1, mutable, target);
        assert(nvmtl_feedback_usage(0, &i) == target);
        assert(nvmtl_feedback_pass(0, VK_FORMAT_B8G8R8A8_UNORM, 1, target) == 0);
    }
    {   // A pass may begin on every drawn-and-sampled texture, in each format the texture can be drawn in.
        const VkFormat all[] = { VK_FORMAT_R8_UNORM, VK_FORMAT_R8_SRGB, VK_FORMAT_R8G8_UNORM, VK_FORMAT_R8G8_SRGB,
            VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB, VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB,
            VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32, VK_FORMAT_R16G16_SFLOAT,
            VK_FORMAT_R16G16B16A16_SFLOAT, VK_FORMAT_A2B10G10R10_UNORM_PACK32 };
        for (unsigned k = 0; k < sizeof all / sizeof all[0]; k++) { drawable_everywhere(all[k], 0, target); drawable_everywhere(all[k], mutable, target); }
        // The image the pass rule still refuses is one made outside these rules.
        assert(nvmtl_feedback_pass(1, VK_FORMAT_B8G8R8A8_UNORM, 1, target) == -1);
    }
    {   // #1045: the slots that sample the pass's attachment. A draw needs the feedback-loop barrier only while one
        // is bound: rebinding the slot to another texture or to nil ends it, and another slot's bind does not.
        uint64_t m[2] = { 0, 0 };
        assert(!nvmtl_feedback_slots_any(m));
        nvmtl_feedback_slot_bind(m, 3, 1);   assert(nvmtl_feedback_slots_any(m));
        nvmtl_feedback_slot_bind(m, 4, 0);   assert(nvmtl_feedback_slots_any(m));    // an unrelated slot's plain bind
        nvmtl_feedback_slot_bind(m, 3, 0);   assert(!nvmtl_feedback_slots_any(m));   // the slot rebound or set to nil
        nvmtl_feedback_slot_bind(m, 0, 1); nvmtl_feedback_slot_bind(m, 127, 1);      // two slots alias, in both words
        nvmtl_feedback_slot_bind(m, 0, 0);   assert(nvmtl_feedback_slots_any(m));
        nvmtl_feedback_slot_bind(m, 127, 0); assert(!nvmtl_feedback_slots_any(m));
        nvmtl_feedback_slot_bind(m, 128, 1); assert(!nvmtl_feedback_slots_any(m));   // no such slot
    }
    // The pair is symmetric, so the rule holds whichever member the texture was created in.
    for (uint32_t f = 0; f < 200; f++) { const uint32_t p = nvmtl_vk_srgb_pair(f); assert(!p || nvmtl_vk_srgb_pair(p) == f); }
    return 0;
}
