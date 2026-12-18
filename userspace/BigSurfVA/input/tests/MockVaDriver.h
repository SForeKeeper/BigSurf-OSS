/* SPDX-License-Identifier: MIT */
/* Shared state between the in-process libva mock backend (mock_drv_video.so)
 * and FfmpegPipelineTests so host tests can inspect exact VA surface lifetimes,
 * rate-control buffers, VPP color parameters, CPU image-upload counts, and
 * injected hardware/driver submission errors without a GPU (#781).
 */
#ifndef BVA_MOCK_VA_DRIVER_H
#define BVA_MOCK_VA_DRIVER_H

#include <stdint.h>
#include <va/va.h>
#include <va/va_enc_h264.h>
#include <va/va_vpp.h>

#define MOCK_MAX_SURFACES 256

typedef struct {
    int active;
    int is_userptr;
    uint32_t fourcc;
    uint32_t width, height;
    uintptr_t userptr_base;
    uint32_t data_size;
    uint32_t num_planes;
    uint32_t pitches[2];
    uint32_t offsets[2];
} mock_surface_info;

typedef struct {
    unsigned userptr_imports;
    unsigned pool_surfaces_created;
    unsigned surfaces_destroyed;
    unsigned active_userptr_surfaces;
    unsigned active_pool_surfaces;
    unsigned cpu_image_ops;
    unsigned cpu_image_maps;
    unsigned vpp_renders;
    unsigned enc_pictures;
    unsigned idr_pictures;
    unsigned sync_buffer_probes;
    unsigned sync_buffer_waits;
    unsigned sync_surface_calls;
    unsigned terminate_calls;

    VAProfile last_enc_profile;
    VAEntrypoint last_enc_entrypoint;
    uint32_t last_rc_mode;

    int has_seq, has_pic, has_rc, has_hrd, has_fr, has_vpp;
    VAEncSequenceParameterBufferH264 last_seq;
    VAEncPictureParameterBufferH264 last_pic;
    VAEncMiscParameterRateControl last_rc;
    VAEncMiscParameterHRD last_hrd;
    VAEncMiscParameterFrameRate last_fr;

    VASurfaceID vpp_input_surface;
    VASurfaceID vpp_output_surface;
    VAProcColorStandardType vpp_in_std, vpp_out_std;
    uint8_t vpp_in_range, vpp_out_range;
    VARectangle vpp_in_rect, vpp_out_rect;

    /* Fault and timing injection knobs set by FfmpegPipelineTests. */
    uint64_t sync_delay_ns;
    int fail_userptr_create;
    int fail_vpp_end;
    int fail_encode_begin;
    int fail_encode_end;
    int fail_sync_buffer;
    int disable_enc_slice_lp;

    VASurfaceID last_userptr_surface;
    mock_surface_info surfaces[MOCK_MAX_SURFACES];
} mock_va_state_t;

extern mock_va_state_t mock_va_state;
void mock_va_reset(void);

#endif
