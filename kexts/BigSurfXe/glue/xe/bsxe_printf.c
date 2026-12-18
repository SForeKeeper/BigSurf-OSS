// SPDX-License-Identifier: MIT
/*
 * bsxe_vsnprintf: vsnprintf with Linux's %pV (struct va_format: a format and a va_list pointer) expanded.
 * XNU's vsnprintf/printf do not know %pV and print the va_format pointer followed by a literal "V", so every
 * drm_printer dump (__drm_printfn_info, __drm_printfn_err, __xe_gt_printfn_err/info: "%pV") was unreadable.
 * Used by bsxe_kmsg_dev/bsxe_kmsg_log
 * (glue/xe/bsxe_kmsg.c) and, through fork edit E-NMX-KMSG-PV, by NullMoth's device_printf (dev_info, dev_printk).
 *
 * A format without "%pV" goes to the platform vsnprintf unchanged. Otherwise the format is walked one conversion
 * at a time: literal text is copied, each conversion is handed to the platform snprintf with its one argument
 * (taken here with the promoted type its length modifier names), and %pV formats the inner format from a va_copy
 * of the inner va_list, BSXE_PV_DEPTH levels deep at most (drm_printf into a drm printer nests two). A conversion
 * it does not know (floating point, %n, XNU's %b/%D) ends the walk: the rest of the format is copied as text,
 * because the arguments can no longer be matched. Output is bounded by size, always NUL-terminated when size > 0;
 * the return value is the length the full output would have had, as vsnprintf's.
 *
 * Host test: tests/printk (built with -DBSXE_PRINTF_HOST against libc's snprintf).
 */
#ifdef BSXE_PRINTF_HOST
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
struct va_format {
	const char *fmt;
	va_list *va;
};
#else
#include <linux/kernel.h>
#include <linux/string.h>
#endif

#define BSXE_PV_DEPTH 3    /* nested %pV levels expanded; deeper ones print BSXE_PV_TOO_DEEP */
#define BSXE_PV_TOO_DEEP "(%pV too deep)"
#define BSXE_PV_SPEC 32    /* one conversion: '%', flags, width, precision, length, conversion */

int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

struct pv_out {
	char *p;           /* next byte to write; *p is kept NUL */
	size_t left;       /* bytes left at p, the NUL included; at least 1 */
	size_t total;      /* length of the untruncated output */
};

/* account for r bytes that a bounded write at o->p just produced (r = the untruncated length) */
static void pv_advance(struct pv_out *o, int r)
{
	size_t n;

	if (r <= 0)
		return;
	o->total += (size_t)r;
	n = (size_t)r < o->left - 1 ? (size_t)r : o->left - 1;
	o->p += n;
	o->left -= n;
}

static void pv_text(struct pv_out *o, const char *s, size_t len)
{
	size_t n = len < o->left - 1 ? len : o->left - 1;

	memcpy(o->p, s, n);
	o->p += n;
	o->left -= n;
	*o->p = '\0';
	o->total += len;
}

/* append a decimal int to a spec under construction; 0 when it does not fit (8 bytes stay free for '.', the
 * length modifier, the conversion and the NUL) */
static int pv_spec_int(char *spec, size_t *len, int v)
{
	int r = snprintf(spec + *len, BSXE_PV_SPEC - *len, "%d", v);

	if (r < 0 || *len + (size_t)r > BSXE_PV_SPEC - 8)
		return 0;
	*len += (size_t)r;
	return 1;
}

/* one conversion with one argument of type T, taken from ap here (never through a helper: a va_list passed by
 * value does not advance the caller's on every ABI) */
#define PV_ONE(T) do {                                                  \
	T pv_v = va_arg(ap, T);                                         \
	pv_advance(o, snprintf(o->p, o->left, spec, pv_v));             \
} while (0)

