// In-process VideoToolbox H.264 (avc1) and HEVC (hvc1) encoder (#466, #772).
//
// Backends behind the same VTVideoEncoderClass vtable:
//   BSV_ENCVT_NONE  diagnostic skeleton (#771): validates configuration and refuses encode
//                   with kVTVideoEncoderNotAvailableNowErr without emitting samples.
//   BSV_ENCVT_SW    libavcodec software encoders (libx264 for avc1, libx265 for hvc1) for
//                   deterministic host/Rosetta round-trip verification without a DRM node.
//   BSV_ENCVT_VA    libavcodec VA-API hardware encoders (h264_vaapi and hevc_vaapi) over
//                   libva/iHD loaded on demand via bsv_va_dl.c, using internal VA pool
//                   surfaces so caller CVPixelBuffers/IOSurfaces are never retained past
//                   encodeFrame return.
//
// SPI layout follows mickys/nvenc 90d1d6a291fac6e7bccd5689b5a04971fe46d214 (vt/nvencvt.c).
// Deliberate differences from nvencvt.c:
//   1. No constructor auto-registration: registration occurs only on explicit reg() or
//      register_diagnostic() calls so loading the dylib never alters VideoToolbox listings.
//   2. Inline CMBaseObject derived storage instead of a secondary heap pointer.
//   3. Synchronous encode inside encodeFrame (async_depth=1 on VA, zerolatency on low-delay
//      SW), releasing s->lock before VTEncoderSessionEmitEncodedFrame so re-entrant property
//      queries inside the client's VTCompressionOutputCallback cannot deadlock.
//   4. Annex-B scanner handles both 3-byte (00 00 01) and 4-byte (00 00 00 01) start codes
//      (libx264 and libx265 emit 3-byte start codes on non-leading NAL units), strips
//      parameter sets and AUDs from avc1/hvc1 sample payloads per ISO/IEC 14496-15, and
//      updates CMVideoFormatDescription whenever SPS/PPS/VPS change.
#include "bsv_enc_vt.h"
#include "bsv_enc_vt_spi.h"
#include "bsv_va_dl.h"

#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/pixfmt.h>

#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

// kVTCompressionPropertyKey_MaximumRealTimeFrameRate in <VideoToolbox/VTCompressionProperties.h>
// carries API_AVAILABLE(macos(15.0)), whereas libbsvenc_vt.dylib targets macos14.4 under -Werror.
// Matching VideoToolbox's CFString value ("MaximumRealTimeFrameRate") directly avoids both
// availability warnings and weak-import NULL dereferences on macOS 14.4 (#773).
static const CFStringRef kBSVMaxRealTimeFrameRateKey = CFSTR("MaximumRealTimeFrameRate");

#ifdef __x86_64__
_Static_assert(sizeof(CMBaseClassVersion) == 4, "x86_64 CMBaseClassVersion size");
#else
_Static_assert(sizeof(CMBaseClassVersion) == sizeof(uintptr_t), "pointer-aligned CMBaseClassVersion size");
#endif
_Static_assert(offsetof(BSVEncoderClass, startSession) == sizeof(CMBaseClassVersion), "encoder SPI packing");
_Static_assert(offsetof(BSVEncoderClass, encodeFrame) == sizeof(CMBaseClassVersion) + sizeof(void *), "encoder SPI slots");
_Static_assert(sizeof(BSVEncoderClass) == sizeof(CMBaseClassVersion) + 12 * sizeof(void *), "encoder SPI size");

enum {
    PENDING_RING = 64,
    MAX_EMIT_BATCH = 16,
    MAX_GOP_CODEC = 32767,
};

typedef struct {
    bool in_use;
    uint64_t seq;
    BSVEncoderFrame frame;
    CMTime pts;
    CMTime duration;
} pending_frame;

typedef struct {
    BSVEncoderFrame frame;
    CMSampleBufferRef sample;
    OSStatus status;
    bool keyframe;
} emit_item;

typedef struct {
    pthread_mutex_t lock;
    FourCharCode codec;
    bool hevc;
    int backend;
    BSVEncoderSession session;
    CMVideoDimensions dimensions;
    bool invalid, started, realtime, low_latency_rc, reorder, allow_open_gop, cbr, prioritize_speed;
    bool fps_known, quality_set, gop_explicit, gop_unlimited, reconfig;
    double bitrate, fps, max_realtime_fps, gop, gop_duration, quality;
    int64_t max_rate, max_vbv;
    int h264_profile;           // 66 Baseline, 77 Main, 100 High
    int h264_cabac;             // -1 auto, 0 CAVLC, 1 CABAC
    int max_frame_delay;        // -1 unlimited, 0 synchronous zero-delay, >0 client window
    int max_qp;                 // 0 unset, 1..51 MaxAllowedFrameQP cap passed as AVCodecContext.qmax
    int colour_primaries;       // ITU-T H.273 / AVColorPrimaries (0 = unset)
    int colour_trc;             // AVColorTransferCharacteristic (0 = unset)
    int colour_matrix;          // AVColorSpace (0 = unset)
    bool full_range;
    CFArrayRef data_rate_limits;
    CFDictionaryRef pixel_transfer_props;

    AVBufferRef *va_device;
    AVBufferRef *va_frames;
    AVCodecContext *av;
    AVFrame *sw_frame;
    AVPacket *pkt;
    bool active_reorder;
    int active_fps;

    uint8_t *vps, *sps, *pps;
    size_t vps_len, sps_len, pps_len;
    CMVideoFormatDescriptionRef fmt;

    uint64_t next_seq;
    uint64_t submitted_in_epoch;
    uint64_t emitted_in_epoch;
    unsigned in_flight;
    pending_frame pending[PENDING_RING];
    CMTime dts_ring[PENDING_RING];
} enc_state;

static _Atomic uint64_t g_created, g_started, g_refused, g_invalidated, g_finalized;
static _Atomic uint64_t g_frames_in, g_samples_out, g_keyframes_out, g_encode_errors, g_reconfigs;

static pthread_mutex_t g_reg_lock = PTHREAD_MUTEX_INITIALIZER;
static bool g_diag_registered[2];
static bool g_main_registered[2];
static int g_backend = BSV_ENCVT_NONE;
static char g_va_lib[1024];
static char g_drm_device[1024];
static bsv_encvt_log_fn g_log;

static void default_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void default_log(const char *fmt, ...)
{
    (void)fmt;
}

#define ELOG(...) do { bsv_encvt_log_fn fn_ = g_log ? g_log : default_log; fn_(__VA_ARGS__); } while (0)

static enc_state *state(CMBaseObjectRef o)
{
    return CMBaseObjectGetDerivedStorage(o);
}

// ---- Colour & profile mapping ---------------------------------------------------------------------------------------

static int colour_primaries_code(CFTypeRef v)
{
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return 0;
    if (CFEqual(v, kCVImageBufferColorPrimaries_ITU_R_709_2)) return AVCOL_PRI_BT709;
    if (CFEqual(v, kCVImageBufferColorPrimaries_SMPTE_C)) return AVCOL_PRI_SMPTE170M;
    if (CFEqual(v, kCVImageBufferColorPrimaries_EBU_3213)) return AVCOL_PRI_BT470BG;
    if (CFEqual(v, kCVImageBufferColorPrimaries_ITU_R_2020)) return AVCOL_PRI_BT2020;
    if (CFEqual(v, kCVImageBufferColorPrimaries_P3_D65)) return AVCOL_PRI_SMPTE432;
    if (CFEqual(v, kCVImageBufferColorPrimaries_DCI_P3)) return AVCOL_PRI_SMPTE431;
    return 0;
}

static CFStringRef colour_primaries_str(int code)
{
    switch (code) {
    case AVCOL_PRI_BT709: return kCVImageBufferColorPrimaries_ITU_R_709_2;
    case AVCOL_PRI_SMPTE170M: return kCVImageBufferColorPrimaries_SMPTE_C;
    case AVCOL_PRI_BT470BG: return kCVImageBufferColorPrimaries_EBU_3213;
    case AVCOL_PRI_BT2020: return kCVImageBufferColorPrimaries_ITU_R_2020;
    case AVCOL_PRI_SMPTE432: return kCVImageBufferColorPrimaries_P3_D65;
    case AVCOL_PRI_SMPTE431: return kCVImageBufferColorPrimaries_DCI_P3;
    default: return NULL;
    }
}

static int colour_trc_code(CFTypeRef v)
{
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return 0;
    if (CFEqual(v, kCVImageBufferTransferFunction_ITU_R_709_2)) return AVCOL_TRC_BT709;
    if (CFEqual(v, kCVImageBufferTransferFunction_SMPTE_240M_1995)) return AVCOL_TRC_SMPTE240M;
    if (CFEqual(v, kCVImageBufferTransferFunction_Linear)) return AVCOL_TRC_LINEAR;
    if (CFEqual(v, kCVImageBufferTransferFunction_sRGB)) return AVCOL_TRC_IEC61966_2_1;
    if (CFEqual(v, kCVImageBufferTransferFunction_ITU_R_2020)) return AVCOL_TRC_BT2020_10;
    if (CFEqual(v, kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ)) return AVCOL_TRC_SMPTE2084;
    if (CFEqual(v, kCVImageBufferTransferFunction_ITU_R_2100_HLG)) return AVCOL_TRC_ARIB_STD_B67;
    return 0;
}

static CFStringRef colour_trc_str(int code)
{
    switch (code) {
    case AVCOL_TRC_BT709: return kCVImageBufferTransferFunction_ITU_R_709_2;
    case AVCOL_TRC_SMPTE240M: return kCVImageBufferTransferFunction_SMPTE_240M_1995;
    case AVCOL_TRC_LINEAR: return kCVImageBufferTransferFunction_Linear;
    case AVCOL_TRC_IEC61966_2_1: return kCVImageBufferTransferFunction_sRGB;
    case AVCOL_TRC_BT2020_10: return kCVImageBufferTransferFunction_ITU_R_2020;
    case AVCOL_TRC_SMPTE2084: return kCVImageBufferTransferFunction_SMPTE_ST_2084_PQ;
    case AVCOL_TRC_ARIB_STD_B67: return kCVImageBufferTransferFunction_ITU_R_2100_HLG;
    default: return NULL;
    }
}

