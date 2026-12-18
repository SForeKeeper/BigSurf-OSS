#include <assert.h>
#include <vulkan/vulkan_core.h>
#include "../plugin/nvmtl_rp_deps.h"

// Build: clang -I <userland>/src/mesa/include tests/RpDepsTests.c
int main(void) {
    // Every kind of GPU write the plugin records reaches the next render pass: attachments, shader stores (compute and
    // fragment), transfers (blits, copies, clears, the import upload).
    const VkAccessFlags writes = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT |
                                 VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    assert((NVMTL_RP_SRC_ACCESS & writes) == writes);
    // Every access a pass or the command after it makes sees them.
    const VkAccessFlags uses = writes | VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT |
                               VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT |
                               VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | VK_ACCESS_SHADER_READ_BIT |
                               VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                               VK_ACCESS_TRANSFER_READ_BIT;
    assert((NVMTL_RP_DST_ACCESS & uses) == uses);
    // No generic or host access at a pass boundary: on ANV those are the L3 flush and the state and instruction cache
    // invalidates this header exists to keep out of every pass.
    const VkAccessFlags generic = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT | VK_ACCESS_HOST_READ_BIT |
                                  VK_ACCESS_HOST_WRITE_BIT;
    assert(!(NVMTL_RP_SRC_ACCESS & generic) && !(NVMTL_RP_DST_ACCESS & generic));
    // The command buffer's last barrier hands every GPU write to the host.
    assert((NVMTL_END_SRC_ACCESS & writes) == writes);
    assert(NVMTL_END_DST_ACCESS & VK_ACCESS_HOST_READ_BIT);
    return 0;
}