static void pv_walk(struct pv_out *o, const char *fmt, va_list ap, int depth)
{
	const char *f = fmt;
	const char *start;

	while (*f != '\0') {
		char spec[BSXE_PV_SPEC];
		size_t sl = 0;
		int lmod = 0;    /* 0 none, 'H' hh, 'h', 'l', 'L' ll/q, 'j', 'z', 't' */
		char c;

		start = f;
		while (*f != '\0' && *f != '%')
			f++;
		if (f != start)
			pv_text(o, start, (size_t)(f - start));
		if (*f == '\0')
			break;
		start = f++;    /* at '%' */
		if (*f == '%') {
			pv_text(o, "%", 1);
			f++;
			continue;
		}
		spec[sl++] = '%';
		while (*f == '-' || *f == '+' || *f == ' ' || *f == '#' || *f == '0') {
			if (sl < BSXE_PV_SPEC - 8)
				spec[sl++] = *f;
			f++;
		}
		if (*f == '*') {
			if (!pv_spec_int(spec, &sl, va_arg(ap, int)))
				goto stop;
			f++;
		} else {
			while (*f >= '0' && *f <= '9') {
				if (sl >= BSXE_PV_SPEC - 8)
					goto stop;
				spec[sl++] = *f++;
			}
		}
		if (*f == '.') {
			f++;
			if (*f == '*') {
				int prec = va_arg(ap, int);

				f++;
				if (prec >= 0) {   /* a negative precision is taken as if it were missing */
					spec[sl++] = '.';
					if (!pv_spec_int(spec, &sl, prec))
						goto stop;
				}
			} else {
				spec[sl++] = '.';
				while (*f >= '0' && *f <= '9') {
					if (sl >= BSXE_PV_SPEC - 8)
						goto stop;
					spec[sl++] = *f++;
				}
			}
		}
		switch (*f) {
		case 'h':
			lmod = 'h';
			spec[sl++] = *f++;
			if (*f == 'h') {
				lmod = 'H';
				spec[sl++] = *f++;
			}
			break;
		case 'l':
			lmod = 'l';
			spec[sl++] = *f++;
			if (*f == 'l') {
				lmod = 'L';
				spec[sl++] = *f++;
			}
			break;
		case 'q':
			lmod = 'L';
			spec[sl++] = 'l';
			spec[sl++] = 'l';
			f++;
			break;
		case 'j':
		case 'z':
		case 't':
			lmod = *f;
			spec[sl++] = *f++;
			break;
		default:
			break;
		}
		c = *f;
		spec[sl++] = c;
		spec[sl] = '\0';
		switch (c) {
		case 'd':
		case 'i':
		case 'o':
		case 'u':
		case 'x':
		case 'X':
			f++;
			switch (lmod) {
			case 'l': PV_ONE(long); break;
			case 'L': PV_ONE(long long); break;
			case 'j': PV_ONE(intmax_t); break;
			case 'z': PV_ONE(size_t); break;
			case 't': PV_ONE(ptrdiff_t); break;
			default: PV_ONE(int); break;    /* hh and h are promoted to int */
			}
			break;
		case 'c':
			if (lmod != 0)
				goto stop;
			f++;
			PV_ONE(int);
			break;
		case 's':
			if (lmod != 0)
				goto stop;
			f++;
			PV_ONE(const char *);
			break;
		case 'p':
			if (lmod != 0)
				goto stop;
			f++;
			if (*f == 'V' && sl == 2) {    /* plain %pV; no flags, width or precision */
				const struct va_format *vaf = va_arg(ap, const struct va_format *);

				f++;
				if (vaf == NULL || vaf->fmt == NULL || vaf->va == NULL) {
					pv_text(o, "(null)", 6);
				} else if (depth >= BSXE_PV_DEPTH) {
					pv_text(o, BSXE_PV_TOO_DEEP, sizeof(BSXE_PV_TOO_DEEP) - 1);
				} else {
					va_list inner;

					va_copy(inner, *vaf->va);
					pv_walk(o, vaf->fmt, inner, depth + 1);
					va_end(inner);
				}
			} else {
				/* other %p extensions print as before: the pointer, then the letters as text */
				PV_ONE(void *);
			}
			break;
		default:
			goto stop;
		}
	}
	return;
stop:
	/* unknown conversion: the remaining arguments cannot be matched, so the rest is text */
	pv_text(o, start, strlen(start));
}

#undef PV_ONE

static int pv_has_pv(const char *fmt)
{
	const char *f;

	for (f = fmt; (f = strchr(f, '%')) != NULL; f++) {
		if (f[1] == '%')
			f++;
		else if (f[1] == 'p' && f[2] == 'V')
			return 1;
	}
	return 0;
}

int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap)
{
	char scratch[1];
	struct pv_out o;
	va_list aq;

	if (fmt == NULL)
		fmt = "(null)";
	if (!pv_has_pv(fmt))
		return vsnprintf(buf, size, fmt, ap);
	if (buf == NULL || size == 0) {
		buf = scratch;
		size = 1;
	}
	o.p = buf;
	o.left = size;
	o.total = 0;
	*buf = '\0';
	va_copy(aq, ap);
	pv_walk(&o, fmt, aq, 0);
	va_end(aq);
	return o.total > (size_t)0x7fffffff ? 0x7fffffff : (int)o.total;
}