static int colour_matrix_code(CFTypeRef v)
{
    if (!v || CFGetTypeID(v) != CFStringGetTypeID()) return 0;
    if (CFEqual(v, kCVImageBufferYCbCrMatrix_ITU_R_709_2)) return AVCOL_SPC_BT709;
    if (CFEqual(v, kCVImageBufferYCbCrMatrix_ITU_R_601_4)) return AVCOL_SPC_SMPTE170M;
    if (CFEqual(v, kCVImageBufferYCbCrMatrix_SMPTE_240M_1995)) return AVCOL_SPC_SMPTE240M;
    if (CFEqual(v, kCVImageBufferYCbCrMatrix_ITU_R_2020)) return AVCOL_SPC_BT2020_NCL;
    return 0;
}

static CFStringRef colour_matrix_str(int code)
{
    switch (code) {
    case AVCOL_SPC_BT709: return kCVImageBufferYCbCrMatrix_ITU_R_709_2;
    case AVCOL_SPC_SMPTE170M: return kCVImageBufferYCbCrMatrix_ITU_R_601_4;
    case AVCOL_SPC_SMPTE240M: return kCVImageBufferYCbCrMatrix_SMPTE_240M_1995;
    case AVCOL_SPC_BT2020_NCL: return kCVImageBufferYCbCrMatrix_ITU_R_2020;
    default: return NULL;
    }
}

static bool parse_profile_level(bool hevc, CFTypeRef value, int *h264_profile_out)
{
    if (!value || CFGetTypeID(value) != CFStringGetTypeID()) return false;
    char buf[96] = { 0 };
    if (!CFStringGetCString(value, buf, sizeof buf, kCFStringEncodingUTF8)) return false;
    if (hevc) {
        // 8-bit HEVC Main profile only (Main10 is declined so VideoToolbox does not hand
        // 10-bit content to an 8-bit encoder pipeline).
        return !strncmp(buf, "HEVC_Main_", 10) || !strcmp(buf, "HEVC_Main_AutoLevel");
    }
    if (!strncmp(buf, "H264_Baseline_", 14) || !strncmp(buf, "H264_ConstrainedBaseline_", 25)) {
        if (h264_profile_out) *h264_profile_out = 66;
        return true;
    }
    if (!strncmp(buf, "H264_Main_", 10)) {
        if (h264_profile_out) *h264_profile_out = 77;
        return true;
    }
    if (!strncmp(buf, "H264_High_", 10) || !strncmp(buf, "H264_ConstrainedHigh_", 21)) {
        if (h264_profile_out) *h264_profile_out = 100;
        return true;
    }
    return false;
}

static CFArrayRef supported_profiles(bool hevc)
{
    CFMutableArrayRef arr = CFArrayCreateMutable(NULL, 0, &kCFTypeArrayCallBacks);
    if (hevc) {
        CFArrayAppendValue(arr, kVTProfileLevel_HEVC_Main_AutoLevel);
        return arr;
    }
    static const char *const profs[] = { "Baseline", "Main", "High" };
    static const char *const levs[] = { "1_3", "3_0", "3_1", "3_2", "4_0", "4_1", "4_2", "5_0", "5_1", "5_2", "AutoLevel" };
    for (size_t i = 0; i < sizeof profs / sizeof profs[0]; ++i) {
        for (size_t j = 0; j < sizeof levs / sizeof levs[0]; ++j) {
            CFStringRef s = CFStringCreateWithFormat(NULL, NULL, CFSTR("H264_%s_%s"), profs[i], levs[j]);
            CFArrayAppendValue(arr, s);
            CFRelease(s);
        }
    }
    CFArrayAppendValue(arr, CFSTR("H264_ConstrainedBaseline_AutoLevel"));
    CFArrayAppendValue(arr, CFSTR("H264_ConstrainedHigh_AutoLevel"));
    return arr;
}

// ---- Annex-B parsing and AVCC/HVCC sample construction --------------------------------------------------------------

static size_t find_start_code(const uint8_t *p, size_t n, size_t from, size_t *sc_len)
{
    for (size_t i = from; i + 3 <= n; ++i) {
        if (p[i] != 0 || p[i + 1] != 0) continue;
        if (i + 4 <= n && p[i + 2] == 0 && p[i + 3] == 1) {
            *sc_len = 4;
            return i;
        }
        if (p[i + 2] == 1) {
            *sc_len = 3;
            return i;
        }
    }
    *sc_len = 0;
    return n;
}

static bool update_ps_buf(uint8_t **slot, size_t *slot_len, const uint8_t *data, size_t len, bool *changed)
{
    while (len > 1 && data[len - 1] == 0) --len;
    if (*slot && *slot_len == len && !memcmp(*slot, data, len)) return true;
    uint8_t *copy = malloc(len);
    if (!copy) return false;
    memcpy(copy, data, len);
    free(*slot);
    *slot = copy;
    *slot_len = len;
    *changed = true;
    return true;
}

static OSStatus rebuild_format_description(enc_state *s)
{
    CMVideoFormatDescriptionRef base_fmt = NULL;
    OSStatus st;
    if (s->hevc) {
        if (!s->vps || !s->sps || !s->pps) return kVTVideoEncoderMalfunctionErr;
        const uint8_t *ptrs[3] = { s->vps, s->sps, s->pps };
        const size_t sizes[3] = { s->vps_len, s->sps_len, s->pps_len };
        st = CMVideoFormatDescriptionCreateFromHEVCParameterSets(NULL, 3, ptrs, sizes, 4, NULL, &base_fmt);
    } else {
        if (!s->sps || !s->pps) return kVTVideoEncoderMalfunctionErr;
        const uint8_t *ptrs[2] = { s->sps, s->pps };
        const size_t sizes[2] = { s->sps_len, s->pps_len };
        st = CMVideoFormatDescriptionCreateFromH264ParameterSets(NULL, 2, ptrs, sizes, 4, &base_fmt);
    }
    if (st != noErr || !base_fmt) return st ? st : kVTVideoEncoderMalfunctionErr;

    CFDictionaryRef orig_ext = CMFormatDescriptionGetExtensions(base_fmt);
    CFMutableDictionaryRef ext = orig_ext
        ? CFDictionaryCreateMutableCopy(NULL, 0, orig_ext)
        : CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    if (ext) {
        CFStringRef pri = colour_primaries_str(s->colour_primaries);
        CFStringRef trc = colour_trc_str(s->colour_trc);
        CFStringRef mat = colour_matrix_str(s->colour_matrix);
        if (pri) CFDictionarySetValue(ext, kCMFormatDescriptionExtension_ColorPrimaries, pri);
        if (trc) CFDictionarySetValue(ext, kCMFormatDescriptionExtension_TransferFunction, trc);
        if (mat) CFDictionarySetValue(ext, kCMFormatDescriptionExtension_YCbCrMatrix, mat);
        CFDictionarySetValue(ext, kCMFormatDescriptionExtension_FullRangeVideo,
                             s->full_range ? kCFBooleanTrue : kCFBooleanFalse);
        CMVideoDimensions dims = CMVideoFormatDescriptionGetDimensions(base_fmt);
        CMVideoFormatDescriptionRef enriched = NULL;
        if (CMVideoFormatDescriptionCreate(NULL, s->codec, dims.width, dims.height, ext, &enriched) == noErr && enriched) {
            CFRelease(base_fmt);
            base_fmt = enriched;
        }
        CFRelease(ext);
    }

    if (s->fmt) CFRelease(s->fmt);
    s->fmt = base_fmt;
    return noErr;
}

// Converts one Annex-B AVPacket into a ready AVCC/HVCC CMSampleBufferRef (caller owns +1).
// Parameter sets (VPS/SPS/PPS) update s->fmt (avcC/hvcC) and are omitted from the sample
// payload as required by ISO/IEC 14496-15 for avc1 and hvc1.
static OSStatus packet_to_sample_buffer(enc_state *s, const AVPacket *pkt, CMTime pts, CMTime dts, CMTime duration,
                                        CMSampleBufferRef *out_sample, bool *out_idr)
{
    *out_sample = NULL;
    *out_idr = false;
    if (!pkt->data || pkt->size <= 0) return kVTVideoEncoderMalfunctionErr;

    const uint8_t *p = pkt->data;
    const size_t n = (size_t)pkt->size;
    uint8_t *avcc = malloc(n + 64);
    if (!avcc) return kVTVideoEncoderMalfunctionErr;

    size_t out_len = 0;
    bool ps_changed = false, saw_vcl = false, saw_idr = false, saw_ref = false;
    size_t sc_len = 0;
    size_t pos = find_start_code(p, n, 0, &sc_len);
    while (pos < n && sc_len > 0) {
        size_t nal_start = pos + sc_len;
        size_t next_sc_len = 0;
        size_t next_pos = find_start_code(p, n, nal_start, &next_sc_len);
        size_t nal_len = next_pos - nal_start;
        while (nal_len > 0 && p[nal_start + nal_len - 1] == 0) --nal_len;

        if (nal_len > 0) {
            const uint8_t *nal = p + nal_start;
            bool keep = true;
            if (!s->hevc) {
                unsigned type = nal[0] & 0x1fu;
                unsigned ref_idc = (nal[0] >> 5) & 0x3u;
                if (type == 7) {
                    if (!update_ps_buf(&s->sps, &s->sps_len, nal, nal_len, &ps_changed)) { free(avcc); return kVTVideoEncoderMalfunctionErr; }
                    keep = false;
                } else if (type == 8) {
                    if (!update_ps_buf(&s->pps, &s->pps_len, nal, nal_len, &ps_changed)) { free(avcc); return kVTVideoEncoderMalfunctionErr; }
                    keep = false;
                } else if (type == 9) {
                    keep = false;
                } else if (type == 5) {
                    saw_vcl = true; saw_idr = true; saw_ref = true;
                } else if (type >= 1 && type <= 4) {
                    saw_vcl = true;
                    if (ref_idc != 0) saw_ref = true;
                }
            } else if (nal_len >= 2) {
                unsigned type = (nal[0] >> 1) & 0x3fu;
                if (type == 32) {
                    if (!update_ps_buf(&s->vps, &s->vps_len, nal, nal_len, &ps_changed)) { free(avcc); return kVTVideoEncoderMalfunctionErr; }
                    keep = false;
                } else if (type == 33) {
                    if (!update_ps_buf(&s->sps, &s->sps_len, nal, nal_len, &ps_changed)) { free(avcc); return kVTVideoEncoderMalfunctionErr; }
                    keep = false;
                } else if (type == 34) {
                    if (!update_ps_buf(&s->pps, &s->pps_len, nal, nal_len, &ps_changed)) { free(avcc); return kVTVideoEncoderMalfunctionErr; }
                    keep = false;
                } else if (type == 35) {
                    keep = false;
                } else if (type < 32) {
                    saw_vcl = true;
                    if (type == 19 || type == 20 || type == 21) {
                        saw_idr = true; saw_ref = true;
                    } else if ((type & 1u) == 1u || type >= 16) {
                        saw_ref = true;
                    }
                }
            }

            if (keep) {
                if (out_len + 4 + nal_len > n + 64) {
                    uint8_t *grown = realloc(avcc, out_len + 4 + nal_len + 64);
                    if (!grown) { free(avcc); return kVTVideoEncoderMalfunctionErr; }
                    avcc = grown;
                }
                uint32_t be = (uint32_t)nal_len;
                avcc[out_len + 0] = (uint8_t)(be >> 24);
                avcc[out_len + 1] = (uint8_t)(be >> 16);
                avcc[out_len + 2] = (uint8_t)(be >> 8);
                avcc[out_len + 3] = (uint8_t)be;
                memcpy(avcc + out_len + 4, nal, nal_len);
                out_len += 4 + nal_len;
            }
        }
        pos = next_pos;
        sc_len = next_sc_len;
    }

    if (!saw_vcl || out_len == 0) {
        free(avcc);
        return kVTVideoEncoderMalfunctionErr;
    }
    if (!s->fmt || ps_changed) {
        OSStatus st = rebuild_format_description(s);
        if (st != noErr) {
            free(avcc);
            return st;
        }
    }

    CMBlockBufferRef block = NULL;
    OSStatus st = CMBlockBufferCreateWithMemoryBlock(NULL, avcc, out_len, kCFAllocatorMalloc, NULL, 0, out_len, 0, &block);
    if (st != noErr || !block) {
        free(avcc);
        return st ? st : kVTVideoEncoderMalfunctionErr;
    }

    CMSampleTimingInfo timing = {
        .duration = duration,
        .presentationTimeStamp = pts,
        .decodeTimeStamp = dts,
    };
    CMSampleBufferRef sb = NULL;
    st = CMSampleBufferCreateReady(NULL, block, s->fmt, 1, 1, &timing, 1, &out_len, &sb);
    CFRelease(block);
    if (st != noErr || !sb) return st ? st : kVTVideoEncoderMalfunctionErr;

    bool is_idr = saw_idr || (pkt->flags & AV_PKT_FLAG_KEY) != 0;
    CFArrayRef att = CMSampleBufferGetSampleAttachmentsArray(sb, true);
    if (att && CFArrayGetCount(att) > 0) {
        CFMutableDictionaryRef dict = (CFMutableDictionaryRef)CFArrayGetValueAtIndex(att, 0);
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_NotSync, is_idr ? kCFBooleanFalse : kCFBooleanTrue);
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_DependsOnOthers, is_idr ? kCFBooleanFalse : kCFBooleanTrue);
        CFDictionarySetValue(dict, kCMSampleAttachmentKey_IsDependedOnByOthers,
                             (is_idr || saw_ref) ? kCFBooleanTrue : kCFBooleanFalse);
    }

    *out_sample = sb;
    *out_idr = is_idr;
    return noErr;
}

