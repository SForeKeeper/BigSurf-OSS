// SPDX-License-Identifier: MIT
// #627: glue/display/bsxe_ext_modes.c, the hook intel_dp_get_modes calls after drm_edid_connector_add_modes (fork
// edit E-KMS-EXTRA-MODES), on a connector double whose probed list holds what Linux parsed from each sink's EDID.
// drm_modes.c's drm_mode_vrefresh, drm_mode_set_name, drm_mode_copy, drm_mode_duplicate and drm_mode_probed_add are
// cut in by tools/tests/test_xe_kms.py. Whether Linux's checks take the mode on one pipe without DSC is
// tools/tests/test_xe_dsc_predict.py (test_69hz_one_pipe).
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

#define EXPORT_SYMBOL(x)
#define EXPORT_SYMBOL_GPL(x)
#define GFP_KERNEL 0
#define WARN_ON(c) ((c) ? (fprintf(stderr, "WARN_ON %s\n", #c), abort(), 1) : 0)
#define check_mul_overflow(a, b, d) __builtin_mul_overflow(a, b, d)
#define DIV_ROUND_CLOSEST_ULL(x, d) ({ unsigned long long _d = (d); ((unsigned long long)(x) + _d / 2) / _d; })
static inline u64 mul_u32_u32(u32 a, u32 b) { return (u64)a * b; }

struct list_head { struct list_head *next, *prev; };
#define INIT_LIST_HEAD(l) ((l)->next = (l)->prev = (l))
static inline void list_add_tail(struct list_head *n, struct list_head *h)
{
	n->prev = h->prev; n->next = h; h->prev->next = n; h->prev = n;
}
#define container_of(p, t, m) ((t *)((char *)(p) - offsetof(t, m)))
#define list_entry(p, t, m) container_of(p, t, m)
#define list_for_each_entry(pos, head, member) \
	for (pos = list_entry((head)->next, __typeof__(*pos), member); &pos->member != (head); \
	     pos = list_entry(pos->member.next, __typeof__(*pos), member))

#define DRM_DISPLAY_MODE_LEN 32
#define DRM_MODE_FLAG_PHSYNC (1 << 0)
#define DRM_MODE_FLAG_NVSYNC (1 << 3)
#define DRM_MODE_FLAG_INTERLACE (1 << 4)
#define DRM_MODE_FLAG_DBLSCAN (1 << 5)
#define DRM_MODE_TYPE_PREFERRED (1 << 3)
#define DRM_MODE_TYPE_DRIVER (1 << 6)
#define DRM_MODE_CONNECTOR_DisplayPort 10
#define DRM_MODE_CONNECTOR_eDP 14

struct mutex { bool held; };
#define mutex_is_locked(m) ((m)->held)
struct drm_device { struct { struct mutex mutex; } mode_config; };
struct drm_display_mode {
	struct list_head head;
	char name[DRM_DISPLAY_MODE_LEN];
	int clock;		/* drm_modes.h: kHz, then u16 timings */
	u16 hdisplay, hsync_start, hsync_end, htotal, hskew;
	u16 vdisplay, vsync_start, vsync_end, vtotal, vscan;
	u32 flags, type;
	int crtc_clock;
};
struct drm_property_blob { size_t length; void *data; };
struct drm_monitor_range_info { u16 min_vfreq, max_vfreq; };
struct drm_display_info { struct drm_monitor_range_info monitor_range; };
struct drm_connector {
	struct drm_device *dev;
	int connector_type;
	struct list_head probed_modes;
	struct drm_property_blob *edid_blob_ptr;
	struct drm_display_info display_info;
};
static struct drm_display_mode *drm_mode_create(struct drm_device *dev)
{
	(void)dev;
	return calloc(1, sizeof(struct drm_display_mode));
}

// ACTUAL_MODES

// ACTUAL_EXT_MODES

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

// A mode as the EDID parser leaves it: clock in kHz, h/v active, front porch, sync, total; preferred or not.
static struct drm_display_mode mode_of(int clock, u16 h, u16 hfp, u16 hs, u16 ht, u16 v, u16 vfp, u16 vs, u16 vt,
				       bool preferred)
{
	return (struct drm_display_mode){
		.clock = clock, .hdisplay = h, .hsync_start = (u16)(h + hfp), .hsync_end = (u16)(h + hfp + hs), .htotal = ht,
		.vdisplay = v, .vsync_start = (u16)(v + vfp), .vsync_end = (u16)(v + vfp + vs), .vtotal = vt,
		.flags = DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC,
		.type = DRM_MODE_TYPE_DRIVER | (preferred ? DRM_MODE_TYPE_PREFERRED : 0),
	};
}

