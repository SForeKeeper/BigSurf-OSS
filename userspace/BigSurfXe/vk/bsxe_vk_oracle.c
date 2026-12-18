/* CPU and analytic oracles for bsxe-vk; contract in bsxe_vk_oracle.h. */
#include "bsxe_vk_oracle.h"

#include <stdio.h>
#include <string.h>

/*
 * Triangle vertices sit on .25/.75 offsets; every outer edge has a reduced direction (p, q) with p² + q² ≤ 256 and
 * p·(2 − ay) − q·(2 − ax) ≢ 0 (mod 4), so its edge function never vanishes on a centre and stays ≥ 1/64 px away
 * (bsxe_scene_check proves it by enumeration). The rectangle's edges are axis-aligned at .25/.75, 1/4 px from
 * every centre; its diagonal is internal and both halves have the same colour.
 */
const struct bsxe_prim bsxe_scene[BSXE_SCENE_PRIMS] = {
    { BSXE_PRIM_TRIANGLE, { { 931, 443 }, { 47, 783 }, { 139, 47 } }, { 255, 0, 0, 255 } },
    { BSXE_PRIM_TRIANGLE, { { 87, 97 }, { 1007, 465 }, { 271, 741 } }, { 0, 255, 0, 255 } },
    { BSXE_PRIM_RECT, { { 385, 547 }, { 799, 961 }, { 0, 0 } }, { 255, 255, 0, 255 } },
};

uint32_t bsxe_coh_expect(uint32_t i)
{
    return i * 3u + 7u;
}

uint32_t bsxe_xorshift32(uint32_t *state)
{
    uint32_t x = *state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *state = x;
    return x;
}

void bsxe_big_inputs(uint32_t *a, uint32_t *b, uint32_t n)
{
    uint32_t state = BSXE_BIG_SEED;
    for (uint32_t i = 0; i < n; i++) {
        a[i] = bsxe_xorshift32(&state);
        b[i] = bsxe_xorshift32(&state);
    }
}

uint32_t bsxe_big_expect(uint32_t a, uint32_t b)
{
    return (a * BSXE_BIG_MUL) ^ b;
}

uint32_t bsxe_big_reference(const uint32_t *a, const uint32_t *b, uint32_t *out, uint32_t n)
{
    uint32_t sum = 0;
    for (uint32_t i = 0; i < n; i++) {
        out[i] = bsxe_big_expect(a[i], b[i]);
        sum += out[i];
    }
    return sum;
}

/* Twice the signed area of (a, b, p) in quarter-pixel units squared. */
static int64_t edge(const int32_t a[2], const int32_t b[2], int64_t px, int64_t py)
{
    return (int64_t)(b[0] - a[0]) * (py - a[1]) - (int64_t)(b[1] - a[1]) * (px - a[0]);
}

static int covers(const struct bsxe_prim *prim, uint32_t x, uint32_t y)
{
    int64_t px = 4 * (int64_t)x + 2, py = 4 * (int64_t)y + 2;
    if (prim->kind == BSXE_PRIM_RECT)
        return px > prim->q[0][0] && px < prim->q[1][0] && py > prim->q[0][1] && py < prim->q[1][1];
    int64_t e0 = edge(prim->q[0], prim->q[1], px, py);
    int64_t e1 = edge(prim->q[1], prim->q[2], px, py);
    int64_t e2 = edge(prim->q[2], prim->q[0], px, py);
    return (e0 > 0 && e1 > 0 && e2 > 0) || (e0 < 0 && e1 < 0 && e2 < 0);
}

static int in_range(int32_t v, uint32_t extent)
{
    return v >= 0 && v <= 4 * (int32_t)extent;
}