// ---- Backend lifecycle & pixel loading ------------------------------------------------------------------------------

static int effective_fps(const enc_state *s)
{
    double ref = (!s->fps_known && s->max_realtime_fps > 0) ? s->max_realtime_fps : (s->fps > 0 ? s->fps : 60.0);
    int f = (int)llround(ref);
    return f < 1 ? 1 : (f > 240 ? 240 : f);
}

static int effective_gop(const enc_state *s, int fps)
{
    if (s->gop_unlimited) return MAX_GOP_CODEC;
    double raw = s->gop;
    if (!s->gop_explicit && s->gop_duration > 0)
        raw = round(s->gop_duration * (s->fps > 0 ? s->fps : (double)fps));
    if (raw <= 0) raw = 60;
    if (raw > (double)MAX_GOP_CODEC) return MAX_GOP_CODEC;
    int g = (int)llround(raw);
    return g < 1 ? 1 : g;
}

static void close_codec_only(enc_state *s)
{
    if (s->av) avcodec_free_context(&s->av);
    if (s->sw_frame) av_frame_free(&s->sw_frame);
}

static void close_backend(enc_state *s)
{
    close_codec_only(s);
    if (s->pkt) av_packet_free(&s->pkt);
    if (s->va_frames) av_buffer_unref(&s->va_frames);
    if (s->va_device) av_buffer_unref(&s->va_device);
    free(s->vps); s->vps = NULL; s->vps_len = 0;
    free(s->sps); s->sps = NULL; s->sps_len = 0;
    free(s->pps); s->pps = NULL; s->pps_len = 0;
    if (s->fmt) { CFRelease(s->fmt); s->fmt = NULL; }
    if (s->data_rate_limits) { CFRelease(s->data_rate_limits); s->data_rate_limits = NULL; }
    if (s->pixel_transfer_props) { CFRelease(s->pixel_transfer_props); s->pixel_transfer_props = NULL; }
    s->in_flight = 0;
    memset(s->pending, 0, sizeof s->pending);
}

static OSStatus ensure_va_context(enc_state *s)
{
    if (s->va_device && s->va_frames) return noErr;
    if (bsv_va_load(g_va_lib[0] ? g_va_lib : getenv("BSVENC_VT_VA_LIB"), g_log) != 0)
        return kVTVideoEncoderNotAvailableNowErr;

    const char *dev_path = g_drm_device[0] ? g_drm_device : getenv("BSVENC_VT_DRM_DEVICE");
    AVDictionary *opts = NULL;
    av_dict_set(&opts, "connection_type", "drm", 0);
    int err = av_hwdevice_ctx_create(&s->va_device, AV_HWDEVICE_TYPE_VAAPI,
                                     (dev_path && *dev_path) ? dev_path : NULL, opts, 0);
    av_dict_free(&opts);
    if (err < 0 || !s->va_device) {
        ELOG("bsvenc_vt: av_hwdevice_ctx_create(VAAPI, %s) failed: %d", dev_path ? dev_path : "auto", err);
        return kVTVideoEncoderNotAvailableNowErr;
    }

    s->va_frames = av_hwframe_ctx_alloc(s->va_device);
    if (!s->va_frames) {
        av_buffer_unref(&s->va_device);
        return kVTVideoEncoderMalfunctionErr;
    }
    AVHWFramesContext *fc = (AVHWFramesContext *)s->va_frames->data;
    fc->format = AV_PIX_FMT_VAAPI;
    fc->sw_format = AV_PIX_FMT_NV12;
    fc->width = (s->dimensions.width + 15) & ~15;
    fc->height = (s->dimensions.height + 15) & ~15;
    fc->initial_pool_size = 0;
    err = av_hwframe_ctx_init(s->va_frames);
    if (err < 0) {
        ELOG("bsvenc_vt: av_hwframe_ctx_init(%dx%d) failed: %d", fc->width, fc->height, err);
        av_buffer_unref(&s->va_frames);
        av_buffer_unref(&s->va_device);
        return kVTVideoEncoderMalfunctionErr;
    }
    return noErr;
}

static void configure_rate_control(const enc_state *s, AVCodecContext *c, int fps)
{
    int64_t target = (int64_t)llround(s->bitrate);
    if (target <= 0) target = 4000000;
    bool low_delay = s->realtime || s->low_latency_rc;
    int64_t max_rate = (!s->cbr && s->max_rate > target) ? s->max_rate : target;
    int64_t vbv = (!s->cbr && s->max_vbv > 0) ? s->max_vbv
                : (low_delay ? (target * 2 / fps > target / 10 ? target * 2 / fps : target / 10) : target);
    if (vbv < 16384) vbv = 16384;
    if (vbv > INT_MAX) vbv = INT_MAX;
    c->bit_rate = target;
    c->rc_max_rate = max_rate;
    c->rc_buffer_size = (int)vbv;
}

