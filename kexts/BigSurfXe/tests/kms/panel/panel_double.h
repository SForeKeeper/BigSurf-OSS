// SPDX-License-Identifier: MIT
// #47/#45 xe internal I1 (PLAN-xe-internal.md section 7.1): the small doubles the panel prediction harness compiles
// Linux's EDID, intel_panel, intel_dp link, M/N, CDCLK, backlight-selection and VBT code against. One display
// (Xe2_LPD, display version 20), one eDP connector on port A, one pipe. predict_panel.py pastes the vendored
// functions after this header; nothing here reimplements a decision those functions make.
#pragma once
#include <ctype.h>
#include <limits.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t s8;
typedef int16_t s16;
typedef int32_t s32;
typedef int64_t s64;
typedef uint16_t __le16;
typedef uint32_t __le32;
typedef uint64_t __le64;
typedef uint16_t __be16;
typedef unsigned int gfp_t;

#define __packed __attribute__((packed))
#define __always_unused __attribute__((unused))
#define __maybe_unused __attribute__((unused))
#define __printf(a, b) __attribute__((format(printf, a, b)))
#define fallthrough __attribute__((fallthrough))
#define likely(x) (x)
#define unlikely(x) (x)
#define EXPORT_SYMBOL(x)
#define EXPORT_SYMBOL_GPL(x)
#define GFP_KERNEL 0
#define ERR_PTR(e) ((void *)(intptr_t)(e))
#define PTR_ERR(p) ((long)(intptr_t)(p))
#define IS_ERR(p) ((uintptr_t)(p) >= (uintptr_t)-4095)
#define IS_ERR_OR_NULL(p) (!(p) || IS_ERR(p))
#define EINVAL 22
#define ENODEV 19
#define ENOMEM 12
#define ENOENT 2
#define EIO 5
#define E2BIG 7
#define ERANGE 34

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define BUILD_BUG_ON(c) _Static_assert(!(c), #c)
#define BUILD_BUG_ON_MSG(c, m) _Static_assert(!(c), m)
#define BIT(n) (1UL << (n))
#define BIT_ULL(n) (1ULL << (n))
#define GENMASK(h, l) (((~0UL) << (l)) & (~0UL >> (sizeof(long) * 8 - 1 - (h))))
#define GENMASK_ULL(h, l) (((~0ULL) << (l)) & (~0ULL >> (63 - (h))))
#define min(a, b) ((a) < (b) ? (a) : (b))
#define max(a, b) ((a) > (b) ? (a) : (b))
#define min3(a, b, c) min(min(a, b), c)
#define max3(a, b, c) max(max(a, b), c)
#define min_t(t, a, b) ((t)(a) < (t)(b) ? (t)(a) : (t)(b))
#define max_t(t, a, b) ((t)(a) > (t)(b) ? (t)(a) : (t)(b))
#define clamp(v, lo, hi) min(max(v, lo), hi)
#define clamp_t(t, v, lo, hi) min_t(t, max_t(t, v, lo), hi)
#define abs(x) ({ __typeof__(x) _x = (x); _x < 0 ? -_x : _x; })
#define swap(a, b) do { __typeof__(a) _t = (a); (a) = (b); (b) = _t; } while (0)
#define DIV_ROUND_UP(n, d) (((n) + (d) - 1) / (d))
#define DIV_ROUND_UP_ULL(n, d) ((unsigned long long)DIV_ROUND_UP((unsigned long long)(n), (unsigned long long)(d)))
#define DIV_ROUND_CLOSEST(x, d) ({ __typeof__(x) _x = (x); __typeof__(d) _d = (d); \
	(((__typeof__(x))-1) > 0 || ((__typeof__(d))-1) > 0 || ((_x) > 0) == ((_d) > 0)) ? \
	(((_x) + ((_d) / 2)) / (_d)) : (((_x) - ((_d) / 2)) / (_d)); })
