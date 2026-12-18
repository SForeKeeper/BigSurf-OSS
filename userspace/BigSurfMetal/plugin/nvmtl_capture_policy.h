#ifndef NVMTL_CAPTURE_POLICY_H
#define NVMTL_CAPTURE_POLICY_H
#include <stdint.h>
#include <stddef.h>

#define NVMTL_CAPTURE_TRACE_LINES 2500u
#define NVMTL_CAPTURE_TRACE_BYTES (2u * 1024u * 1024u)
#define NVMTL_CAPTURE_PIXEL_FILES 16u
#define NVMTL_CAPTURE_PIXEL_BYTES (16u * 1024u * 1024u)
#define NVMTL_CAPTURE_PIXEL_MAX (2u * 1024u * 1024u)
#define NVMTL_CAPTURE_DURATION_NS (60ull * 1000000000ull)

typedef struct {
    uint64_t started_ns;
    size_t trace_bytes, pixel_bytes;
    unsigned trace_lines, pixel_files;
    int selected, armed, exhausted;
} nvmtl_capture_policy;

static inline int nvmtl_capture_select(int is_settings, int is_icons, int settings_optin, int icons_optin) {
    return (is_settings && settings_optin) || (is_icons && icons_optin);
}
static inline void nvmtl_capture_arm(nvmtl_capture_policy *p) {
    p->started_ns = 0; p->trace_bytes = p->pixel_bytes = 0;
    p->trace_lines = p->pixel_files = 0; p->selected = 1; p->armed = 1; p->exhausted = 0;
}
static inline void nvmtl_capture_disarm(nvmtl_capture_policy *p) { p->armed = 0; }
static inline void nvmtl_capture_start(nvmtl_capture_policy *p, uint64_t now) {
    if (p->armed && !p->started_ns) p->started_ns = now ? now : 1;
}
static inline int nvmtl_capture_live(const nvmtl_capture_policy *p, uint64_t now) {
    return p->armed && p->selected && p->started_ns && now >= p->started_ns
        && now - p->started_ns < NVMTL_CAPTURE_DURATION_NS;
}
static inline int nvmtl_capture_trace(nvmtl_capture_policy *p, uint64_t now, size_t bytes) {
    if (!nvmtl_capture_live(p, now) || p->trace_lines >= NVMTL_CAPTURE_TRACE_LINES
        || bytes > NVMTL_CAPTURE_TRACE_BYTES - p->trace_bytes) return 0;
    p->trace_lines++; p->trace_bytes += bytes; return 1;
}
static inline int nvmtl_capture_pixel(nvmtl_capture_policy *p, uint64_t now, size_t bytes) {
    if (!nvmtl_capture_live(p, now) || !bytes || bytes > NVMTL_CAPTURE_PIXEL_MAX
        || p->pixel_files >= NVMTL_CAPTURE_PIXEL_FILES
        || bytes > NVMTL_CAPTURE_PIXEL_BYTES - p->pixel_bytes) return 0;
    p->pixel_files++; p->pixel_bytes += bytes; return 1;
}
#endif