static OSStatus open_codec_context(enc_state *s)
{
    close_codec_only(s);
    if (!s->pkt) {
        s->pkt = av_packet_alloc();
        if (!s->pkt) return kVTVideoEncoderMalfunctionErr;
    }

    const char *codec_name = NULL;
    if (s->backend == BSV_ENCVT_SW) codec_name = s->hevc ? "libx265" : "libx264";
    else if (s->backend == BSV_ENCVT_VA) codec_name = s->hevc ? "hevc_vaapi" : "h264_vaapi";
    else return kVTVideoEncoderNotAvailableNowErr;

    if (s->backend == BSV_ENCVT_VA) {
        OSStatus va_st = ensure_va_context(s);
        if (va_st != noErr) return va_st;
    }

    const AVCodec *codec = avcodec_find_encoder_by_name(codec_name);
    if (!codec) {
        ELOG("bsvenc_vt: libavcodec encoder %s not compiled in", codec_name);
        return kVTVideoEncoderNotAvailableNowErr;
    }

    AVCodecContext *c = avcodec_alloc_context3(codec);
    if (!c) return kVTVideoEncoderMalfunctionErr;

    int fps = effective_fps(s);
    int gop = effective_gop(s, fps);
    bool low_delay = s->realtime || s->low_latency_rc || s->max_frame_delay == 0;
    bool use_bframes = (s->backend == BSV_ENCVT_SW && s->reorder && !low_delay &&
                        (s->hevc || s->h264_profile != 66) && gop > 2);

    c->width = s->dimensions.width;
    c->height = s->dimensions.height;
    c->time_base = (AVRational){ 1, fps };
    c->framerate = (AVRational){ fps, 1 };
    c->gop_size = gop;
    c->max_b_frames = use_bframes ? 2 : 0;
    c->slices = 1;
    c->thread_count = 1;
    c->flags |= AV_CODEC_FLAG_CLOSED_GOP;
    // FFmpeg n9.0.2 vaapi_encode.c:1528, libx264.c:1161, and libx265.c:453 all map
    // AVCodecContext.qmax > 0 directly to VAEncMiscParameterRateControl.max_qp,
    // x264 rc.i_qp_max, and x265 qpmax while keeping qmin=-1 in FFCodecDefault.
    if (s->max_qp > 0) c->qmax = s->max_qp;
    c->color_range = s->full_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;
    c->color_primaries = s->colour_primaries ? (enum AVColorPrimaries)s->colour_primaries : AVCOL_PRI_BT709;
    c->color_trc = s->colour_trc ? (enum AVColorTransferCharacteristic)s->colour_trc : AVCOL_TRC_BT709;
    c->colorspace = s->colour_matrix ? (enum AVColorSpace)s->colour_matrix : AVCOL_SPC_BT709;

    if (!s->hevc) {
        c->profile = s->h264_profile == 66 ? AV_PROFILE_H264_CONSTRAINED_BASELINE
                   : s->h264_profile == 77 ? AV_PROFILE_H264_MAIN
                   : AV_PROFILE_H264_HIGH;
    } else {
        c->profile = AV_PROFILE_HEVC_MAIN;
    }

    configure_rate_control(s, c, fps);

    if (s->backend == BSV_ENCVT_SW) {
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        // Both libx264 and libx265 emit non-IDR I slices for AV_PICTURE_TYPE_I unless
        // forced-idr=1 is set (FFmpeg n9.0.2 libavcodec/libx264.c:517, libx265.c:757).
        av_opt_set_int(c->priv_data, "forced-idr", 1, 0);
        av_opt_set(c->priv_data, "preset", (low_delay || s->prioritize_speed) ? "ultrafast" : "veryfast", 0);
        if (!use_bframes) av_opt_set(c->priv_data, "tune", "zerolatency", 0);
        if (!s->hevc) {
            av_opt_set_int(c->priv_data, "sc_threshold", 0, 0);
            if (s->h264_cabac >= 0 && s->h264_profile != 66)
                av_opt_set_int(c->priv_data, "coder", s->h264_cabac, 0);
        } else {
            char x265_params[256];
            snprintf(x265_params, sizeof x265_params,
                     "open-gop=0:repeat-headers=1:scenecut=0:keyint=%d:min-keyint=%d:bframes=%d:b-adapt=0:log-level=none",
                     gop, gop, use_bframes ? 2 : 0);
            av_opt_set(c->priv_data, "x265-params", x265_params, 0);
        }
    } else {
        c->pix_fmt = AV_PIX_FMT_VAAPI;
        c->hw_frames_ctx = av_buffer_ref(s->va_frames);
        if (!c->hw_frames_ctx) {
            avcodec_free_context(&c);
            return kVTVideoEncoderMalfunctionErr;
        }
        if (s->quality_set && s->bitrate <= 0) {
            int qp = 40 - (int)llround(s->quality * 22.0);
            if (qp < 10) qp = 10;
            if (qp > 51) qp = 51;
            av_opt_set(c->priv_data, "rc_mode", "CQP", 0);
            av_opt_set_int(c->priv_data, "qp", qp, 0);
        } else {
            av_opt_set(c->priv_data, "rc_mode", (!s->cbr && s->max_rate > c->bit_rate) ? "VBR" : "CBR", 0);
        }
        av_opt_set_int(c->priv_data, "low_power", 0, 0);
        av_opt_set_int(c->priv_data, "async_depth", 1, 0);
        av_opt_set_int(c->priv_data, "idr_interval", 0, 0);
        av_opt_set_int(c->priv_data, "sei", 0, 0);
        c->compression_level = s->prioritize_speed ? 7 : 4;
    }

    int err = avcodec_open2(c, codec, NULL);
    if (err < 0) {
        char msg[AV_ERROR_MAX_STRING_SIZE];
        av_strerror(err, msg, sizeof msg);
        ELOG("bsvenc_vt: avcodec_open2(%s, %dx%d) failed: %s", codec_name, c->width, c->height, msg);
        avcodec_free_context(&c);
        return kVTVideoEncoderMalfunctionErr;
    }

    s->sw_frame = av_frame_alloc();
    if (!s->sw_frame) {
        avcodec_free_context(&c);
        return kVTVideoEncoderMalfunctionErr;
    }
    s->sw_frame->format = (s->backend == BSV_ENCVT_SW) ? AV_PIX_FMT_YUV420P : AV_PIX_FMT_NV12;
    s->sw_frame->width = s->dimensions.width;
    s->sw_frame->height = s->dimensions.height;
    if (av_frame_get_buffer(s->sw_frame, 64) < 0) {
        av_frame_free(&s->sw_frame);
        avcodec_free_context(&c);
        return kVTVideoEncoderMalfunctionErr;
    }

    s->av = c;
    s->active_reorder = use_bframes;
    s->active_fps = fps;
    s->submitted_in_epoch = 0;
    s->emitted_in_epoch = 0;
    s->reconfig = false;
    ELOG("bsvenc_vt: encoder opens %s %dx%d in %s pid %d (%s, %lld bps, %d fps, gop %d, qmax %d)",
         s->hevc ? "hvc1" : "avc1", c->width, c->height, getprogname(), getpid(),
         codec_name, (long long)c->bit_rate, fps, gop, c->qmax);
    return noErr;
}

static uint8_t clamp_u8(int v)
{
    return v < 0 ? 0 : (v > 255 ? 255 : (uint8_t)v);
}

// Copies or converts a locked CVPixelBuffer (420v, 420f, or 32BGRA) into s->sw_frame
// (YUV420P for software x264/x265; NV12 for VA-API pool upload).
static OSStatus fill_sw_frame(enc_state *s, CVPixelBufferRef image)
{
    if (av_frame_make_writable(s->sw_frame) < 0) return kVTVideoEncoderMalfunctionErr;
    const int w = s->dimensions.width, h = s->dimensions.height;
    OSType pf = CVPixelBufferGetPixelFormatType(image);
    const bool want_nv12 = (s->sw_frame->format == AV_PIX_FMT_NV12);

    if (pf == kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange ||
        pf == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange) {
        const uint8_t *src_y = CVPixelBufferGetBaseAddressOfPlane(image, 0);
        const uint8_t *src_uv = CVPixelBufferGetBaseAddressOfPlane(image, 1);
        const size_t stride_y = CVPixelBufferGetBytesPerRowOfPlane(image, 0);
        const size_t stride_uv = CVPixelBufferGetBytesPerRowOfPlane(image, 1);
        if (!src_y || !src_uv) return kVTParameterErr;

        for (int r = 0; r < h; ++r)
            memcpy(s->sw_frame->data[0] + (size_t)r * (size_t)s->sw_frame->linesize[0],
                   src_y + (size_t)r * stride_y, (size_t)w);

        const int cw = (w + 1) / 2, ch = (h + 1) / 2;
        if (want_nv12) {
            for (int r = 0; r < ch; ++r)
                memcpy(s->sw_frame->data[1] + (size_t)r * (size_t)s->sw_frame->linesize[1],
                       src_uv + (size_t)r * stride_uv, (size_t)(cw * 2));
        } else {
            for (int r = 0; r < ch; ++r) {
                const uint8_t *uv = src_uv + (size_t)r * stride_uv;
                uint8_t *dst_u = s->sw_frame->data[1] + (size_t)r * (size_t)s->sw_frame->linesize[1];
                uint8_t *dst_v = s->sw_frame->data[2] + (size_t)r * (size_t)s->sw_frame->linesize[2];
                for (int c = 0; c < cw; ++c) {
                    dst_u[c] = uv[2 * c + 0];
                    dst_v[c] = uv[2 * c + 1];
                }
            }
        }
        return noErr;
    }

    if (pf == kCVPixelFormatType_32BGRA) {
        const uint8_t *bgra = CVPixelBufferGetBaseAddress(image);
        const size_t stride = CVPixelBufferGetBytesPerRow(image);
        if (!bgra) return kVTParameterErr;
        // BT.709 video-range conversion (matching Hecate's SDR capture colour space).
        for (int r = 0; r < h; ++r) {
            const uint8_t *row = bgra + (size_t)r * stride;
            uint8_t *dst_y = s->sw_frame->data[0] + (size_t)r * (size_t)s->sw_frame->linesize[0];
            for (int c = 0; c < w; ++c) {
                int b = row[4 * c + 0], g = row[4 * c + 1], rv = row[4 * c + 2];
                dst_y[c] = clamp_u8(((47 * rv + 157 * g + 16 * b + 128) >> 8) + 16);
            }
        }
        const int cw = (w + 1) / 2, ch = (h + 1) / 2;
        for (int r = 0; r < ch; ++r) {
            const uint8_t *row0 = bgra + (size_t)(2 * r) * stride;
            const uint8_t *row1 = bgra + (size_t)(2 * r + 1 < h ? 2 * r + 1 : 2 * r) * stride;
            uint8_t *dst_uv = s->sw_frame->data[1] + (size_t)r * (size_t)s->sw_frame->linesize[1];
            uint8_t *dst_v = want_nv12 ? NULL : (s->sw_frame->data[2] + (size_t)r * (size_t)s->sw_frame->linesize[2]);
            for (int c = 0; c < cw; ++c) {
                int c0 = 2 * c, c1 = (2 * c + 1 < w) ? 2 * c + 1 : 2 * c;
                int b = (row0[4 * c0 + 0] + row0[4 * c1 + 0] + row1[4 * c0 + 0] + row1[4 * c1 + 0] + 2) >> 2;
                int g = (row0[4 * c0 + 1] + row0[4 * c1 + 1] + row1[4 * c0 + 1] + row1[4 * c1 + 1] + 2) >> 2;
                int rv = (row0[4 * c0 + 2] + row0[4 * c1 + 2] + row1[4 * c0 + 2] + row1[4 * c1 + 2] + 2) >> 2;
                uint8_t cb = clamp_u8(((-26 * rv - 87 * g + 112 * b + 128) >> 8) + 128);
                uint8_t cr = clamp_u8(((112 * rv - 102 * g - 10 * b + 128) >> 8) + 128);
                if (want_nv12) {
                    dst_uv[2 * c + 0] = cb;
                    dst_uv[2 * c + 1] = cr;
                } else {
                    dst_uv[c] = cb;
                    dst_v[c] = cr;
                }
            }
        }
        return noErr;
    }

    return kVTPixelTransferNotSupportedErr;
}

