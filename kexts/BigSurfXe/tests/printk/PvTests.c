// SPDX-License-Identifier: MIT
/*
 * Host test of glue/xe/bsxe_printf.c (bsxe_vsnprintf: vsnprintf with Linux's %pV expanded), built against libc's
 * snprintf with -DBSXE_PRINTF_HOST. Prints {"PASS": n, "FAIL": m} for tools/test-gpu-xe.py host.
 */
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

struct va_format {
	const char *fmt;
	va_list *va;
};

int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

static int pass, fail;

static void expect(const char *what, const char *got, int got_len, const char *want, int want_len)
{
	if (strcmp(got, want) == 0 && got_len == want_len) {
		pass++;
		return;
	}
	fail++;
	fprintf(stderr, "FAIL %s: got \"%s\" (%d), want \"%s\" (%d)\n", what, got, got_len, want, want_len);
}

static int fmt_into(char *buf, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = bsxe_vsnprintf(buf, n, fmt, ap);
	va_end(ap);
	return r;
}

/* the reference: libc vsnprintf on the same arguments */
static int ref_into(char *buf, size_t n, const char *fmt, ...)
{
	va_list ap;
	int r;

	va_start(ap, fmt);
	r = vsnprintf(buf, n, fmt, ap);
	va_end(ap);
	return r;
}

/* a drm_printer callback's shape: wrap the caller's arguments in a va_format and print "<prefix>%pV" */
static int pv_into(char *buf, size_t n, const char *outer, const char *fmt, ...)
{
	struct va_format vaf;
	va_list ap;
	int r;

	va_start(ap, fmt);
	vaf.fmt = fmt;
	vaf.va = &ap;
	r = fmt_into(buf, n, outer, 7, &vaf, "tail");
	va_end(ap);
	return r;
}

/* drm_printf into a printer whose printfn prints "%pV" again (xe_gt_printk.h: drm_printf(&dbg, "GT%u: %pV", id,
 * vaf) -> __drm_printfn_info -> dev_info("[drm] %pV")): two levels */
static int level1(char *buf, size_t n, const char *fmt, ...)
{
	struct va_format vaf;
	va_list ap;
	int r;

	va_start(ap, fmt);
	vaf.fmt = fmt;
	vaf.va = &ap;
	r = fmt_into(buf, n, "[drm] %pV", &vaf);
	va_end(ap);
	return r;
}

static int level2(char *buf, size_t n, const char *fmt, ...)
{
	struct va_format vaf;
	va_list ap;
	int r;

	va_start(ap, fmt);
	vaf.fmt = fmt;
	vaf.va = &ap;
	r = level1(buf, n, "GT%u: %pV|%d", 3u, &vaf, 42);
	va_end(ap);
	return r;
}

/* levels + 1 nested va_formats around the leaf "x=%d" */
static int deep(char *buf, size_t n, int levels, const char *fmt, ...)
{
	struct va_format vaf;
	va_list ap;
	int r;

	va_start(ap, fmt);
	vaf.fmt = fmt;
	vaf.va = &ap;
	if (levels == 0)
		r = fmt_into(buf, n, "%pV", &vaf);
	else
		r = deep(buf, n, levels - 1, "%pV", &vaf);
	va_end(ap);
	return r;
}

/* the same va_format printed twice: each use takes a va_copy, the inner va_list is not consumed */
static int twice(char *buf, size_t n, const char *fmt, ...)
{
	struct va_format vaf;
	va_list ap;
	int r;

	va_start(ap, fmt);
	vaf.fmt = fmt;
	vaf.va = &ap;
	r = fmt_into(buf, n, "%pV/%pV", &vaf, &vaf);
	va_end(ap);
	return r;
}

