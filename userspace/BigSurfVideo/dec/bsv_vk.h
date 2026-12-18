// The Vulkan Video device on Mesa ANV shared by bsv-dec --vk and libbsvdec_vt.dylib's vulkan back end (#112 V2, V3).
#pragma once
#define VK_NO_PROTOTYPES
#include <vulkan/vulkan.h>

#include <libavcodec/avcodec.h>
#include <libavutil/buffer.h>

typedef void (*bsv_vk_log_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// A libavcodec Vulkan device on the ICD at icd (one per process is enough; it is not freed). host_map: also enable
// VK_EXT_external_memory_host when the driver offers it. NULL on failure, with the reason logged.
AVBufferRef *bsv_vk_device(const char *icd, int host_map, bsv_vk_log_fn log);

// get_format for a Vulkan-only decode: AV_PIX_FMT_VULKAN or none (no silent software fallback).
enum AVPixelFormat bsv_vk_pick_format(AVCodecContext *c, const enum AVPixelFormat *fmts);
