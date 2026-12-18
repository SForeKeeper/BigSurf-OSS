// Public C entry-point table for libbsvenc_vt.dylib, the in-process VideoToolbox encoder
// for H.264 (avc1) and HEVC (hvc1) (#466, #772).
//
// Loading libbsvenc_vt.dylib never registers an encoder automatically: a caller (the
// Metal plugin's Intel branch, bsv-vtlist, or vtenc_test) looks up BSVEncVT_API() via
// dlsym and explicitly calls reg() (for the software libavcodec or hardware libva
// backend) or register_diagnostic() (for the no-backend ABI probe).
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CoreMedia.h>
#include <stdbool.h>
#include <stdint.h>

typedef void (*bsv_encvt_log_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

enum {
    BSV_ENCVT_NONE = 0,   // diagnostic mode: accepts properties, refuses encode with NotAvailableNow
    BSV_ENCVT_SW   = 1,   // software libavcodec backend (libx264 for avc1, libx265 for hvc1)
    BSV_ENCVT_VA   = 2,   // hardware libva backend (h264_vaapi for avc1, hevc_vaapi for hvc1)
};

enum { BSV_ENCVT_API_VERSION = 1, BSV_ENCVT_CODECS = 2 };

#define BSV_ENCVT_H264_ID "org.bigsurf.videoencoder.avc1"
#define BSV_ENCVT_HEVC_ID "org.bigsurf.videoencoder.hvc1"
#define BSV_ENCVT_DIAG_H264_ID "org.bigsurf.videoencoder.diagnostic.avc1"
#define BSV_ENCVT_DIAG_HEVC_ID "org.bigsurf.videoencoder.diagnostic.hvc1"
#define BSV_ENCVT_BACKEND_KEY "BigSurfEncoderBackendAvailable"

typedef struct {
    uint64_t created, started, encode_refused, invalidated, finalized;
    uint64_t frames_in, samples_out, keyframes_out, encode_errors, reconfigs;
} bsv_encvt_counts;

typedef struct {
    uint32_t version;
    bool backend_available;
    // Registers the low-rating diagnostic IDs with BSV_ENCVT_NONE so ABI/property
    // probes can run without claiming real encode capability (#771).
    OSStatus (*register_diagnostic)(void);
    // Registers org.bigsurf.videoencoder.{avc1,hvc1} at VTRating 1000 for `backend`
    // (BSV_ENCVT_SW or BSV_ENCVT_VA; BSV_ENCVT_VA advertises VTIsHardwareAccelerated=true).
    // `va_lib` names the libva directory (default /opt/bigsurf-va/lib) or a mock .dylib;
    // `drm_device` names the DRM render node (NULL lets hwcontext_vaapi probe /dev/dri/renderD128..135).
    // Returns the number of codecs registered (BSV_ENCVT_CODECS), or 0 on invalid arguments/error.
    int (*reg)(int backend, const char *va_lib, const char *drm_device, bsv_encvt_log_fn log);
    void (*counts)(bsv_encvt_counts *out);
} bsv_encvt_api;

const bsv_encvt_api *BSVEncVT_API(void);