int main(void)
{
	char got[256], want[256];
	int g, w;
	int x = 0;

	/* 1. no %pV: identical to vsnprintf */
	g = fmt_into(got, sizeof(got), "%5.2s|%-4d|%llx|%zu|%%|%p", "abc", 9, 0x1234567890ULL, (size_t)77, (void *)&x);
	w = ref_into(want, sizeof(want), "%5.2s|%-4d|%llx|%zu|%%|%p", "abc", 9, 0x1234567890ULL, (size_t)77, (void *)&x);
	expect("plain", got, g, want, w);
	g = fmt_into(got, 4, "abcdef%d", 1);
	w = ref_into(want, 4, "abcdef%d", 1);
	expect("plain-truncated", got, g, want, w);

	/* 2. the selftest's case (glue/selftest/bsxe_st_async.c printk-pe); pv_into passes 7, &vaf, "tail" */
	g = pv_into(got, sizeof(got), "%d<%pV>", "x=%d", 7);
	expect("simple", got, g, "7<x=7>", 6);

	/* 3. arguments after %pV stay matched */
	g = pv_into(got, sizeof(got), "a=%d %pV %s", "b=%s c=%lu", "xyz", 9UL);
	expect("after", got, g, "a=7 b=xyz c=9 tail", 18);

	/* 4. every supported conversion around %pV (a NULL va_format prints "(null)"), against vsnprintf */
	g = fmt_into(got, sizeof(got), "%*d|%.*s|%hhx|%hd|%jd|%td|%c|%ps %pV|%#o|%*d|%.*s|%lld|%lu",
		     6, -12, 2, "hello", 0x1ff, (short)-3, (intmax_t)-9, (ptrdiff_t)11, 'z', (void *)&x,
		     (struct va_format *)NULL, 8, -4, 1, -1, "neg", -5LL, 123456789012UL);
	w = ref_into(want, sizeof(want), "%*d|%.*s|%hhx|%hd|%jd|%td|%c|%ps %s|%#o|%*d|%.*s|%lld|%lu",
		     6, -12, 2, "hello", 0x1ff, (short)-3, (intmax_t)-9, (ptrdiff_t)11, 'z', (void *)&x, "(null)",
		     8, -4, 1, -1, "neg", -5LL, 123456789012UL);
	expect("conversions", got, g, want, w);
	g = pv_into(got, sizeof(got), "%d [%pV] %s", "%08x %-3c%+d %qd", 0xbeefu, 'q', 5, -7LL);
	w = ref_into(want, sizeof(want), "%d [%08x %-3c%+d %lld] %s", 7, 0xbeefu, 'q', 5, -7LL, "tail");
	expect("conversions-inner", got, g, want, w);

	/* 5. truncation: bounded, NUL-terminated, full length returned; size 0 writes nothing */
	g = pv_into(got, 8, "%d<%pV>", "abcdefghij");
	expect("truncated", got, g, "7<abcde", 13);
	g = pv_into(got, 1, "%d<%pV>", "abcdefghij");
	expect("size-1", got, g, "", 13);
	strcpy(got, "untouched");
	g = pv_into(got, 0, "%d<%pV>", "abcdefghij");
	expect("size-0", got, g, "untouched", 13);
	g = pv_into(NULL, 0, "%d<%pV>", "abcdefghij");
	expect("null-buf", "", g, "", 13);
	g = pv_into(got, 12, "%d<%pV>%s", "%s", "0123456789abcdef");
	expect("truncated-inner-arg", got, g, "7<012345678", 23);

	/* 6. two nested levels (drm_printf into a drm printer) */
	g = level2(got, sizeof(got), "x=%d s=%s", 5, "abc");
	expect("nested", got, g, "[drm] GT3: x=5 s=abc|42", 23);

	/* 7. bounded depth */
	g = deep(got, sizeof(got), 2, "x=%d", 1);
	expect("depth-3", got, g, "x=1", 3);
	g = deep(got, sizeof(got), 3, "x=%d", 1);
	expect("depth-4", got, g, "(%pV too deep)", 14);
	g = deep(got, sizeof(got), 50, "x=%d", 1);
	expect("depth-51", got, g, "(%pV too deep)", 14);

	/* 8. a va_format used twice */
	g = twice(got, sizeof(got), "n=%d", 4);
	expect("twice", got, g, "n=4/n=4", 7);

	/* 9. %% and literal text around %pV; %ps keeps the pointer-then-letter output */
	g = pv_into(got, sizeof(got), "%d 100%% %pV%%", "ok");
	expect("percent", got, g, "7 100% ok%", 10);
	g = fmt_into(got, sizeof(got), "%ps %pV", (void *)&x, (struct va_format *)NULL);
	w = ref_into(want, sizeof(want), "%ps (null)", (void *)&x);
	expect("other-p-ext", got, g, want, w);

	/* 10. an unknown conversion ends the walk; the rest is copied as text */
	g = pv_into(got, sizeof(got), "%d %pV %f %d", "in");
	expect("unknown", got, g, "7 in %f %d", 10);
	g = pv_into(got, sizeof(got), "%d %pV", "%d %n %d", 3);
	expect("unknown-inner", got, g, "7 3 %n %d", 9);

	/* 11. a %pV with a flag or width is not Linux's %pV: printed as %p then "V" */
	g = fmt_into(got, sizeof(got), "%-4pV|%d", (void *)&x, 2);
	w = ref_into(want, sizeof(want), "%-4pV|%d", (void *)&x, 2);
	expect("flagged-p", got, g, want, w);

	printf("{\"PASS\": %d, \"FAIL\": %d}\n", pass, fail);
	return fail != 0;
}