#define DIV_ROUND_CLOSEST_ULL(x, d) (((unsigned long long)(x) + (d) / 2) / (d))
#define DIV_ROUND_DOWN_ULL(n, d) ((unsigned long long)(n) / (d))
#define rounddown(x, y) ((x) - ((x) % (y)))
#define roundup(x, y) ((((x) + ((y) - 1)) / (y)) * (y))
#define container_of(ptr, type, member) ((type *)((char *)(ptr) - offsetof(type, member)))
#define typeof_member(T, m) __typeof__(((T *)0)->m)
#define sizeof_field(T, m) sizeof(((T *)0)->m)
#define struct_size(p, member, n) (sizeof(*(p)) + sizeof((p)->member[0]) * (n))
#define offsetofend(T, m) (offsetof(T, m) + sizeof_field(T, m))
#define str_on_off(b) ((b) ? "on" : "off")
#define str_yes_no(b) ((b) ? "yes" : "no")
#define str_enabled_disabled(b) ((b) ? "enabled" : "disabled")

#define check_mul_overflow(a, b, d) __builtin_mul_overflow(a, b, d)
#define check_add_overflow(a, b, d) __builtin_add_overflow(a, b, d)
static inline u64 mul_u32_u32(u32 a, u32 b) { return (u64)a * b; }
static inline u64 div_u64(u64 a, u32 b) { return a / b; }
static inline u64 div64_u64(u64 a, u64 b) { return a / b; }
static inline unsigned long roundup_pow_of_two(unsigned long n) { unsigned long r = 1; while (r < n) r <<= 1; return r; }
static inline int ilog2(unsigned long v) { return 63 - __builtin_clzl(v); }
static inline unsigned int hweight16(unsigned int w) { return __builtin_popcount(w & 0xffff); }
static inline unsigned int hweight8(unsigned int w) { return __builtin_popcount(w & 0xff); }
static inline unsigned int hweight32(unsigned int w) { return __builtin_popcount(w); }
#define fls panel_fls
static inline int fls(unsigned int x) { return x ? 32 - __builtin_clz(x) : 0; }
static inline u16 le16_to_cpu(u16 v) { return v; }
static inline u32 le32_to_cpu(u32 v) { return v; }
static inline u16 get_unaligned_le16(const void *p) { const u8 *b = p; return (u16)(b[0] | b[1] << 8); }
static inline u32 get_unaligned_le32(const void *p) { const u8 *b = p; return b[0] | b[1] << 8 | b[2] << 16 | (u32)b[3] << 24; }
static inline void *kzalloc(size_t n, gfp_t f) { (void)f; return calloc(1, n); }
static inline void *kmalloc(size_t n, gfp_t f) { (void)f; return calloc(1, n); }
static inline void *kcalloc(size_t c, size_t n, gfp_t f) { (void)f; return calloc(c, n); }
static inline void *kmemdup(const void *p, size_t n, gfp_t f) { void *q = kmalloc(n, f); if (q) memcpy(q, p, n); return q; }
static inline void kfree(const void *p) { free((void *)p); }

