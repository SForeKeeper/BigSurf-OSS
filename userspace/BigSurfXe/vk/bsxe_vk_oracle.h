/*
 * CPU and analytic oracles for bsxe-vk. Portable C17, no Vulkan: the same
 * file builds on macOS and on the Linux oracle install (tools/xe-linux-oracle.py).
 *
 * coh:    v[i] = 3i + 7, i < BSXE_COH_N.
 * big:    a[i], b[i] from one xorshift32 stream (a then b per index) seeded with BSXE_BIG_SEED;
 *         out[i] = (a[i] * BSXE_BIG_MUL) ^ b[i] modulo 2^32; sum = Σ out[i] modulo 2^32.
 * render: BSXE_RT_W × BSXE_RT_H R8G8B8A8_UNORM, rows top to bottom, cleared to (0,0,0,255); primitives drawn in
 *         order, the last one covering a pixel centre wins. Vertices are integers in quarter pixels; a pixel
 *         centre (x + 1/2, y + 1/2) is (4x + 2, 4y + 2) there, so coverage is decided with exact integer edge
 *         functions. bsxe_scene_check() proves that no centre lies within 1/64 px of any outer edge, which makes
 *         the image the same for every conformant rasterizer with at least 4 subpixel bits.
 */
#ifndef BSXE_VK_ORACLE_H
#define BSXE_VK_ORACLE_H

#include <stddef.h>
#include <stdint.h>

#define BSXE_COH_N 65536u
#define BSXE_COH_LINE_WORDS 16u /* one 64-byte CPU cache line */
#define BSXE_BIG_N (1u << 20)
#define BSXE_BIG_SEED 0x2545F491u
#define BSXE_BIG_MUL 2654435761u
#define BSXE_RT_W 256u
#define BSXE_RT_H 256u
#define BSXE_SCENE_PRIMS 3u
#define BSXE_SCENE_VERTICES 12u /* two triangles, and the rectangle as two triangles */
#define BSXE_VERTEX_FLOATS 6u   /* position in pixels (2), colour (4) */

enum bsxe_prim_kind { BSXE_PRIM_TRIANGLE = 1, BSXE_PRIM_RECT = 2 };

struct bsxe_prim {
    enum bsxe_prim_kind kind;
    /* Quarter-pixel integers. Triangle: three vertices. Rectangle: [0] = (x0, y0), [1] = (x1, y1), x0 < x1, y0 < y1. */
    int32_t q[3][2];
    uint8_t rgba[4]; /* each 0 or 255 */
};

extern const struct bsxe_prim bsxe_scene[BSXE_SCENE_PRIMS];

uint32_t bsxe_coh_expect(uint32_t i);
uint32_t bsxe_xorshift32(uint32_t *state);
void bsxe_big_inputs(uint32_t *a, uint32_t *b, uint32_t n);
uint32_t bsxe_big_expect(uint32_t a, uint32_t b);
/* Fills out[0..n) from a and b and returns the sum modulo 2^32. */
uint32_t bsxe_big_reference(const uint32_t *a, const uint32_t *b, uint32_t *out, uint32_t n);

/* 0 when the scene meets the margin and range rules; otherwise -1 with a reason in why. */
int bsxe_scene_check(char *why, size_t why_size);
/* BSXE_SCENE_VERTICES × BSXE_VERTEX_FLOATS floats, triangle list in draw order. */
void bsxe_scene_vertices(float *out);
/* rgba holds BSXE_RT_W * BSXE_RT_H * 4 bytes. */
void bsxe_render_analytic(uint8_t *rgba);

#endif