static OSStatus drain_packets(enc_state *s, emit_item *batch, size_t cap, size_t *count)
{
    while (*count < cap) {
        int r = avcodec_receive_packet(s->av, s->pkt);
        if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) return noErr;
        if (r < 0) return kVTVideoEncoderMalfunctionErr;

        uint64_t seq = (uint64_t)s->pkt->pts;
        pending_frame *slot = &s->pending[seq % PENDING_RING];
        if (!slot->in_use || slot->seq != seq) {
            av_packet_unref(s->pkt);
            return kVTVideoEncoderMalfunctionErr;
        }
        BSVEncoderFrame vt_frame = slot->frame;
        CMTime pts = slot->pts;
        CMTime dur = slot->duration;
        slot->in_use = false;
        if (s->in_flight > 0) --s->in_flight;

        CMTime dts = pts;
        if (s->active_reorder) {
            uint64_t delay = (s->av && s->av->max_b_frames > 0) ? (uint64_t)s->av->max_b_frames : 1;
            uint64_t k = s->emitted_in_epoch;
            if (k < delay) {
                CMTime step = CMTIME_IS_NUMERIC(dur) && CMTimeGetSeconds(dur) > 0
                            ? dur : CMTimeMake(1, s->active_fps > 0 ? s->active_fps : 60);
                CMTime offset = CMTimeMultiply(step, (int32_t)(delay - k));
                dts = CMTimeSubtract(s->dts_ring[0], offset);
            } else {
                dts = s->dts_ring[(k - delay) % PENDING_RING];
            }
        }
        ++s->emitted_in_epoch;

        CMSampleBufferRef sb = NULL;
        bool is_idr = false;
        OSStatus st = packet_to_sample_buffer(s, s->pkt, pts, dts, dur, &sb, &is_idr);
        av_packet_unref(s->pkt);
        batch[*count] = (emit_item){
            .frame = vt_frame,
            .sample = (st == noErr) ? sb : NULL,
            .status = st,
            .keyframe = (st == noErr) && is_idr,
        };
        ++(*count);
        if (st != noErr) return st;
    }
    return noErr;
}

static OSStatus flush_encoder_locked(enc_state *s, emit_item *batch, size_t cap, size_t *count)
{
    if (!s->av) return noErr;
    OSStatus st = noErr;
    if (s->in_flight > 0) {
        int r = avcodec_send_frame(s->av, NULL);
        if (r < 0 && r != AVERROR_EOF) st = kVTVideoEncoderMalfunctionErr;
        else st = drain_packets(s, batch, cap, count);
    }
    close_codec_only(s);
    return st;
}

// Emits collected samples outside s->lock so client callbacks can query/set session properties.
static void emit_batch_unlocked(BSVEncoderSession session, emit_item *batch, size_t count)
{
    for (size_t i = 0; i < count; ++i) {
        if (batch[i].status == noErr && batch[i].sample) {
            atomic_fetch_add(&g_samples_out, 1);
            if (batch[i].keyframe) atomic_fetch_add(&g_keyframes_out, 1);
            VTEncoderSessionEmitEncodedFrame(session, batch[i].frame, noErr, 0, batch[i].sample);
            CFRelease(batch[i].sample);
        } else {
            atomic_fetch_add(&g_encode_errors, 1);
            VTEncoderSessionEmitEncodedFrame(session, batch[i].frame,
                                             batch[i].status ? batch[i].status : kVTVideoEncoderMalfunctionErr,
                                             0, NULL);
        }
    }
}

// ---- CMBaseObject & VTVideoEncoderClass callbacks -------------------------------------------------------------------

static OSStatus invalidate(CMBaseObjectRef o)
{
    enc_state *s = state(o);
    emit_item batch[MAX_EMIT_BATCH];
    size_t count = 0;
    BSVEncoderSession session = NULL;

    pthread_mutex_lock(&s->lock);
    if (!s->invalid) {
        session = s->session;
        if (s->av && s->in_flight > 0)
            (void)flush_encoder_locked(s, batch, MAX_EMIT_BATCH, &count);
        if (s->started)
            ELOG("bsvenc_vt: encoder %s ends in %s pid %d: %llu frames in, %llu emitted",
                 s->hevc ? "hvc1" : "avc1", getprogname(), getpid(),
                 (unsigned long long)s->next_seq, (unsigned long long)(s->emitted_in_epoch + count));
        close_backend(s);
        s->invalid = true;
        atomic_fetch_add(&g_invalidated, 1);
    }
    pthread_mutex_unlock(&s->lock);

    if (session && count > 0)
        emit_batch_unlocked(session, batch, count);
    return noErr;
}

static void finalize(CMBaseObjectRef o)
{
    invalidate(o);
    pthread_mutex_destroy(&state(o)->lock);
    atomic_fetch_add(&g_finalized, 1);
}

static CFStringRef description(CMBaseObjectRef o)
{
    enc_state *s = state(o);
    if (s->backend == BSV_ENCVT_VA) return CFRetain(CFSTR("BigSurf VA-API VideoToolbox Encoder"));
    if (s->backend == BSV_ENCVT_SW) return CFRetain(CFSTR("BigSurf Software VideoToolbox Encoder"));
    return CFRetain(CFSTR("BigSurf diagnostic encoder (NO BACKEND)"));
}

static OSStatus copy_property(CMBaseObjectRef o, CFStringRef key, CFAllocatorRef al, void *out)
{
    if (!out || !key) return kVTParameterErr;
    *(CFTypeRef *)out = NULL;
    enc_state *s = state(o);
    pthread_mutex_lock(&s->lock);
    OSStatus status = noErr;

    if (s->invalid) {
        status = kVTInvalidSessionErr;
    } else if (CFEqual(key, CFSTR(BSV_ENCVT_BACKEND_KEY))) {
        *(CFTypeRef *)out = CFRetain(s->backend != BSV_ENCVT_NONE ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder)) {
        *(CFTypeRef *)out = CFRetain(s->backend == BSV_ENCVT_VA ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) {
        *(CFTypeRef *)out = CFRetain(s->low_latency_rc ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        *(CFTypeRef *)out = CFRetain(s->realtime ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        bool reord = (s->backend == BSV_ENCVT_SW) &&
                     (s->av ? s->active_reorder
                            : (s->reorder && !s->realtime && !s->low_latency_rc && s->max_frame_delay != 0));
        *(CFTypeRef *)out = CFRetain(reord ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowOpenGOP)) {
        // Every backend sets AV_CODEC_FLAG_CLOSED_GOP (and open-gop=0 on x265), so sync samples
        // are always IDR boundaries regardless of whether the client permitted open GOPs.
        *(CFTypeRef *)out = CFRetain(kCFBooleanFalse);
    } else if (CFEqual(key, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) {
        *(CFTypeRef *)out = CFRetain(s->prioritize_speed ? kCFBooleanTrue : kCFBooleanFalse);
    } else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        CFStringRef p = s->hevc ? kVTProfileLevel_HEVC_Main_AutoLevel
                      : s->h264_profile == 66 ? kVTProfileLevel_H264_Baseline_AutoLevel
                      : s->h264_profile == 77 ? kVTProfileLevel_H264_Main_AutoLevel
                      : kVTProfileLevel_H264_High_AutoLevel;
        *(CFTypeRef *)out = CFRetain(p);
    } else if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode) && !s->hevc) {
        bool cabac = s->h264_profile != 66 && s->h264_cabac != 0;
        *(CFTypeRef *)out = CFRetain(cabac ? kVTH264EntropyMode_CABAC : kVTH264EntropyMode_CAVLC);
    } else if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        CFStringRef v = colour_primaries_str(s->colour_primaries);
        if (v) *(CFTypeRef *)out = CFRetain(v);
        else status = kVTPropertyNotSupportedErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        CFStringRef v = colour_trc_str(s->colour_trc);
        if (v) *(CFTypeRef *)out = CFRetain(v);
        else status = kVTPropertyNotSupportedErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        CFStringRef v = colour_matrix_str(s->colour_matrix);
        if (v) *(CFTypeRef *)out = CFRetain(v);
        else status = kVTPropertyNotSupportedErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_NumberOfPendingFrames)) {
        int pending = (int)s->in_flight;
        *(CFTypeRef *)out = CFNumberCreate(al, kCFNumberIntType, &pending);
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount)) {
        int d = s->max_frame_delay;
        *(CFTypeRef *)out = CFNumberCreate(al, kCFNumberIntType, &d);
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxAllowedFrameQP)) {
        int qp = s->max_qp > 0 ? s->max_qp : -1;
        *(CFTypeRef *)out = CFNumberCreate(al, kCFNumberIntType, &qp);
    } else if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        if (s->data_rate_limits) *(CFTypeRef *)out = CFRetain(s->data_rate_limits);
    } else if (CFEqual(key, kVTCompressionPropertyKey_PixelTransferProperties)) {
        if (s->pixel_transfer_props) *(CFTypeRef *)out = CFRetain(s->pixel_transfer_props);
    } else {
        double v = 0;
        if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) v = s->bitrate;
        else if (CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate)) v = s->cbr ? s->bitrate : 0;
        else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) v = s->fps;
        else if (CFEqual(key, kBSVMaxRealTimeFrameRateKey)) v = s->max_realtime_fps;
        else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval))
            v = s->gop_unlimited ? 0 : (s->gop_explicit ? s->gop : (double)effective_gop(s, effective_fps(s)));
        else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) v = s->gop_duration;
        else if (CFEqual(key, kVTCompressionPropertyKey_Quality)) v = s->quality;
        else status = kVTPropertyNotSupportedErr;
        if (!status) *(CFTypeRef *)out = CFNumberCreate(al, kCFNumberDoubleType, &v);
    }

    pthread_mutex_unlock(&s->lock);
    return status;
}

static void note_rate_change_locked(enc_state *s)
{
    if (!s->av) return;
    s->reconfig = true;
    atomic_fetch_add(&g_reconfigs, 1);
}

