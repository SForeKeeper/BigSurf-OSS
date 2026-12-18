// H.264 / HEVC parameter sets and slice headers for libbsvdec_vt.dylib (#112 stage V3); see bsv_nal.h.
#include "bsv_nal.h"

#include <string.h>

// ---- RBSP bit reader: emulation prevention bytes removed, the first RBSP_MAX bytes only (every field read here lies
// well inside: an SPS's window comes before its VUI, a slice's field flags within its first bytes).
enum { RBSP_MAX = 1024 };
typedef struct { uint8_t b[RBSP_MAX]; size_t n, pos; int bad; } br;

static void br_init(br *r, const uint8_t *p, size_t n)
{
    r->n = r->pos = 0; r->bad = 0;
    int zeros = 0;
    for (size_t i = 0; i < n && r->n < RBSP_MAX; i++) {
        if (zeros >= 2 && p[i] == 3) { zeros = 0; continue; }
        zeros = p[i] ? 0 : zeros + 1;
        r->b[r->n++] = p[i];
    }
}

static unsigned u(br *r, int bits)
{
    unsigned v = 0;
    for (int i = 0; i < bits; i++) {
        if (r->pos >= 8 * r->n) { r->bad = 1; return 0; }
        v = v << 1 | ((r->b[r->pos >> 3] >> (7 - (r->pos & 7))) & 1);
        r->pos++;
    }
    return v;
}

static unsigned ue(br *r)
{
    int lz = 0;
    while (!r->bad && !u(r, 1)) if (++lz > 31) { r->bad = 1; return 0; }
    if (r->bad) return 0;
    return (unsigned)((1ull << lz) - 1 + u(r, lz));
}

static int se(br *r)
{
    const unsigned k = ue(r);
    return k & 1 ? (int)((k + 1) / 2) : -(int)(k / 2);
}

static void skip(br *r, int bits) { while (bits > 0 && !r->bad) { const int k = bits > 24 ? 24 : bits; u(r, k); bits -= k; } }

// ---- H.264 ----------------------------------------------------------------------------------------------------------

static int h264_sps(bsv_ps *ps, br *r)
{
    const unsigned profile = u(r, 8);
    skip(r, 16);                                    // constraint flags, level_idc
    const unsigned id = ue(r);
    if (r->bad || id > 31) return -1;
    bsv_sps s = { 0 };
    unsigned chroma = 1;
    if (profile == 100 || profile == 110 || profile == 122 || profile == 244 || profile == 44 || profile == 83 || profile == 86 ||
        profile == 118 || profile == 128 || profile == 138 || profile == 139 || profile == 134 || profile == 135) {
        chroma = ue(r);
        if (chroma == 3) s.separate_colour_plane = (int)u(r, 1);
        ue(r); ue(r);                               // bit depths
        u(r, 1);                                    // qpprime_y_zero_transform_bypass_flag
        if (u(r, 1)) {                              // seq_scaling_matrix_present_flag
            for (int i = 0; i < (chroma != 3 ? 8 : 12) && !r->bad; i++) {
                if (!u(r, 1)) continue;
                int last = 8, next = 8;
                for (int j = 0; j < (i < 6 ? 16 : 64) && !r->bad; j++) {
                    if (next) next = (last + se(r) + 256) % 256;
                    last = next ? next : last;
                }
            }
        }
    }
    s.log2_max_frame_num = (int)ue(r) + 4;
    const unsigned poc = ue(r);
    if (poc == 0) ue(r);
    else if (poc == 1) {
        u(r, 1); se(r); se(r);
        const unsigned k = ue(r);
        if (k > 255) return -1;
        for (unsigned i = 0; i < k; i++) se(r);
    }
    ue(r); u(r, 1);                                 // max_num_ref_frames, gaps_in_frame_num_value_allowed_flag
    const unsigned wmb = ue(r) + 1, hmu = ue(r) + 1;
    s.frame_mbs_only = (int)u(r, 1);
    if (!s.frame_mbs_only) u(r, 1);                 // mb_adaptive_frame_field_flag
    u(r, 1);                                        // direct_8x8_inference_flag
    if (r->bad || wmb > 1024 || hmu > 1024 || chroma > 3) return -1;
    s.width = (int)wmb * 16;
    s.height = (int)hmu * 16 * (2 - s.frame_mbs_only);
    if (u(r, 1)) {                                  // frame_cropping_flag
        const int mono = chroma == 0 || s.separate_colour_plane;
        const int ux = mono || chroma == 3 ? 1 : 2, uy = (mono || chroma != 1 ? 1 : 2) * (2 - s.frame_mbs_only);
        const unsigned l = ue(r), rt = ue(r), t = ue(r), b = ue(r);
        if (l > 8192 || rt > 8192 || t > 8192 || b > 8192) return -1;
        s.crop_l = (int)l * ux; s.crop_r = (int)rt * ux; s.crop_t = (int)t * uy; s.crop_b = (int)b * uy;
    }
    if (r->bad) return -1;
    s.valid = 1;
    ps->sps[id] = s;
    return (int)id;
}

