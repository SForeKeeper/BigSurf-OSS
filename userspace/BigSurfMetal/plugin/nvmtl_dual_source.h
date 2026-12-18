/* SPDX-License-Identifier: MIT */
#ifndef NVMTL_DUAL_SOURCE_H
#define NVMTL_DUAL_SOURCE_H

/* Vulkan VkBlendFactor SRC1_COLOR through ONE_MINUS_SRC1_ALPHA are 15..18.
 * Metal's Source1* values have the same order. */
static inline int nvmtl_is_src1_factor(unsigned factor)
{
    return factor >= 15 && factor <= 18;
}

enum nvmtl_dual_source_error {
    NVMTL_DUAL_OK, NVMTL_DUAL_UNSUPPORTED, NVMTL_DUAL_ATTACHMENT, NVMTL_DUAL_OUTPUT
};
/* src1_attachments is the mask of enabled blends that read the secondary colour.
 * Shared by SPIR-V and NIR ingress after route reflection has identified Index 1. */
static inline enum nvmtl_dual_source_error
nvmtl_dual_source_check(int supported, int index1, unsigned attachment_count,
                       unsigned src1_attachments)
{
    if ((index1 || src1_attachments) && !supported) return NVMTL_DUAL_UNSUPPORTED;
    if (!src1_attachments) return NVMTL_DUAL_OK;
    /* This backend's dual-source interface is colour 0 only (one attachment). */
    if (src1_attachments != 1 || attachment_count > 1) return NVMTL_DUAL_ATTACHMENT;
    if (!index1) return NVMTL_DUAL_OUTPUT;
    return NVMTL_DUAL_OK;
}
#endif
