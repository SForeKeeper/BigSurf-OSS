// Host VA-API double for exercising libbsvenc_vt.dylib's hardware VA backend (#772).
// Loaded at runtime by bsv_va_dl.c in place of /opt/bigsurf-va/lib, it serves FFmpeg's
// hwcontext_vaapi and vaapi_encode_{h264,h265} entry points, records the packed VA
// sequence/picture/slice/rate-control/HRD parameters for each submitted picture, and
// populates VACodedBufferSegment from vaapi_encode's own packed Annex-B headers so
// real VTCompressionSession calls emit complete avcC/hvcC CMSampleBuffers on macOS hosts.
#pragma once
#include <stdbool.h>
#include <stdint.h>

enum { BSV_MOCK_VA_MAX_PICS = 128 };

typedef struct {
    int profile;
    bool is_hevc;
    bool is_idr;
    uint32_t width, height;
    uint32_t intra_period, intra_idr_period, ip_period;
    uint32_t rc_mode;
    uint32_t bits_per_second, target_percentage, window_size, max_qp;
    uint32_t hrd_buffer_size, hrd_initial_fullness;
    uint32_t framerate;
    uint32_t slices;
    uint8_t surface_y0;
} bsv_mock_va_pic;

typedef struct {
    unsigned displays_opened, displays_terminated;
    unsigned configs_created, configs_destroyed;
    unsigned contexts_created, contexts_destroyed;
    unsigned surfaces_created, surfaces_destroyed;
    unsigned buffers_created, buffers_destroyed;
    unsigned pictures_submitted, sync_calls;
    unsigned pic_count;
    bsv_mock_va_pic pics[BSV_MOCK_VA_MAX_PICS];
} bsv_mock_va_snapshot;

void bsv_mock_va_reset(void);
void bsv_mock_va_set_fail_init(int fail);
void bsv_mock_va_get_snapshot(bsv_mock_va_snapshot *out);