// The XDR's EDID modes as Linux parsed them on the Surface (drivers/Display/tests/EdidTests.hpp xdrModes, with the
// two 120 Hz DisplayID timings the bigsurf-ext-max-khz cap removed there).
static struct drm_display_mode xdr[16];
static int xdr_modes(void)
{
	int n = 0;

	xdr[n++] = mode_of(924140, 5120, 8, 32, 5200, 2880, 68, 8, 2962, true);
	xdr[n++] = mode_of(923220, 5120, 8, 32, 5200, 2880, 68, 8, 2962, true);
	xdr[n++] = mode_of(766480, 5120, 8, 32, 5200, 2880, 54, 8, 2948, true);
	xdr[n++] = mode_of(735320, 5120, 8, 32, 5200, 2880, 52, 8, 2946, true);
	xdr[n++] = mode_of(1902580, 5120, 8, 32, 5200, 2880, 155, 8, 3049, true);
	xdr[n++] = mode_of(1903240, 5120, 8, 32, 5200, 2880, 155, 8, 3049, true);
	xdr[n++] = mode_of(522610, 3840, 8, 32, 3920, 2160, 48, 8, 2222, true);
	xdr[n++] = mode_of(483290, 2560, 8, 32, 2640, 1440, 71, 8, 1525, true);
	xdr[n++] = mode_of(469180, 2560, 8, 32, 2640, 2880, 68, 8, 2962, false);
	xdr[n++] = mode_of(133320, 1920, 8, 32, 2000, 1080, 17, 8, 1111, false);
	return n;
}

struct sink {
	int type;
	u8 edid[128];
	size_t edid_bytes;
	u16 max_vfreq;
	struct drm_display_mode *modes;
	int n;
};
static struct drm_device dev = { .mode_config.mutex.held = true };
static struct drm_connector connector;
static struct drm_property_blob blob;

// intel_dp_get_modes on the sink: drm_edid_connector_add_modes put the EDID's modes on the probed list, then the hook.
static int get_modes(const struct sink *s)
{
	memset(&connector, 0, sizeof(connector));
	connector.dev = &dev;
	connector.connector_type = s->type;
	INIT_LIST_HEAD(&connector.probed_modes);
	blob = (struct drm_property_blob){ s->edid_bytes, (void *)s->edid };
	connector.edid_blob_ptr = s->edid_bytes ? &blob : NULL;
	connector.display_info.monitor_range.max_vfreq = s->max_vfreq;
	for (int i = 0; i < s->n; i++)
		list_add_tail(&s->modes[i].head, &connector.probed_modes);
	return bsxe_kms_dp_extra_modes(&connector);
}

static int count_at(int hz)
{
	struct drm_display_mode *m;
	int n = 0;

	list_for_each_entry(m, &connector.probed_modes, head)
		n += drm_mode_vrefresh(m) == hz;
	return n;
}

static struct drm_display_mode *last_mode(void)
{
	return list_entry(connector.probed_modes.prev, struct drm_display_mode, head);
}