// Kernel log: drm_dbg_kms lines are part of the prediction (they name the path Linux took), so they print.
#define pr_fmt(f) f
#define drm_dbg_kms(d, ...) panel_log("dbg", __VA_ARGS__)
#define drm_dbg(d, ...) panel_log("dbg", __VA_ARGS__)
#define drm_dbg_dp(d, ...) panel_log("dbg", __VA_ARGS__)
#define drm_info(d, ...) panel_log("info", __VA_ARGS__)
#define drm_notice(d, ...) panel_log("notice", __VA_ARGS__)
#define drm_err(d, ...) panel_log("err", __VA_ARGS__)
#define drm_warn(d, ...) panel_log("warn", __VA_ARGS__)
#define drm_info_once drm_info
#define DRM_DEBUG_KMS(...) panel_log("dbg", __VA_ARGS__)
#define DRM_NOTE(...) panel_log("note", __VA_ARGS__)
#define DRM_ERROR(...) panel_log("err", __VA_ARGS__)
#define WARN_ON(c) ({ bool _c = !!(c); if (_c) panel_log("WARN", "%s:%d %s\n", __FILE__, __LINE__, #c); _c; })
#define WARN_ON_ONCE WARN_ON
#define WARN(c, ...) ({ bool _c = !!(c); if (_c) panel_log("WARN", __VA_ARGS__); _c; })
#define drm_WARN_ON(d, c) WARN_ON(c)
#define drm_WARN_ON_ONCE(d, c) WARN_ON(c)
#define drm_WARN(d, c, ...) WARN(c, __VA_ARGS__)
#define MISSING_CASE(x) panel_log("WARN", "Missing case (%s == %ld)\n", #x, (long)(x))
static int panel_quiet;
static void panel_log(const char *level, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void panel_log(const char *level, const char *fmt, ...)
{
	va_list ap;
	if (panel_quiet)
		return;
	printf("  linux %s: ", level);
	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
}

// list.h
struct list_head { struct list_head *next, *prev; };
#define LIST_HEAD_INIT(n) { &(n), &(n) }
static inline void INIT_LIST_HEAD(struct list_head *l) { l->next = l->prev = l; }
static inline void __list_add(struct list_head *n, struct list_head *p, struct list_head *x)
{ x->prev = n; n->next = x; n->prev = p; p->next = n; }
static inline void list_add_tail(struct list_head *n, struct list_head *h) { __list_add(n, h->prev, h); }
static inline void list_add(struct list_head *n, struct list_head *h) { __list_add(n, h, h->next); }
static inline void list_del(struct list_head *n) { n->prev->next = n->next; n->next->prev = n->prev; }
static inline void list_del_init(struct list_head *n) { list_del(n); INIT_LIST_HEAD(n); }
static inline bool list_empty(const struct list_head *h) { return h->next == h; }
static inline void list_move_tail(struct list_head *n, struct list_head *h) { list_del(n); list_add_tail(n, h); }
static inline void list_move(struct list_head *n, struct list_head *h) { list_del(n); list_add(n, h); }
#define list_entry(p, t, m) container_of(p, t, m)
#define list_first_entry(h, t, m) list_entry((h)->next, t, m)
#define list_first_entry_or_null(h, t, m) (list_empty(h) ? NULL : list_first_entry(h, t, m))
#define list_next_entry(p, m) list_entry((p)->m.next, __typeof__(*(p)), m)
#define list_for_each_entry(p, h, m) \
	for (p = list_entry((h)->next, __typeof__(*p), m); &p->m != (h); p = list_next_entry(p, m))
#define list_for_each_entry_continue(p, h, m) \
	for (p = list_next_entry(p, m); &p->m != (h); p = list_next_entry(p, m))
#define list_for_each_entry_safe(p, n, h, m) \
	for (p = list_entry((h)->next, __typeof__(*p), m), n = list_next_entry(p, m); &p->m != (h); \
	     p = n, n = list_next_entry(n, m))
typedef int (*list_cmp_func_t)(void *, const struct list_head *, const struct list_head *);
// lib/list_sort.c is a stable merge sort; a stable insertion sort gives the same order.
static inline void list_sort(void *priv, struct list_head *head, list_cmp_func_t cmp)
{
	struct list_head sorted, *e, *n, *pos;
	INIT_LIST_HEAD(&sorted);
	for (e = head->next; e != head; e = n) {
		n = e->next;
		list_del(e);
		for (pos = sorted.prev; pos != &sorted && cmp(priv, pos, e) > 0; pos = pos->prev)
			;
		__list_add(e, pos, pos->next);
	}
	INIT_LIST_HEAD(head);
	if (!list_empty(&sorted)) {
		head->next = sorted.next; head->prev = sorted.prev;
		sorted.next->prev = head; sorted.prev->next = head;
	}
}

// drm_dp_helper.h types the pasted inlines take (only the fields Linux's code reads here)
struct drm_dp_aux { const char *name; void *drm_dev; };
struct drm_dp_desc { u32 quirks; };
/* #839: E-DISP-VRR-FLOOR's call into the bridge (PanelPredict.c returns the scenario's floor) */
struct drm_connector;
int bsxe_kms_vrr_floor_hz(const struct drm_connector *connector);
