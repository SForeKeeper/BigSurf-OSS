#ifndef NVMTL_FEEDBACK_H
#define NVMTL_FEEDBACK_H

#include <stdint.h>

// Coverage-feedback attachments: which passes take the feedback-loop layout, which images are created with its usage,
// and which sampled bindings name it. Needs <vulkan/vulkan_core.h> before it. `on` is the device's
// attachmentFeedbackLoopLayout feature.
//
// A render pass and its pipeline are built from the format the pass draws in, and that is the attachment VIEW's format.
// An image is created from its own format. The two differ when a texture is drawn through a view in its sRGB/linear
// pair's format: AppleMetalOpenGLRenderer draws a window's BGRA8Unorm_sRGB IOSurface through a BGRA8Unorm view. The
// usage rule read the image's own format only, so that pass was refused ("color attachment lacks feedback usage") and
// no OpenGL frame reached its window (#952). The usage rule below covers the pair as well.

// The other member of a format's sRGB/linear pair, 0 when it has none.
static inline uint32_t nvmtl_vk_srgb_pair(uint32_t f)
{
    switch (f) {
        case VK_FORMAT_R8_UNORM: return VK_FORMAT_R8_SRGB;                          case VK_FORMAT_R8_SRGB: return VK_FORMAT_R8_UNORM;
        case VK_FORMAT_R8G8_UNORM: return VK_FORMAT_R8G8_SRGB;                      case VK_FORMAT_R8G8_SRGB: return VK_FORMAT_R8G8_UNORM;
        case VK_FORMAT_R8G8B8A8_UNORM: return VK_FORMAT_R8G8B8A8_SRGB;              case VK_FORMAT_R8G8B8A8_SRGB: return VK_FORMAT_R8G8B8A8_UNORM;
        case VK_FORMAT_B8G8R8A8_UNORM: return VK_FORMAT_B8G8R8A8_SRGB;              case VK_FORMAT_B8G8R8A8_SRGB: return VK_FORMAT_B8G8R8A8_UNORM;
        case VK_FORMAT_A8B8G8R8_UNORM_PACK32: return VK_FORMAT_A8B8G8R8_SRGB_PACK32; case VK_FORMAT_A8B8G8R8_SRGB_PACK32: return VK_FORMAT_A8B8G8R8_UNORM_PACK32;
        default: return 0;
    }
}

// A pass drawing `format` at `samples` takes the feedback-loop layout for that attachment. RenderBox reads its coverage
// and filter attachments in place.
static inline int nvmtl_feedback_format(int on, VkFormat format, uint32_t samples)
{
    return on && samples <= 1
        && (format == VK_FORMAT_R16G16_SFLOAT || format == VK_FORMAT_R16G16B16A16_SFLOAT
            || format == VK_FORMAT_B8G8R8A8_UNORM);
}

// The usage an image is created with: the feedback-loop bit when a pass can take that layout on it, in its own format
// or, for a mutable image, in its sRGB/linear pair's.
static inline VkImageUsageFlags nvmtl_feedback_usage(int on, const VkImageCreateInfo *image)
{
    const VkImageUsageFlags required = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    const int drawn = nvmtl_feedback_format(on, image->format, image->samples)
        || ((image->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT)
            && nvmtl_feedback_format(on, (VkFormat)nvmtl_vk_srgb_pair(image->format), image->samples));
    return image->usage | (drawn && (image->usage & required) == required ? VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT : 0);
}

// A pass drawing `format` on an image created with `usage`: 1 it is a feedback pass, 0 it is a plain one, -1 the image
// cannot take the layout the pass was built with.
static inline int nvmtl_feedback_pass(int on, VkFormat format, uint32_t samples, VkImageUsageFlags usage)
{
    if (!nvmtl_feedback_format(on, format, samples)) return 0;
    return usage & VK_IMAGE_USAGE_ATTACHMENT_FEEDBACK_LOOP_BIT_EXT ? 1 : -1;
}

// A fragment texture that is also the pass's attachment, drawn in `format`, is bound in the feedback-loop layout when
// the pass holds it in that layout. An image carrying the usage for its pair's sake stays a plain binding in a pass
// that draws its own format.
static inline int nvmtl_feedback_bind(int on, VkFormat format, uint32_t samples, VkImageUsageFlags usage)
{ return nvmtl_feedback_pass(on, format, samples, usage) == 1; }

// The fragment texture slots that sample an attachment of the open pass: one bit per slot, 128 slots (NVMTL_NTEX).
// A draw that samples the attachment it writes needs a feedback-loop barrier before it, so that it reads what earlier
// draws of the pass wrote; a draw with no such slot bound cannot read the attachment and needs none (Vulkan 1.3,
// "Render Pass Feedback Loop"; ANV likewise flushes only for a barrier the application records). The mask follows
// each successful bind of a slot: set when the slot is bound to the attachment in the feedback-loop layout
// (FEEDBACK != 0), cleared when it is bound to any other texture or to nil. A pass with 57 draws of which the first
// few sample the target then carries barriers for those draws only, not for every draw to the pass's end (#1045).
enum { NVMTL_FEEDBACK_SLOTS = 128 };
static inline void nvmtl_feedback_slot_bind(uint64_t mask[2], unsigned index, int feedback)
{
    if (index >= NVMTL_FEEDBACK_SLOTS) return;
    const uint64_t bit = 1ull << (index & 63);
    if (feedback) mask[index >> 6] |= bit;
    else mask[index >> 6] &= ~bit;
}
static inline int nvmtl_feedback_slots_any(const uint64_t mask[2]) { return (mask[0] | mask[1]) != 0; }

#endif