int main(void)
{
	struct sink s = { .type = DRM_MODE_CONNECTOR_DisplayPort, .edid_bytes = 128, .max_vfreq = 120, .modes = xdr };
	struct drm_display_mode *m;

	s.edid[8] = 0x06; s.edid[9] = 0x10;	/* APP */

	// The XDR (range 47-120 Hz): two modes more after the EDID's, not preferred: the prepared 69 Hz timing, then
	// #595's 118.89 Hz on the 120.042 Hz timing (htotal 5200, vtotal 3049) with the clock lowered.
	s.n = xdr_modes();
	CHECK(get_modes(&s) == 2);
	m = last_mode();
	CHECK(m->clock == 1884977 && m->hdisplay == 5120 && m->hsync_start == 5128 && m->hsync_end == 5160 &&
	      m->htotal == 5200);
	CHECK(m->vdisplay == 2880 && m->vsync_start == 3035 && m->vsync_end == 3043 && m->vtotal == 3049);
	CHECK(m->flags == (DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC) && m->type == DRM_MODE_TYPE_DRIVER);
	CHECK(!strcmp(m->name, "5120x2880") && drm_mode_vrefresh(m) == 119 && count_at(119) == 1);
	// the refresh the bridge reports (bsxe_kms_mode_out) and its 16.16 form, under CoreDisplay's 0x770001
	{
		u64 px = (u64)m->htotal * m->vtotal, mhz = ((u64)m->clock * 1000000ull + px / 2) / px;
		CHECK(mhz == 118890 && ((mhz << 16) / 1000) == 0x76e3d7 && ((mhz << 16) / 1000) < 0x770001);
	}
	CHECK(xdr[4].clock == 1902580 && xdr[5].clock == 1903240 && count_at(120) == 3);	/* the EDID's 120 Hz modes stay */
	connector.probed_modes.prev = m->head.prev; m->head.prev->next = &connector.probed_modes;
	free(m);
	m = last_mode();
	CHECK(m != &xdr[s.n - 1]);
	CHECK(m->clock == 1067430 && m->hdisplay == 5120 && m->hsync_start == 5128 && m->hsync_end == 5160 &&
	      m->htotal == 5200);
	CHECK(m->vdisplay == 2880 && m->vsync_start == 2961 && m->vsync_end == 2969 && m->vtotal == 2975);
	CHECK(m->flags == (DRM_MODE_FLAG_PHSYNC | DRM_MODE_FLAG_NVSYNC) && m->type == DRM_MODE_TYPE_DRIVER);
	CHECK(!strcmp(m->name, "5120x2880") && drm_mode_vrefresh(m) == 69 && count_at(69) == 1);
	free(m);

	// The sink already lists 5K at 69 Hz: nothing added.
	s.n = xdr_modes();
	xdr[s.n] = mode_of(1067430, 5120, 8, 32, 5200, 2880, 81, 8, 2975, false);
	s.n++;
	CHECK(get_modes(&s) == 1 && count_at(69) == 1 && count_at(119) == 1);
	free(last_mode());

	// The sink lists 5K at 119 Hz itself: only the 69 Hz mode is added.
	s.n = xdr_modes();
	xdr[s.n++] = mode_of(1886700, 5120, 8, 32, 5200, 2880, 155, 8, 3049, false);
	CHECK(get_modes(&s) == 1 && count_at(119) == 1 && drm_mode_vrefresh(last_mode()) == 69);
	free(last_mode());

	// A range that stops at 118 Hz: no 118.89 Hz mode.
	s.n = xdr_modes(); s.max_vfreq = 118;
	CHECK(get_modes(&s) == 1 && count_at(119) == 0);
	free(last_mode());
	s.max_vfreq = 120;

	// The Studio Display: Apple, 5K60, range up to 60 Hz.
	s.n = 1;
	xdr[0] = mode_of(924140, 5120, 8, 32, 5200, 2880, 68, 8, 2962, true);
	s.max_vfreq = 60;
	CHECK(get_modes(&s) == 0 && count_at(69) == 0);

	// A 5K sink that is not Apple's (the SKG H27P3 on slot 2), even with a range past 69 Hz.
	s.max_vfreq = 75;
	s.edid[8] = 0x4c; s.edid[9] = 0x2d;
	CHECK(get_modes(&s) == 0);

	// The XDR whose EDID read failed (Linux lists the fallback modes, no blob) and the XDR's EDID on the panel's eDP.
	s.edid[8] = 0x06; s.edid[9] = 0x10; s.max_vfreq = 120; s.n = xdr_modes();
	s.edid_bytes = 0;
	CHECK(get_modes(&s) == 0);
	s.edid_bytes = 128; s.type = DRM_MODE_CONNECTOR_eDP;
	CHECK(get_modes(&s) == 0);
	// Without its 5K60 timing (an XDR EDID listing only 120 Hz at 5K) there is no 69 Hz template; the 118.89 Hz
	// mode still comes from the higher-clock 120 Hz timing.
	s.type = DRM_MODE_CONNECTOR_DisplayPort; s.n = xdr_modes(); s.modes = &xdr[4]; s.n = 2;
	CHECK(get_modes(&s) == 1 && count_at(69) == 0 && count_at(119) == 1 && last_mode()->clock == 1884977);
	free(last_mode());
	// Without a 5K 120 Hz timing (the Studio Display's list up to 60 Hz but a wider range) only 69 Hz.
	s.modes = xdr; s.n = 4; s.max_vfreq = 120;
	CHECK(get_modes(&s) == 1 && count_at(69) == 1 && count_at(119) == 0);
	free(last_mode());

	if (failures)
		return 1;
	printf("ext modes PASS\n");
	return 0;
}