int bsxe_scene_check(char *why, size_t why_size)
{
    for (uint32_t p = 0; p < BSXE_SCENE_PRIMS; p++) {
        const struct bsxe_prim *prim = &bsxe_scene[p];
        unsigned corners = prim->kind == BSXE_PRIM_RECT ? 2u : 3u;
        for (unsigned v = 0; v < corners; v++) {
            if (!in_range(prim->q[v][0], BSXE_RT_W) || !in_range(prim->q[v][1], BSXE_RT_H)) {
                snprintf(why, why_size, "prim %u vertex %u outside the target", p, v);
                return -1;
            }
        }
        for (unsigned c = 0; c < 4; c++) {
            if (prim->rgba[c] != 0 && prim->rgba[c] != 255) {
                snprintf(why, why_size, "prim %u channel %u not 0 or 255", p, c);
                return -1;
            }
        }
        if (prim->kind == BSXE_PRIM_RECT) {
            /* Axis-aligned edges: a centre's distance is |q − (4k + 2)| / 4 px; require ≥ 1/64 px, i.e. q odd. */
            for (unsigned v = 0; v < 2; v++)
                for (unsigned axis = 0; axis < 2; axis++)
                    if ((prim->q[v][axis] & 1) == 0) {
                        snprintf(why, why_size, "prim %u rectangle edge on a half-pixel lattice", p);
                        return -1;
                    }
            if (prim->q[0][0] >= prim->q[1][0] || prim->q[0][1] >= prim->q[1][1]) {
                snprintf(why, why_size, "prim %u rectangle corners not ordered", p);
                return -1;
            }
            continue;
        }
        for (unsigned e = 0; e < 3; e++) {
            const int32_t *a = prim->q[e], *b = prim->q[(e + 1) % 3];
            int64_t dx = b[0] - a[0], dy = b[1] - a[1];
            int64_t len2 = dx * dx + dy * dy;
            if (len2 == 0) {
                snprintf(why, why_size, "prim %u edge %u degenerate", p, e);
                return -1;
            }
            /* distance = |E| / len quarter px ≥ 1/16 quarter px (1/64 px)  ⇔  256 E² ≥ len². */
            for (uint32_t y = 0; y < BSXE_RT_H; y++)
                for (uint32_t x = 0; x < BSXE_RT_W; x++) {
                    int64_t ev = edge(a, b, 4 * (int64_t)x + 2, 4 * (int64_t)y + 2);
                    if (256 * ev * ev < len2) {
                        snprintf(why, why_size, "prim %u edge %u within 1/64 px of centre (%u, %u)", p, e, x, y);
                        return -1;
                    }
                }
        }
    }
    return 0;
}

static void put_vertex(float **out, int32_t qx, int32_t qy, const uint8_t rgba[4])
{
    float *v = *out;
    v[0] = (float)qx / 4.0f; /* exact: |qx| < 2^24 */
    v[1] = (float)qy / 4.0f;
    for (unsigned c = 0; c < 4; c++)
        v[2 + c] = rgba[c] ? 1.0f : 0.0f;
    *out = v + BSXE_VERTEX_FLOATS;
}

void bsxe_scene_vertices(float *out)
{
    for (uint32_t p = 0; p < BSXE_SCENE_PRIMS; p++) {
        const struct bsxe_prim *prim = &bsxe_scene[p];
        if (prim->kind == BSXE_PRIM_TRIANGLE) {
            for (unsigned v = 0; v < 3; v++)
                put_vertex(&out, prim->q[v][0], prim->q[v][1], prim->rgba);
            continue;
        }
        int32_t x0 = prim->q[0][0], y0 = prim->q[0][1], x1 = prim->q[1][0], y1 = prim->q[1][1];
        put_vertex(&out, x0, y0, prim->rgba);
        put_vertex(&out, x1, y0, prim->rgba);
        put_vertex(&out, x1, y1, prim->rgba);
        put_vertex(&out, x0, y0, prim->rgba);
        put_vertex(&out, x1, y1, prim->rgba);
        put_vertex(&out, x0, y1, prim->rgba);
    }
}

void bsxe_render_analytic(uint8_t *rgba)
{
    for (uint32_t y = 0; y < BSXE_RT_H; y++)
        for (uint32_t x = 0; x < BSXE_RT_W; x++) {
            static const uint8_t clear[4] = { 0, 0, 0, 255 };
            const uint8_t *color = clear;
            for (uint32_t p = 0; p < BSXE_SCENE_PRIMS; p++)
                if (covers(&bsxe_scene[p], x, y))
                    color = bsxe_scene[p].rgba;
            memcpy(rgba + 4 * ((size_t)y * BSXE_RT_W + x), color, 4);
        }
}