static OSStatus set_property(CMBaseObjectRef o, CFStringRef key, CFTypeRef value)
{
    if (!key || !value) return kVTParameterErr;
    enc_state *s = state(o);
    pthread_mutex_lock(&s->lock);
    OSStatus status = noErr;

    if (s->invalid) {
        status = kVTInvalidSessionErr;
    } else if (CFEqual(key, kVTVideoEncoderSpecification_EnableLowLatencyRateControl)) {
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) {
            status = kVTPropertyNotSupportedErr;
        } else {
            bool ll = CFBooleanGetValue(value);
            if (ll) s->reorder = false;
            if (ll != s->low_latency_rc) {
                s->low_latency_rc = ll;
                if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
            }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_RealTime)) {
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) status = kVTPropertyNotSupportedErr;
        else {
            bool rt = CFBooleanGetValue(value);
            if (rt != s->realtime) {
                s->realtime = rt;
                if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
            }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowFrameReordering)) {
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) {
            status = kVTPropertyNotSupportedErr;
        } else {
            bool want = CFBooleanGetValue(value);
            if (want && (s->backend != BSV_ENCVT_SW || s->low_latency_rc)) {
                status = kVTPropertyNotSupportedErr;
            } else if (want != s->reorder) {
                s->reorder = want;
                if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
            }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_AllowOpenGOP)) {
        // Per <VideoToolbox/VTCompressionProperties.h>, AllowOpenGOP=true permits open GOPs
        // without requiring them while false requires closed GOPs; our closed-GOP bitstream
        // satisfies both (parsecd sets AllowOpenGOP during low-latency session init, #773).
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) status = kVTPropertyNotSupportedErr;
        else s->allow_open_gop = CFBooleanGetValue(value);
    } else if (CFEqual(key, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality)) {
        if (CFGetTypeID(value) != CFBooleanGetTypeID()) status = kVTPropertyNotSupportedErr;
        else s->prioritize_speed = CFBooleanGetValue(value);
    } else if (CFEqual(key, kVTCompressionPropertyKey_ProfileLevel)) {
        int prof = s->h264_profile;
        if (!parse_profile_level(s->hevc, value, &prof)) status = kVTPropertyNotSupportedErr;
        else if (prof != s->h264_profile) {
            s->h264_profile = prof;
            if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_H264EntropyMode) && !s->hevc) {
        if (CFGetTypeID(value) != CFStringGetTypeID()) status = kVTParameterErr;
        else if (CFEqual(value, kVTH264EntropyMode_CABAC)) s->h264_cabac = 1;
        else if (CFEqual(value, kVTH264EntropyMode_CAVLC)) s->h264_cabac = 0;
        else status = kVTPropertyNotSupportedErr;
    } else if (CFEqual(key, kVTCompressionPropertyKey_ColorPrimaries)) {
        int code = colour_primaries_code(value);
        if (!code) status = kVTPropertyNotSupportedErr;
        else s->colour_primaries = code;
    } else if (CFEqual(key, kVTCompressionPropertyKey_TransferFunction)) {
        int code = colour_trc_code(value);
        if (!code) status = kVTPropertyNotSupportedErr;
        else s->colour_trc = code;
    } else if (CFEqual(key, kVTCompressionPropertyKey_YCbCrMatrix)) {
        int code = colour_matrix_code(value);
        if (!code) status = kVTPropertyNotSupportedErr;
        else s->colour_matrix = code;
    } else if (CFEqual(key, kVTCompressionPropertyKey_DataRateLimits)) {
        CFIndex count = (CFGetTypeID(value) == CFArrayGetTypeID()) ? CFArrayGetCount(value) : 0;
        if (count < 2 || (count & 1) != 0) {
            status = kVTParameterErr;
        } else {
            double peak_bps = 0, min_vbv = 0;
            for (CFIndex p = 0; p < count; p += 2) {
                double bytes = 0, sec = 0;
                CFTypeRef b0 = CFArrayGetValueAtIndex(value, p), s0 = CFArrayGetValueAtIndex(value, p + 1);
                if (CFGetTypeID(b0) != CFNumberGetTypeID() || CFGetTypeID(s0) != CFNumberGetTypeID() ||
                    !CFNumberGetValue(b0, kCFNumberDoubleType, &bytes) ||
                    !CFNumberGetValue(s0, kCFNumberDoubleType, &sec) ||
                    !isfinite(bytes) || !isfinite(sec) || bytes <= 0 || sec <= 0) {
                    status = kVTParameterErr;
                    break;
                }
                double bps = bytes * 8.0 / sec;
                double vbv = bytes * 8.0;
                if (p == 0 || bps > peak_bps) peak_bps = bps;
                if (p == 0 || vbv < min_vbv) min_vbv = vbv;
            }
            if (!status) {
                CFArrayRef copy = CFArrayCreateCopy(NULL, value);
                if (!copy) {
                    status = kVTVideoEncoderMalfunctionErr;
                } else {
                    if (s->data_rate_limits) CFRelease(s->data_rate_limits);
                    s->data_rate_limits = copy;
                    s->max_rate = (int64_t)(peak_bps > 2e9 ? 2e9 : peak_bps);
                    s->max_vbv = (int64_t)(min_vbv > 2e9 ? 2e9 : min_vbv);
                    note_rate_change_locked(s);
                }
            }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_PixelTransferProperties)) {
        if (CFGetTypeID(value) != CFDictionaryGetTypeID()) {
            status = kVTParameterErr;
        } else {
            CFDictionaryRef copy = CFDictionaryCreateCopy(NULL, value);
            if (!copy) status = kVTVideoEncoderMalfunctionErr;
            else {
                if (s->pixel_transfer_props) CFRelease(s->pixel_transfer_props);
                s->pixel_transfer_props = copy;
            }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxFrameDelayCount)) {
        // M=0 requires emitting frame N before EncodeFrame(N) returns (our synchronous
        // zero-reorder mode); -1 is kVTUnlimitedFrameDelayCount (#773).
        double n = 0;
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &n) ||
            !isfinite(n) || trunc(n) != n || (n < 0 && n != -1)) {
            status = kVTParameterErr;
        } else {
            int d = (int)n;
            if (d != s->max_frame_delay) {
                s->max_frame_delay = d;
                if (d == 0 && s->av && s->active_reorder) {
                    s->reconfig = true;
                    atomic_fetch_add(&g_reconfigs, 1);
                }
            }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_MaxAllowedFrameQP)) {
        double n = 0;
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &n) ||
            !isfinite(n) || trunc(n) != n || n < 1 || n > 51) {
            status = kVTParameterErr;
        } else {
            s->max_qp = (int)n;
            if (s->av) {
                s->av->qmax = s->max_qp;
                ELOG("bsvenc_vt: dynamic MaxAllowedFrameQP=%d stored on active %s session",
                     s->max_qp, s->hevc ? "hvc1" : "avc1");
            }
        }
    } else if (CFEqual(key, kBSVMaxRealTimeFrameRateKey)) {
        double n = 0;
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &n) ||
            !isfinite(n) || n < 0) {
            status = kVTParameterErr;
        } else {
            s->max_realtime_fps = n;
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_Quality)) {
        double q = 0;
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &q) ||
            !isfinite(q) || q < 0.0 || q > 1.0) {
            status = kVTParameterErr;
        } else {
            s->quality = q;
            s->quality_set = true;
            if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
        }
    } else if (CFEqual(key, kVTCompressionPropertyKey_ConstantBitRate)) {
        double n = 0;
        if (CFGetTypeID(value) != CFNumberGetTypeID() ||
            !CFNumberGetValue(value, kCFNumberDoubleType, &n) ||
            !isfinite(n) || n < 0 || trunc(n) != n) {
            status = kVTParameterErr;
        } else if (n == 0) {
            if (s->cbr) { s->cbr = false; note_rate_change_locked(s); }
        } else {
            s->bitrate = n;
            s->cbr = true;
            s->quality_set = false;
            note_rate_change_locked(s);
        }
    } else {
        double number = 0;
        bool known = false, integer = true, allow_zero = false;
        if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) known = true;
        else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) { known = true; integer = false; }
        else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) { known = true; allow_zero = true; }
        else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) { known = true; integer = false; allow_zero = true; }

        if (!known) {
            status = kVTPropertyNotSupportedErr;
        } else if (CFGetTypeID(value) != CFNumberGetTypeID() ||
                   !CFNumberGetValue(value, kCFNumberDoubleType, &number) ||
                   !isfinite(number) || (allow_zero ? number < 0 : number <= 0) ||
                   (integer && trunc(number) != number)) {
            status = kVTParameterErr;
        } else if (CFEqual(key, kVTCompressionPropertyKey_AverageBitRate)) {
            if (number != s->bitrate || s->quality_set) {
                s->bitrate = number;
                s->quality_set = false;
                note_rate_change_locked(s);
            }
        } else if (CFEqual(key, kVTCompressionPropertyKey_ExpectedFrameRate)) {
            if (number != s->fps || !s->fps_known) {
                s->fps = number;
                s->fps_known = true;
                if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
            }
        } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameInterval)) {
            bool unlim = (number == 0);
            if (number != s->gop || !s->gop_explicit || unlim != s->gop_unlimited) {
                s->gop = number;
                s->gop_explicit = true;
                s->gop_unlimited = unlim;
                if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
            }
        } else if (CFEqual(key, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration)) {
            bool unlim = (number == 0);
            if (number != s->gop_duration || s->gop_explicit || unlim != s->gop_unlimited) {
                s->gop_duration = number;
                s->gop_explicit = false;
                s->gop_unlimited = unlim;
                if (s->av) { s->reconfig = true; atomic_fetch_add(&g_reconfigs, 1); }
            }
        }
    }

    pthread_mutex_unlock(&s->lock);
    return status;
}

