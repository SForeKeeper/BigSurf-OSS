#ifndef NVMTL_RP_DEPS_H
#define NVMTL_RP_DEPS_H

// #118: the access scopes of every render pass's two external dependencies (EXTERNAL -> 0 and 0 -> EXTERNAL) and of the
// one barrier a command buffer ends with. Needs <vulkan/vulkan_core.h> before it.
//
// A Metal render encoder must see every earlier GPU write in its command buffer and queue, and later work must see its
// writes. The dependencies used to say so with MEMORY_WRITE -> MEMORY_READ | MEMORY_WRITE. ANV maps a destination
// MEMORY_WRITE to ANV_PIPE_BARRIER_FLUSH_BITS (tile and data cache flush: an L3 flush, which also rules out Xe2's
// RESOURCE_BARRIER) and MEMORY_READ to ANV_PIPE_INVALIDATE_BITS (state, instruction, constant, VF, texture and aux
// table invalidate), refs/mesa-xe/src/intel/vulkan/genX_cmd_buffer.c anv_pipe_invalidate_bits_for_access_flags and
// can_use_resource_barrier. Every render pass boundary therefore flushed L3 to memory and dropped the GPU's state and
// instruction caches; WindowServer draws 130-160 passes a frame in the space-switch phase (R8/R9), and an
// almost-empty pass costs 13-17 us on the GPU (BigSurfPass, R4 and R9).
//
// The scopes below name the write kinds the plugin's commands make (colour and depth attachments, shader stores,
// transfers: blits, copies, clears) and the accesses a pass or a following command makes. They give ANV render
// target, depth and data-port flushes and texture, constant and VF invalidates, what it emits for a Linux application
// that names its accesses. The stages stay ALL_COMMANDS. Host access is not in either scope: the command buffer ends
// with one barrier to HOST (nvmtl_vk_submit_begin_at), which is where Metal makes a buffer's writes visible to the CPU.
#define NVMTL_RP_SRC_ACCESS ((VkAccessFlags)(VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | \
    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT))
#define NVMTL_RP_DST_ACCESS ((VkAccessFlags)(VK_ACCESS_INDIRECT_COMMAND_READ_BIT | VK_ACCESS_INDEX_READ_BIT | \
    VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT | \
    VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | \
    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | \
    VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT))
// The command buffer's last barrier: every GPU write before it available and visible to the host.
#define NVMTL_END_SRC_ACCESS NVMTL_RP_SRC_ACCESS
#define NVMTL_END_DST_ACCESS ((VkAccessFlags)(VK_ACCESS_HOST_READ_BIT | VK_ACCESS_HOST_WRITE_BIT))

#endif
