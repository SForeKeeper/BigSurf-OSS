// H.264 and HEVC parameter sets and slice headers, as far as libbsvdec_vt.dylib needs them (#112 stage V3): the
// conformance window (cropping) of the active SPS, and for H.264 whether a sample codes a field. libavcodec exports
// the window only on its display-order output frames, while the decoder emits each picture in decode order from the
// buffer libavcodec allocated for it (bsv_dec_vt.c), so the window is read from the parameter sets here.
// Syntax: H.264 7.3.2.1.1, 7.3.2.2, 7.3.3; HEVC 7.3.2.2.1, 7.3.2.3.1, 7.3.3, 7.3.6.1.
#pragma once
#include <stddef.h>
#include <stdint.h>

typedef struct {
    int valid;
    int width, height;              // decoded picture size in luma samples
    int crop_l, crop_r, crop_t, crop_b;   // conformance window offsets in luma samples
    int frame_mbs_only;             // H.264: 0 when fields or MBAFF may occur
    int log2_max_frame_num;         // H.264
    int separate_colour_plane;
} bsv_sps;

typedef struct { int valid, sps_id; } bsv_pps;

typedef struct {
    int hevc;
    bsv_sps sps[32];                // H.264 has 32 SPS ids, HEVC 16
    bsv_pps pps[256];               // H.264 256 PPS ids, HEVC 64
} bsv_ps;

typedef struct {
    int first;                      // first slice of a picture (first_mb_in_slice 0, first_slice_segment_in_pic_flag)
    int pps_id;
    int field, bottom;              // H.264 field_pic_flag, bottom_field_flag
    int frame_num;                  // H.264
    int idr;
} bsv_slice;

enum { BSV_NAL_OTHER = 0, BSV_NAL_PARAM = 1, BSV_NAL_SLICE = 2 };

// One NAL unit (header included, no start code or length): a parameter set updates ps; a slice fills *sl when
// sl is given. Returns BSV_NAL_PARAM, BSV_NAL_SLICE, BSV_NAL_OTHER, or -1 for a unit that does not parse.
int bsv_nal_parse(bsv_ps *ps, const uint8_t *p, size_t n, bsv_slice *sl);

// The parameter sets of an avcC or hvcC box into ps; *len_size gets the sample NAL length size (1, 2 or 4).
// Returns 0, or -1 when the box does not parse.
int bsv_nal_config(bsv_ps *ps, const uint8_t *box, size_t n, int *len_size);

// The id of a VPS, SPS or PPS unit, or -1 (another unit, or one that does not parse).
int bsv_nal_ps_id(int hevc, const uint8_t *p, size_t n);

// The SPS a slice's picture uses, or NULL.
const bsv_sps *bsv_nal_sps_of(const bsv_ps *ps, const bsv_slice *sl);

// What one length-prefixed sample codes: the parameter sets it carries go into ps first. *pictures counts the
// pictures started in the sample (slices with first set), *fields how many of them are field pictures (H.264), and
// *first the first picture's slice (valid when *pictures > 0). Returns 0, or -1 when a length runs past the end.
int bsv_nal_sample(bsv_ps *ps, const uint8_t *d, size_t n, int len_size, int *pictures, int *fields, bsv_slice *first);