static CFDictionaryRef property_info(CFStringRef type, bool readonly, const char *explanation)
{
    CFStringRef text = CFStringCreateWithCString(NULL, explanation, kCFStringEncodingUTF8);
    CFStringRef rw = readonly ? kVTPropertyReadWriteStatus_ReadOnly : kVTPropertyReadWriteStatus_ReadWrite;
    const void *keys[] = { kVTPropertyReadWriteStatusKey, kVTPropertyDocumentationKey, kVTPropertyTypeKey };
    const void *values[] = { rw, text, type };
    CFDictionaryRef d = CFDictionaryCreate(NULL, keys, values, type ? 3 : 2,
                                           &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(text);
    return d;
}

static void add_supported_prop(CFMutableDictionaryRef d, CFStringRef key, CFStringRef type, bool readonly, const char *doc)
{
    CFDictionaryRef info = property_info(type, readonly, doc);
    CFDictionarySetValue(d, key, info);
    CFRelease(info);
}

static OSStatus supported(BSVEncoderRef o, CFDictionaryRef *out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    enc_state *s = state(o);
    pthread_mutex_lock(&s->lock);
    bool invalid = s->invalid;
    pthread_mutex_unlock(&s->lock);
    if (invalid) return kVTInvalidSessionErr;

    CFMutableDictionaryRef d = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    add_supported_prop(d, kVTVideoEncoderSpecification_EnableLowLatencyRateControl, kVTPropertyType_Boolean, false, "Low-latency CBR/VBR rate control with zero B-frames.");
    add_supported_prop(d, kVTCompressionPropertyKey_RealTime, kVTPropertyType_Boolean, false, "Low-latency real-time rate control and zero B-frames.");
    add_supported_prop(d, kVTCompressionPropertyKey_AllowFrameReordering, kVTPropertyType_Boolean, false, "Enable or forbid B-frame reordering.");
    add_supported_prop(d, kVTCompressionPropertyKey_AllowOpenGOP, kVTPropertyType_Boolean, false, "Permit or forbid open GOP structures.");
    add_supported_prop(d, kVTCompressionPropertyKey_PrioritizeEncodingSpeedOverQuality, kVTPropertyType_Boolean, false, "Select fast preset/compression level.");
    add_supported_prop(d, kVTCompressionPropertyKey_AverageBitRate, kVTPropertyType_Number, false, "Target average bitrate in bits/s.");
    add_supported_prop(d, kVTCompressionPropertyKey_ConstantBitRate, kVTPropertyType_Number, false, "Constant bitrate target in bits/s.");
    add_supported_prop(d, kVTCompressionPropertyKey_DataRateLimits, NULL, false, "Peak [bytes, seconds, ...] rate caps.");
    add_supported_prop(d, kVTCompressionPropertyKey_ExpectedFrameRate, kVTPropertyType_Number, false, "Expected input frame rate in frames/s.");
    add_supported_prop(d, kBSVMaxRealTimeFrameRateKey, kVTPropertyType_Number, false, "Maximum real-time submission frame rate in frames/s.");
    add_supported_prop(d, kVTCompressionPropertyKey_MaxKeyFrameInterval, kVTPropertyType_Number, false, "Maximum GOP length in frames.");
    add_supported_prop(d, kVTCompressionPropertyKey_MaxKeyFrameIntervalDuration, kVTPropertyType_Number, false, "Maximum GOP duration in seconds.");
    add_supported_prop(d, kVTCompressionPropertyKey_MaxAllowedFrameQP, kVTPropertyType_Number, false, "Maximum allowed frame QP [1, 51].");
    add_supported_prop(d, kVTCompressionPropertyKey_Quality, kVTPropertyType_Number, false, "Normalized quality [0.0, 1.0].");
    add_supported_prop(d, kVTCompressionPropertyKey_MaxFrameDelayCount, kVTPropertyType_Number, false, "Maximum frame delay count.");
    add_supported_prop(d, kVTCompressionPropertyKey_NumberOfPendingFrames, kVTPropertyType_Number, true, "Frames currently buffered in encoder.");
    add_supported_prop(d, kVTCompressionPropertyKey_PixelTransferProperties, NULL, false, "VTPixelTransferSession configuration dictionary.");
    add_supported_prop(d, kVTCompressionPropertyKey_ProfileLevel, kVTPropertyType_Enumeration, false, "Codec profile and level.");
    if (!s->hevc)
        add_supported_prop(d, kVTCompressionPropertyKey_H264EntropyMode, kVTPropertyType_Enumeration, false, "H.264 CABAC or CAVLC.");
    add_supported_prop(d, kVTCompressionPropertyKey_ColorPrimaries, kVTPropertyType_Enumeration, false, "ITU-T H.273 colour primaries.");
    add_supported_prop(d, kVTCompressionPropertyKey_TransferFunction, kVTPropertyType_Enumeration, false, "ITU-T H.273 transfer function.");
    add_supported_prop(d, kVTCompressionPropertyKey_YCbCrMatrix, kVTPropertyType_Enumeration, false, "ITU-T H.273 YCbCr matrix.");
    add_supported_prop(d, CFSTR(BSV_ENCVT_BACKEND_KEY), kVTPropertyType_Boolean, true, "Whether an active encode backend is configured.");
    add_supported_prop(d, kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder, kVTPropertyType_Boolean, true, "True when using VA-API hardware backend.");
    *out = d;
    return noErr;
}

static OSStatus start(BSVEncoderRef o, BSVEncoderSession session, CMVideoDimensions dimensions)
{
    if (!session || dimensions.width <= 0 || dimensions.height <= 0 ||
        (dimensions.width & 1) || (dimensions.height & 1))
        return kVTParameterErr;

    enc_state *s = state(o);
    pthread_mutex_lock(&s->lock);
    OSStatus status = s->invalid ? kVTInvalidSessionErr : s->started ? kVTParameterErr : noErr;
    if (!status) {
        const int32_t fmts[] = {
            kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange,
            kCVPixelFormatType_420YpCbCr8BiPlanarFullRange,
            kCVPixelFormatType_32BGRA,
        };
        CFNumberRef pf_nums[3];
        for (int i = 0; i < 3; ++i) pf_nums[i] = CFNumberCreate(NULL, kCFNumberSInt32Type, &fmts[i]);
        CFArrayRef pf_arr = CFArrayCreate(NULL, (const void **)pf_nums, 3, &kCFTypeArrayCallBacks);
        CFNumberRef width = CFNumberCreate(NULL, kCFNumberSInt32Type, &dimensions.width);
        CFNumberRef height = CFNumberCreate(NULL, kCFNumberSInt32Type, &dimensions.height);
        CFDictionaryRef ios = CFDictionaryCreate(NULL, NULL, NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        const void *keys[] = {
            kCVPixelBufferWidthKey,
            kCVPixelBufferHeightKey,
            kCVPixelBufferPixelFormatTypeKey,
            kCVPixelBufferIOSurfacePropertiesKey,
        };
        const void *values[] = { width, height, pf_arr, ios };
        CFDictionaryRef attributes = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        status = VTEncoderSessionSetPixelBufferAttributes(session, attributes);
        CFRelease(attributes);
        CFRelease(ios);
        CFRelease(width);
        CFRelease(height);
        CFRelease(pf_arr);
        for (int i = 0; i < 3; ++i) CFRelease(pf_nums[i]);

        if (!status) {
            s->session = session;
            s->dimensions = dimensions;
            s->started = true;
            atomic_fetch_add(&g_started, 1);
        }
    }
    pthread_mutex_unlock(&s->lock);
    return status;
}

static OSStatus encode(BSVEncoderRef o, BSVEncoderFrame frame, CVImageBufferRef image, CMTime pts, CMTime duration,
                       CFDictionaryRef properties, VTEncodeInfoFlags *flags)
{
    if (flags) *flags = 0;
    enc_state *s = state(o);
    pthread_mutex_lock(&s->lock);

    if (s->invalid || !s->started) {
        pthread_mutex_unlock(&s->lock);
        return kVTInvalidSessionErr;
    }
    if (!image || !frame ||
        CVPixelBufferGetWidth(image) != (size_t)s->dimensions.width ||
        CVPixelBufferGetHeight(image) != (size_t)s->dimensions.height) {
        pthread_mutex_unlock(&s->lock);
        return kVTParameterErr;
    }

    bool force_idr = false;
    if (properties) {
        if (CFGetTypeID(properties) != CFDictionaryGetTypeID()) {
            pthread_mutex_unlock(&s->lock);
            return kVTParameterErr;
        }
        CFTypeRef force = CFDictionaryGetValue(properties, kVTEncodeFrameOptionKey_ForceKeyFrame);
        if (force) {
            if (CFGetTypeID(force) != CFBooleanGetTypeID()) {
                pthread_mutex_unlock(&s->lock);
                return kVTParameterErr;
            }
            force_idr = CFBooleanGetValue(force);
        }
    }

    if (s->backend == BSV_ENCVT_NONE) {
        atomic_fetch_add(&g_refused, 1);
        pthread_mutex_unlock(&s->lock);
        return kVTVideoEncoderNotAvailableNowErr;
    }

    emit_item batch[MAX_EMIT_BATCH];
    size_t batch_count = 0;
    BSVEncoderSession session = s->session;

    if (!s->av) {
        OSType pf0 = CVPixelBufferGetPixelFormatType(image);
        s->full_range = (pf0 == kCVPixelFormatType_420YpCbCr8BiPlanarFullRange);
        if (!s->colour_primaries) {
            CFTypeRef a = CVBufferCopyAttachment(image, kCVImageBufferColorPrimariesKey, NULL);
            s->colour_primaries = colour_primaries_code(a);
            if (a) CFRelease(a);
        }
        if (!s->colour_trc) {
            CFTypeRef a = CVBufferCopyAttachment(image, kCVImageBufferTransferFunctionKey, NULL);
            s->colour_trc = colour_trc_code(a);
            if (a) CFRelease(a);
        }
        if (!s->colour_matrix) {
            CFTypeRef a = CVBufferCopyAttachment(image, kCVImageBufferYCbCrMatrixKey, NULL);
            s->colour_matrix = colour_matrix_code(a);
            if (a) CFRelease(a);
        }
        if (!s->fps_known && CMTIME_IS_NUMERIC(duration)) {
            double sec = CMTimeGetSeconds(duration);
            if (sec > 0.0005 && sec < 1.5) {
                s->fps = 1.0 / sec;
                s->fps_known = true;
            }
        }
    }

    // Reconfiguration or forced IDR while B-frames are buffered drains the open GOP first
    // so the forced IDR or reconfigured sequence begins cleanly at this frame.
    if (s->av && (s->reconfig || (force_idr && s->active_reorder && s->in_flight > 0))) {
        OSStatus fst = flush_encoder_locked(s, batch, MAX_EMIT_BATCH, &batch_count);
        if (fst != noErr) {
            pthread_mutex_unlock(&s->lock);
            emit_batch_unlocked(session, batch, batch_count);
            return fst;
        }
    }

    if (!s->av) {
        OSStatus ost = open_codec_context(s);
        if (ost != noErr) {
            if (ost == kVTVideoEncoderNotAvailableNowErr) atomic_fetch_add(&g_refused, 1);
            else atomic_fetch_add(&g_encode_errors, 1);
            pthread_mutex_unlock(&s->lock);
            emit_batch_unlocked(session, batch, batch_count);
            return ost;
        }
    }

    if (CVPixelBufferLockBaseAddress(image, kCVPixelBufferLock_ReadOnly) != kCVReturnSuccess) {
        pthread_mutex_unlock(&s->lock);
        emit_batch_unlocked(session, batch, batch_count);
        return kVTVideoEncoderMalfunctionErr;
    }
    OSStatus lst = fill_sw_frame(s, image);
    CVPixelBufferUnlockBaseAddress(image, kCVPixelBufferLock_ReadOnly);
    if (lst != noErr) {
        pthread_mutex_unlock(&s->lock);
        emit_batch_unlocked(session, batch, batch_count);
        return lst;
    }

    uint64_t seq = s->next_seq++;
    pending_frame *slot = &s->pending[seq % PENDING_RING];
    if (slot->in_use) {
        pthread_mutex_unlock(&s->lock);
        emit_batch_unlocked(session, batch, batch_count);
        return kVTVideoEncoderMalfunctionErr;
    }
    *slot = (pending_frame){ .in_use = true, .seq = seq, .frame = frame, .pts = pts, .duration = duration };
    s->dts_ring[s->submitted_in_epoch++ % PENDING_RING] = pts;
    ++s->in_flight;
    atomic_fetch_add(&g_frames_in, 1);

    AVFrame *submit_frame = NULL;
    AVFrame *va_frame = NULL;
    if (s->backend == BSV_ENCVT_VA) {
        va_frame = av_frame_alloc();
        if (!va_frame ||
            av_hwframe_get_buffer(s->va_frames, va_frame, 0) < 0 ||
            av_hwframe_transfer_data(va_frame, s->sw_frame, 0) < 0) {
            if (va_frame) av_frame_free(&va_frame);
            slot->in_use = false;
            --s->in_flight;
            atomic_fetch_add(&g_encode_errors, 1);
            pthread_mutex_unlock(&s->lock);
            emit_batch_unlocked(session, batch, batch_count);
            return kVTVideoEncoderMalfunctionErr;
        }
        submit_frame = va_frame;
    } else {
        submit_frame = s->sw_frame;
    }

    submit_frame->pts = (int64_t)seq;
    submit_frame->duration = 1;
    submit_frame->pict_type = force_idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    submit_frame->color_range = s->av->color_range;
    submit_frame->color_primaries = s->av->color_primaries;
    submit_frame->color_trc = s->av->color_trc;
    submit_frame->colorspace = s->av->colorspace;

    int send_rc = avcodec_send_frame(s->av, submit_frame);
    if (va_frame) av_frame_free(&va_frame);
    if (send_rc < 0) {
        slot->in_use = false;
        --s->in_flight;
        atomic_fetch_add(&g_encode_errors, 1);
        pthread_mutex_unlock(&s->lock);
        emit_batch_unlocked(session, batch, batch_count);
        return kVTVideoEncoderMalfunctionErr;
    }

    OSStatus dst = drain_packets(s, batch, MAX_EMIT_BATCH, &batch_count);
    bool async_buffered = s->active_reorder && s->in_flight > 0;
    pthread_mutex_unlock(&s->lock);

    emit_batch_unlocked(session, batch, batch_count);
    if (flags && async_buffered) *flags = kVTEncodeInfo_Asynchronous;
    return dst == noErr ? noErr : noErr;   // Any packet error was already delivered via EmitEncodedFrame.
}

static OSStatus complete(BSVEncoderRef o, CMTime until)
{
    (void)until;
    enc_state *s = state(o);
    emit_item batch[MAX_EMIT_BATCH];
    size_t count = 0;
    BSVEncoderSession session = NULL;

    pthread_mutex_lock(&s->lock);
    if (s->invalid || !s->started) {
        pthread_mutex_unlock(&s->lock);
        return kVTInvalidSessionErr;
    }
    session = s->session;
    OSStatus st = flush_encoder_locked(s, batch, MAX_EMIT_BATCH, &count);
    pthread_mutex_unlock(&s->lock);

    if (count > 0)
        emit_batch_unlocked(session, batch, count);
    return st;
}

static const BSVBaseClass base_class = {
    .version = 1,
    .derivedStorageSize = sizeof(enc_state),
    .invalidate = invalidate,
    .finalize = finalize,
    .copyDebugDescription = description,
    .copyProperty = copy_property,
    .setProperty = set_property,
};

static const BSVEncoderClass encoder_class = {
    .version = 1,
    .startSession = start,
    .encodeFrame = encode,
    .completeFrames = complete,
    .copySupportedPropertyDictionary = supported,
};

static const BSVEncoderVTable vtable = {
    .base = { NULL, &base_class },
    .encoderClass = &encoder_class,
};

static OSStatus create_with_backend(FourCharCode codec, CFAllocatorRef allocator, int backend, BSVEncoderRef *out)
{
    if (!out) return kVTParameterErr;
    *out = NULL;
    if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC)
        return kVTCouldNotFindVideoEncoderErr;

    OSStatus status = CMDerivedObjectCreate(allocator, &vtable.base, VTVideoEncoderGetClassID(), out);
    if (status) return status;

    enc_state *s = state(*out);
    memset(s, 0, sizeof *s);
    pthread_mutex_init(&s->lock, NULL);
    s->codec = codec;
    s->hevc = (codec == kCMVideoCodecType_HEVC);
    s->backend = backend;
    s->bitrate = 4000000;
    s->fps = 60;
    s->gop = 60;
    s->gop_explicit = true;
    s->quality = 0.75;
    s->h264_profile = 100;
    s->h264_cabac = -1;
    s->max_frame_delay = -1;
    atomic_fetch_add(&g_created, 1);
    return noErr;
}

// Exported factory for active registrations and direct CMBaseObject lifecycle tests.
OSStatus BSVEncVT_CreateInstance(FourCharCode codec, CFAllocatorRef allocator, BSVEncoderRef *out)
{
    pthread_mutex_lock(&g_reg_lock);
    int backend = g_backend;
    pthread_mutex_unlock(&g_reg_lock);
    return create_with_backend(codec, allocator, backend, out);
}

static OSStatus create_diagnostic_instance(FourCharCode codec, CFAllocatorRef allocator, BSVEncoderRef *out)
{
    return create_with_backend(codec, allocator, BSV_ENCVT_NONE, out);
}

static OSStatus register_diagnostic(void)
{
    const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC };
    CFStringRef ids[] = { CFSTR(BSV_ENCVT_DIAG_H264_ID), CFSTR(BSV_ENCVT_DIAG_HEVC_ID) };
    int rating = -1000;
    CFNumberRef r = CFNumberCreate(NULL, kCFNumberIntType, &rating);
    OSStatus status = noErr;

    pthread_mutex_lock(&g_reg_lock);
    for (unsigned i = 0; i < BSV_ENCVT_CODECS && !status; ++i) {
        if (g_diag_registered[i]) continue;
        const void *keys[] = {
            CFSTR("CMClassImplementationID"),
            CFSTR("CMClassImplementationName"),
            CFSTR("VTRating"),
            CFSTR("VTIsHardwareAccelerated"),
        };
        const void *values[] = {
            ids[i],
            CFSTR("BigSurf DIAGNOSTIC ONLY (no encoder backend)"),
            r,
            kCFBooleanFalse,
        };
        CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 4, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        status = VTRegisterVideoEncoderWithInfo(codecs[i], info, create_diagnostic_instance);
        CFRelease(info);
        if (!status) g_diag_registered[i] = true;
    }
    pthread_mutex_unlock(&g_reg_lock);
    CFRelease(r);
    return status;
}

