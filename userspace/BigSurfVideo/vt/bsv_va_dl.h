// Runtime dlopen loader for libva and libva-drm inside libbsvenc_vt.dylib (#772).
// FFmpeg's static hwcontext_vaapi and vaapi_encode objects resolve their va* symbols
// against bsv_va_dl.c so libbsvenc_vt.dylib carries no Mach-O LC_LOAD_DYLIB outside
// macOS system frameworks and /usr/lib (matching BigSurfMetal's bundle check).
#pragma once

typedef void (*bsv_va_log_fn)(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

// Loads the VA-API runtime once for the process. `va_path` may name either a single
// .dylib (such as a host VA test double exporting both core VA and vaGetDisplayDRM)
// or a library directory containing libva.2.dylib and libva-drm.2.dylib (defaulting
// to /opt/bigsurf-va/lib when NULL or empty). Thread-safe; returns 0 on success or -1
// when a required library or entry point cannot be opened.
int bsv_va_load(const char *va_path, bsv_va_log_fn log);
