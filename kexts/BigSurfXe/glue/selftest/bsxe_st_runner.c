/* SPDX-License-Identifier: MIT */
/*
 * Stage-1 self-test runner: the case table, result records and the v1 pair strings (bsxe_selftest.h).
 * Freestanding C: no LinuxKPI and no libc, so the same file builds in the kext and in the host harness.
 */
#include "bsxe_st_case.h"

struct bsxe_st_entry {
	bsxe_st_fn fn;                 /* NULL: a device-only case in a host build */
	const char *name;
	const char *cls;
	int required;
	int where;
};

#define BSXE_ST_ENTRY(sym, name, cls, req, where) { sym, name, cls, req, where },
#ifdef BSXE_ST_HOST
#define BSXE_ST_ENTRY_DEV(sym, name, cls, req, where) { 0, name, cls, req, where },
#else
#define BSXE_ST_ENTRY_DEV BSXE_ST_ENTRY
#endif

static const struct bsxe_st_entry bsxe_st_table[] = {
	BSXE_ST_CASES_SHARED(BSXE_ST_ENTRY)
	BSXE_ST_CASES_DEVICE(BSXE_ST_ENTRY_DEV)
};
#undef BSXE_ST_ENTRY
#undef BSXE_ST_ENTRY_DEV

#define BSXE_ST_COUNT (sizeof(bsxe_st_table) / sizeof(bsxe_st_table[0]))
_Static_assert(BSXE_ST_COUNT <= BSXE_ST_MAX, "case table exceeds BSXE_ST_MAX");

/* ---- small string helpers (no libc) ----------------------------------------------------------------------- */

static unsigned st_strlen(const char *s)
{
	unsigned n = 0;

	while (s[n] != '\0')
		n++;
	return n;
}

/* Appends s to buf[*len..cap); returns 0, or -1 (buf unchanged past *len) when it does not fit with the NUL. */
static int st_append(char *buf, unsigned cap, unsigned *len, const char *s)
{
	unsigned n = st_strlen(s);

	if (*len + n + 1 > cap)
		return -1;
	for (unsigned i = 0; i < n; i++)
		buf[*len + i] = s[i];
	*len += n;
	buf[*len] = '\0';
	return 0;
}

static void st_u64(char *out, unsigned long long v, unsigned base)
{
	char tmp[24];
	unsigned n = 0;

	do {
		unsigned d = (unsigned)(v % base);
		tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= base;
	} while (v != 0);
	for (unsigned i = 0; i < n; i++)
		out[i] = tmp[n - 1 - i];
	out[n] = '\0';
}

static void st_i64(char *out, long long v)
{
	if (v < 0) {
		out[0] = '-';
		st_u64(out + 1, 0ULL - (unsigned long long)v, 10);
	} else {
		st_u64(out, (unsigned long long)v, 10);
	}
}

static int st_key_ok(const char *k)
{
	unsigned n = st_strlen(k);

	if (n == 0 || n > 32 || k[0] < 'a' || k[0] > 'z')
		return 0;
	for (unsigned i = 1; i < n; i++) {
		char c = k[i];
		if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.' || c == '-'))
			return 0;
	}
	return 1;
}

static char st_value_char(char c)
{
	if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' || c == '.' ||
	    c == ':' || c == '/' || c == '+' || c == '-')
		return c;
	return '_';
}

/* ---- notes -------------------------------------------------------------------------------------------------- */

static void st_note_raw(struct bsxe_st_ctx *ctx, const char *key, const char *value)
{
	char *d = ctx->rec->detail;
	unsigned len = ctx->dlen;
	unsigned klen = st_strlen(key), vlen = st_strlen(value);
	unsigned need = (len ? 1 : 0) + klen + 1 + (vlen ? vlen : 1);

	if (!st_key_ok(key) || len + need + 1 > BSXE_ST_DETAIL_MAX) {
		ctx->overflow = 1;
		return;
	}
	if (len)
		d[len++] = ' ';
	for (unsigned i = 0; i < klen; i++)
		d[len++] = key[i];
	d[len++] = '=';
	if (vlen == 0)
		d[len++] = '_';
	for (unsigned i = 0; i < vlen; i++)
		d[len++] = st_value_char(value[i]);
	d[len] = '\0';
	ctx->dlen = len;
}

void bsxe_st_note_int(struct bsxe_st_ctx *ctx, const char *key, long long value)
{
	char v[24];

	st_i64(v, value);
	st_note_raw(ctx, key, v);
}

void bsxe_st_note_hex(struct bsxe_st_ctx *ctx, const char *key, unsigned long long value)
{
	char v[24];

	v[0] = '0';
	v[1] = 'x';
	st_u64(v + 2, value, 16);
	st_note_raw(ctx, key, v);
}

void bsxe_st_note_str(struct bsxe_st_ctx *ctx, const char *key, const char *value)
{
	st_note_raw(ctx, key, value ? value : "null");
}