static int reg(int backend, const char *va_lib, const char *drm_device, bsv_encvt_log_fn log)
{
    if (backend != BSV_ENCVT_SW && backend != BSV_ENCVT_VA) return 0;
    const FourCharCode codecs[] = { kCMVideoCodecType_H264, kCMVideoCodecType_HEVC };
    CFStringRef ids[] = { CFSTR(BSV_ENCVT_H264_ID), CFSTR(BSV_ENCVT_HEVC_ID) };
    CFStringRef names[] = {
        backend == BSV_ENCVT_VA ? CFSTR("BigSurf VA-API H.264") : CFSTR("BigSurf Software H.264"),
        backend == BSV_ENCVT_VA ? CFSTR("BigSurf VA-API HEVC") : CFSTR("BigSurf Software HEVC"),
    };
    int rating = 1000, quality = 100;
    CFNumberRef r = CFNumberCreate(NULL, kCFNumberIntType, &rating);
    CFNumberRef q = CFNumberCreate(NULL, kCFNumberIntType, &quality);
    CFBooleanRef hw = (backend == BSV_ENCVT_VA) ? kCFBooleanTrue : kCFBooleanFalse;
    int registered = 0;

    pthread_mutex_lock(&g_reg_lock);
    if (log) g_log = log;
    g_backend = backend;
    if (va_lib) strlcpy(g_va_lib, va_lib, sizeof g_va_lib);
    else g_va_lib[0] = 0;
    if (drm_device) strlcpy(g_drm_device, drm_device, sizeof g_drm_device);
    else g_drm_device[0] = 0;

    for (unsigned i = 0; i < BSV_ENCVT_CODECS; ++i) {
        if (g_main_registered[i]) {
            ++registered;
            continue;
        }
        CFArrayRef profs = supported_profiles(i == 1);
        const void *sk[] = { kVTCompressionPropertyKey_ProfileLevel };
        const void *sv[] = { profs };
        CFDictionaryRef sel = CFDictionaryCreate(NULL, sk, sv, 1, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        // VTQualityRating=100 is required alongside VTRating=1000: VideoToolbox's HEVC
        // picker ranks QualityRating before PerformanceRating (Apple's ave.hevc has 90,
        // hevc.vcp has 100), so omitting VTQualityRating leaves default selection on Apple's encoder.
        const void *keys[] = {
            CFSTR("CMClassImplementationID"),
            CFSTR("CMClassImplementationName"),
            CFSTR("VTEncoderName"),
            CFSTR("VTRating"),
            CFSTR("VTQualityRating"),
            CFSTR("VTIsHardwareAccelerated"),
            kVTVideoEncoderList_SupportedSelectionProperties,
        };
        const void *values[] = { ids[i], names[i], names[i], r, q, hw, sel };
        CFDictionaryRef info = CFDictionaryCreate(NULL, keys, values, 7, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
        OSStatus status = VTRegisterVideoEncoderWithInfo(codecs[i], info, BSVEncVT_CreateInstance);
        CFRelease(info);
        CFRelease(sel);
        CFRelease(profs);
        if (!status) {
            g_main_registered[i] = true;
            ++registered;
        }
        ELOG("bsvenc_vt: %s %s in %s pid %d (VTRegisterVideoEncoderWithInfo -> %d, rating 1000, %s back end)",
             status ? "NOT registered" : "registered", i ? "hvc1" : "avc1",
             getprogname(), getpid(), (int)status, backend == BSV_ENCVT_VA ? "va" : "sw");
    }
    pthread_mutex_unlock(&g_reg_lock);
    CFRelease(q);
    CFRelease(r);
    return registered;
}

static void counts(bsv_encvt_counts *out)
{
    if (!out) return;
    *out = (bsv_encvt_counts){
        .created = atomic_load(&g_created),
        .started = atomic_load(&g_started),
        .encode_refused = atomic_load(&g_refused),
        .invalidated = atomic_load(&g_invalidated),
        .finalized = atomic_load(&g_finalized),
        .frames_in = atomic_load(&g_frames_in),
        .samples_out = atomic_load(&g_samples_out),
        .keyframes_out = atomic_load(&g_keyframes_out),
        .encode_errors = atomic_load(&g_encode_errors),
        .reconfigs = atomic_load(&g_reconfigs),
    };
}

const bsv_encvt_api *BSVEncVT_API(void)
{
    static const bsv_encvt_api api = {
        .version = BSV_ENCVT_API_VERSION,
        .backend_available = true,
        .register_diagnostic = register_diagnostic,
        .reg = reg,
        .counts = counts,
    };
    return &api;
}
