// libbsvdec_vt.dylib (#112 stages V3, V4): the VideoToolbox decoder for H.264, HEVC, AV1 and VP9. Its one export, BSVDecVT_API,
// returns this table, so a caller (the Metal plugin's Intel branch, vtdec_test) dlopens the library and looks up a
// single symbol.
#pragma once

typedef void (*bsv_decvt_log_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

enum { BSV_DECVT_SW = 0, BSV_DECVT_VULKAN = 1 };
enum { BSV_DECVT_API_VERSION = 1, BSV_DECVT_CODECS = 6 };   // avc1, avc3, hvc1, hev1, av01, vp09

typedef struct {
    unsigned sessions;    // sessions taken (startSession returned noErr)
    unsigned refused;     // sessions declined (VideoToolbox picks the next decoder)
    unsigned samples;     // decodeFrame calls
    unsigned pictures;    // frames emitted with a picture
    unsigned drops;       // frames emitted dropped (a sample with no picture of its own)
    unsigned errors;      // frames emitted with an error
} bsv_decvt_counts;

// How the pictures reached the pool buffers (#441 V5), summed over pictures written.
typedef struct {
    unsigned gpu_copies;  // GPU copies from the decoder's picture into a pool buffer or a staging frame
    unsigned cpu_copies;  // pictures written into a pool buffer by the CPU (the sw back end, a V3 window download)
    unsigned transfers;   // pictures downloaded with av_hwframe_transfer_data (the V3 path, the fallback)
    unsigned imports;     // IOSurfaces imported as GPU memory by the direct copy (kept while the pool recycles them)
} bsv_decvt_copies;

typedef struct {
    int version;
    // Registers the decoder for avc1, avc3, hvc1, hev1, av01 and vp09 at VTRating 1000; returns the number registered.
    // backend BSV_DECVT_VULKAN decodes on the ICD at icd (Mesa ANV) through libavcodec's Vulkan hwaccel, as
    // bsv-dec --vk; BSV_DECVT_SW with libavcodec's software decoder, as bsv-dec --sw. log takes one line per call.
    int (*reg)(int backend, const char *icd, bsv_decvt_log_fn log);
    void (*counts)(bsv_decvt_counts *out);
    // Appended in V5 (a caller built against the V3 table never reads it, so the version stays 1).
    void (*copies)(bsv_decvt_copies *out);
} bsv_decvt_api;

const bsv_decvt_api *BSVDecVT_API(void);