static int pps(bsv_ps *ps, br *r, unsigned max_pps, unsigned max_sps)
{
    const unsigned id = ue(r), sps = ue(r);
    if (r->bad || id >= max_pps || sps >= max_sps) return -1;
    ps->pps[id] = (bsv_pps){ 1, (int)sps };
    return (int)id;
}

static int h264_slice(const bsv_ps *ps, br *r, int idr, bsv_slice *sl)
{
    bsv_slice x = { 0 };
    x.idr = idr;
    x.first = ue(r) == 0;
    ue(r);                                          // slice_type
    const unsigned pid = ue(r);
    if (r->bad || pid > 255) return -1;
    x.pps_id = (int)pid;
    const bsv_sps *s = bsv_nal_sps_of(ps, &x);
    if (s) {
        if (s->separate_colour_plane) u(r, 2);
        x.frame_num = (int)u(r, s->log2_max_frame_num);
        if (!s->frame_mbs_only && (x.field = (int)u(r, 1))) x.bottom = (int)u(r, 1);
    }
    if (r->bad) return -1;
    if (sl) *sl = x;
    return BSV_NAL_SLICE;
}

// ---- HEVC -----------------------------------------------------------------------------------------------------------

static int hevc_sps(bsv_ps *ps, br *r)
{
    u(r, 4);                                        // sps_video_parameter_set_id
    const unsigned msl = u(r, 3);                   // sps_max_sub_layers_minus1
    u(r, 1);
    if (msl > 6) return -1;
    skip(r, 88 + 8);                                // general profile_tier_level, general_level_idc
    unsigned prof[8] = { 0 }, lev[8] = { 0 };
    for (unsigned i = 0; i < msl; i++) { prof[i] = u(r, 1); lev[i] = u(r, 1); }
    if (msl) skip(r, 2 * (8 - (int)msl));
    for (unsigned i = 0; i < msl; i++) { if (prof[i]) skip(r, 88); if (lev[i]) skip(r, 8); }
    const unsigned id = ue(r), chroma = ue(r);
    if (r->bad || id > 15 || chroma > 3) return -1;
    bsv_sps s = { 0 };
    s.frame_mbs_only = 1;
    if (chroma == 3) s.separate_colour_plane = (int)u(r, 1);
    const unsigned w = ue(r), h = ue(r);
    if (r->bad || w > 16888 || h > 16888) return -1;
    s.width = (int)w; s.height = (int)h;
    if (u(r, 1)) {                                  // conformance_window_flag
        const int mono = chroma == 0 || s.separate_colour_plane;
        const int ux = mono || chroma == 3 ? 1 : 2, uy = mono || chroma != 1 ? 1 : 2;
        const unsigned l = ue(r), rt = ue(r), t = ue(r), b = ue(r);
        if (l > 8192 || rt > 8192 || t > 8192 || b > 8192) return -1;
        s.crop_l = (int)l * ux; s.crop_r = (int)rt * ux; s.crop_t = (int)t * uy; s.crop_b = (int)b * uy;
    }
    if (r->bad) return -1;
    s.valid = 1;
    ps->sps[id] = s;
    return (int)id;
}

static int hevc_slice(br *r, int type, bsv_slice *sl)
{
    bsv_slice x = { 0 };
    x.first = (int)u(r, 1);
    x.idr = type == 19 || type == 20;
    if (type >= 16 && type <= 23) u(r, 1);          // no_output_of_prior_pics_flag
    const unsigned pid = ue(r);
    if (r->bad || pid > 63) return -1;
    x.pps_id = (int)pid;
    if (sl) *sl = x;
    return BSV_NAL_SLICE;
}

// ---- entry points ---------------------------------------------------------------------------------------------------