unsigned bsxe_st_ms_between(unsigned long long a, unsigned long long b)
{
	return b > a ? (unsigned)((b - a) / 1000000ULL) : 0;
}

int bsxe_st_spin_until(const volatile int *flag, int want, unsigned timeout_ms)
{
	unsigned long long end = bsxe_port_now_ns() + (unsigned long long)timeout_ms * 1000000ULL;

	while (bsxe_st_load(flag) != want) {
		if (bsxe_port_now_ns() > end)
			return -1;
		bsxe_port_relax();
	}
	return 0;
}

int bsxe_st_poll_until(const volatile int *flag, int want, unsigned timeout_ms)
{
	unsigned long long end = bsxe_port_now_ns() + (unsigned long long)timeout_ms * 1000000ULL;

	while (bsxe_st_load(flag) != want) {
		if (bsxe_port_now_ns() > end)
			return -1;
		bsxe_port_sleep_ms(1);
	}
	return 0;
}

/* ---- records -------------------------------------------------------------------------------------------------- */

int bsxe_st_format_pairs(const struct bsxe_st_record *r, char *buf, unsigned len)
{
	char num[24];
	unsigned n = 0;

	if (len == 0)
		return -1;
	buf[0] = '\0';
	st_u64(num, r->elapsed_ms, 10);
	if (st_append(buf, len, &n, "test=") || st_append(buf, len, &n, r->name) ||
	    st_append(buf, len, &n, " class=") || st_append(buf, len, &n, r->cls) ||
	    st_append(buf, len, &n, r->required ? " req=1 ms=" : " req=0 ms=") || st_append(buf, len, &n, num))
		return -1;
	if (r->detail[0] != '\0' && (st_append(buf, len, &n, " ") || st_append(buf, len, &n, r->detail)))
		return -1;
	return (int)n;
}

int bsxe_st_registry_key(const struct bsxe_st_record *r, char *buf, unsigned len)
{
	unsigned n = 0;

	if (len == 0)
		return -1;
	buf[0] = '\0';
	if (st_append(buf, len, &n, "st.") || st_append(buf, len, &n, r->name))
		return -1;
	return (int)n;
}

static void st_fill(struct bsxe_st_record *r, const struct bsxe_st_entry *e)
{
	r->name = e->name;
	r->cls = e->cls;
	r->rc = 0;
	r->required = e->required;
	r->where = e->where;
	r->elapsed_ms = 0;
	r->detail[0] = '\0';
}

unsigned bsxe_selftest_inventory(struct bsxe_st_record *out, unsigned cap)
{
	unsigned n = 0;

	for (unsigned i = 0; i < BSXE_ST_COUNT && n < cap; i++)
		st_fill(&out[n++], &bsxe_st_table[i]);
	return n;
}

int bsxe_selftest_run(const struct bsxe_st_env *env, struct bsxe_st_report *report)
{
	static const struct bsxe_st_env none;
	int first_failed = -1;

	report->n = report->passed = report->failed = report->skipped = 0;
	for (unsigned i = 0; i < BSXE_ST_COUNT; i++) {
		const struct bsxe_st_entry *e = &bsxe_st_table[i];
		struct bsxe_st_record *r = &report->rec[report->n++];
		struct bsxe_st_ctx ctx = { r, env ? env : &none, 0, 0 };
		char pairs[BSXE_ST_PAIRS_MAX];
		unsigned long long t0;

		st_fill(r, e);
		t0 = bsxe_port_now_ns();
		if (e->fn == 0) {
			r->rc = BSXE_ST_SKIP;
			bsxe_st_note_str(&ctx, "why", "device-only");
		} else {
			r->rc = e->fn(&ctx);
		}
		r->elapsed_ms = bsxe_st_ms_between(t0, bsxe_port_now_ns());
		if (ctx.overflow) {
			/* Keep the line valid: the detail is cut at the last note that fit. */
			ctx.overflow = 0;
			bsxe_st_note_int(&ctx, "detail-cut", 1);
		}
		if (r->rc > 0) {
			r->rc = BSXE_ST_PASS;
			report->passed++;
		} else if (r->rc == 0) {
			report->skipped++;
		} else {
			report->failed++;
			if (r->required && first_failed < 0)
				first_failed = (int)i;
		}
		if (bsxe_st_format_pairs(r, pairs, sizeof(pairs)) < 0) {
			/* Cannot happen with the table's names; emit the bare identity rather than nothing. */
			unsigned n = 0;
			pairs[0] = '\0';
			(void)st_append(pairs, sizeof(pairs), &n, "test=");
			(void)st_append(pairs, sizeof(pairs), &n, r->name);
		}
		bsxe_port_emit(r->rc, pairs);
	}
	report->stage_rc = first_failed < 0 ? 1 : -(BSXE_ST_STAGE_FAIL_BASE + first_failed);
	return report->stage_rc;
}