// A parameter set's id (>= 0) or -1; any other unit BSV_NAL_SLICE + 100 or BSV_NAL_OTHER + 100.
static int parse(bsv_ps *ps, const uint8_t *p, size_t n, bsv_slice *sl)
{
    br local, *b = &local;
    if (!n) return -1;
    if (!ps->hevc) {
        const int t = p[0] & 0x1f;
        if (t != 1 && t != 5 && t != 7 && t != 8) return BSV_NAL_OTHER + 100;
        br_init(b, p + 1, n - 1);
        if (t == 7) return h264_sps(ps, b);
        if (t == 8) return pps(ps, b, 256, 32);
        return h264_slice(ps, b, t == 5, sl) < 0 ? -1 : BSV_NAL_SLICE + 100;
    }
    if (n < 2) return -1;
    const int t = (p[0] >> 1) & 0x3f, layer = ((p[0] & 1) << 5) | (p[1] >> 3);
    if (layer) return BSV_NAL_OTHER + 100;          // the base layer only, as libavcodec without multilayer output
    if (t == 32) return n > 2 ? p[2] >> 4 : -1;    // VPS: its id only
    if (t != 33 && t != 34 && !(t <= 9 || (t >= 16 && t <= 21))) return BSV_NAL_OTHER + 100;   // parameter sets, VCL units
    br_init(b, p + 2, n - 2);
    if (t == 33) return hevc_sps(ps, b);
    if (t == 34) return pps(ps, b, 64, 16);
    return hevc_slice(b, t, sl) < 0 ? -1 : BSV_NAL_SLICE + 100;
}

int bsv_nal_parse(bsv_ps *ps, const uint8_t *p, size_t n, bsv_slice *sl)
{
    const int r = parse(ps, p, n, sl);
    return r < 0 ? -1 : r >= 100 ? r - 100 : BSV_NAL_PARAM;
}

int bsv_nal_ps_id(int hevc, const uint8_t *p, size_t n)
{
    static _Thread_local bsv_ps scratch;
    scratch.hevc = hevc;
    const int r = parse(&scratch, p, n, NULL);
    return r >= 100 ? -1 : r;
}

const bsv_sps *bsv_nal_sps_of(const bsv_ps *ps, const bsv_slice *sl)
{
    if (sl->pps_id < 0 || sl->pps_id > 255 || !ps->pps[sl->pps_id].valid) return NULL;
    const bsv_sps *s = &ps->sps[ps->pps[sl->pps_id].sps_id];
    return s->valid ? s : NULL;
}

int bsv_nal_config(bsv_ps *ps, const uint8_t *b, size_t n, int *len_size)
{
    size_t at;
    if (!ps->hevc) {
        if (n < 7 || b[0] != 1) return -1;
        *len_size = (b[4] & 3) + 1;
        at = 5;
        for (int set = 0; set < 2; set++) {        // SPS list, then PPS list
            if (at >= n) return -1;
            const int k = set ? b[at] : b[at] & 0x1f;
            at++;
            for (int i = 0; i < k; i++) {
                if (at + 2 > n) return -1;
                const size_t len = (size_t)b[at] << 8 | b[at + 1];
                at += 2;
                if (at + len > n) return -1;
                bsv_nal_parse(ps, b + at, len, NULL);
                at += len;
            }
        }
        return 0;
    }
    if (n < 23 || b[0] != 1) return -1;
    *len_size = (b[21] & 3) + 1;
    const int arrays = b[22];
    at = 23;
    for (int a = 0; a < arrays; a++) {
        if (at + 3 > n) return -1;
        const int k = b[at + 1] << 8 | b[at + 2];
        at += 3;
        for (int i = 0; i < k; i++) {
            if (at + 2 > n) return -1;
            const size_t len = (size_t)b[at] << 8 | b[at + 1];
            at += 2;
            if (at + len > n) return -1;
            bsv_nal_parse(ps, b + at, len, NULL);
            at += len;
        }
    }
    return 0;
}

int bsv_nal_sample(bsv_ps *ps, const uint8_t *d, size_t n, int len_size, int *pictures, int *fields, bsv_slice *first)
{
    *pictures = *fields = 0;
    memset(first, 0, sizeof *first);
    for (size_t at = 0; at < n;) {
        if (at + (size_t)len_size > n) return -1;
        size_t len = 0;
        for (int i = 0; i < len_size; i++) len = len << 8 | d[at + (size_t)i];
        at += (size_t)len_size;
        if (len > n - at) return -1;
        bsv_slice sl;
        if (len && bsv_nal_parse(ps, d + at, len, &sl) == BSV_NAL_SLICE && sl.first) {
            if (!(*pictures)++) *first = sl;
            *fields += sl.field;
        }
        at += len;
    }
    return 0;
}
