/* SPDX-License-Identifier: MIT */
/*
 * GPU busy time for macOS's readers (#1050): the arithmetic and the two records shared by its producers and consumers.
 *
 * xe counts each DRM file's run time per engine class in ticks of the GT's reference clock (xef->run_ticks, from the
 * context image's CTX_TIMESTAMP; glue/xnu/uapi/bsxe_clients.c brings them up to date). A reading is that time in
 * nanoseconds per engine class, with the class's engine count. macOS's readers want nanoseconds per client and one
 * percentage for the device:
 *   - SafeEjectGPU.framework (25G241), which Activity Monitor calls: -[SafeEjectGPUSession apps] sums the
 *     "accumulatedGPUTime" numbers of the accelerator's IOAccelSubmitter2 children per process, and
 *     -[SafeEjectGPUSession getPercentUtilization] reads PerformanceStatistics "Device Utilization %";
 *   - kexts/BigSurfAccel publishes both (src/Statistics.cpp, src/DrmClient.cpp) from the numbers below.
 *
 * Path of one reading: a registry read of the property -> BigSurfAccel -> "bsxeClientBusy" on the DRM nub
 * (BigSurfXeDrmNub.cpp) -> a uAPI gate entry (bsxe_devfs.cpp bsxe_uapi_client_busy) -> bsxe_clients.c. Nothing
 * runs unless a property is read.
 *
 * Plain C with <stdint.h> types: the kernel's C and C++ units, BigSurfAccel and the host tests include it. The ioctl
 * part is C only and needs _IOR.
 */
#ifndef BSXE_BUSY_H
#define BSXE_BUSY_H

#include <stdint.h>

/* xe's engine classes, in enum xe_engine_class order: render, video decode, video enhance, copy, other, compute.
 * bsxe_clients.c asserts the count against XE_ENGINE_CLASS_MAX. */
#define BSXE_BUSY_CLASSES 6

/* One reading: run time and capacity per engine class, the two numbers xe's fdinfo gives a top-like reader
 * (drm-cycles-<class> and drm-engine-capacity-<class>, xe_drm_client.c show_run_ticks). */
struct bsxe_busy_reading {
	uint64_t ns[BSXE_BUSY_CLASSES];		/* run time on the class's engines, nanoseconds */
	uint32_t engines[BSXE_BUSY_CLASSES];	/* engines of the class that userspace can use, every GT added
						 * (gt->user_engines.instances_per_class); 0: the device has none */
};

/* Every class added: one client's GPU time, which is what a per-process GPU-time column means. */
static inline uint64_t bsxe_busy_reading_total(const struct bsxe_busy_reading *r)
{
	uint64_t total = 0;
	unsigned int c;

	for (c = 0; c < BSXE_BUSY_CLASSES; c++)
		total += r->ns[c];
	return total;
}

/* "bsxeClientBusy": callPlatformFunction a = struct BsxeClientBusy *. kIOReturnSuccess whenever the record's
 * version is known; the reading's own result is err. */
#define BSXE_CLIENT_BUSY_VERSION 1u
#define BSXE_CLIENT_BUSY_DEVICE (-1)
struct BsxeClientBusy {
	uint32_t version;	/* in: BSXE_CLIENT_BUSY_VERSION */
	int32_t minor;		/* in: one open's minor (bsxeDrmOpen), or BSXE_CLIENT_BUSY_DEVICE for the sum over every
				 * file the device has had, closed ones included */
	int32_t err;		/* out: 0, or an XNU errno (ENXIO while the uAPI window is not open, ECANCELED wedged) */
	uint32_t pad;		/* keeps reading at the same offset for the C and C++ users; not read */
	struct bsxe_busy_reading reading;	/* out; unchanged when err != 0 */
};

/* run ticks of a clock of clock_hz ticks per second, as nanoseconds, rounded down. Whole seconds and the remainder
 * convert apart: run * 1e9 in one step overflows 64 bits after 2^64 / 1e9 ticks, 16 minutes of a 19.2 MHz clock.
 * clock_hz 0 (no GT exposes the class) gives 0. The names are not `ticks` and `hz`: the kernel's FreeBSD
 * compatibility headers define both as macros (sys/kernel.h, bsxe_build_compat.h). */
static inline uint64_t bsxe_busy_ticks_to_ns(uint64_t run, uint32_t clock_hz)
{
	if (!clock_hz)
		return 0;
	return run / clock_hz * 1000000000ull + run % clock_hz * 1000000000ull / clock_hz;
}

/*
 * The device's busy share between two readings, in whole percent from 0 to 100, the range in which
 * AppleIntelICLGraphics publishes "Device Utilization %" (IGAccelStatistics::writePerformanceStats, 25G241).
 *
 * Each engine class has its own share: its busy time since the previous reading over the time its engines had,
 * which is the time that passed times the class's engine count. That is the share Linux's readers show per class
 * (gputop over fdinfo: cycles of the class over total cycles times drm-engine-capacity). macOS has one number for
 * the device, and it is the busiest class's share. Not the classes added: with video decode at 50 % beside
 * compositing at 60 % the sum reads 100, and the device is 60 % busy.
 *
 * at_ns and busy_ns are the previous reading: a monotonic clock and the device's busy sums at that moment. The
 * writer serializes its readings; nothing here locks.
 */
struct bsxe_busy_window {
	uint64_t at_ns;
	uint64_t busy_ns[BSXE_BUSY_CLASSES];
	uint32_t percent;	/* the last result, repeated while a new reading is not due */
	uint32_t primed;	/* 0 until the first reading: one reading alone has no interval */
};

/* Readings closer together than this repeat the last percentage and do not walk xe's files again: several readers
 * (Activity Monitor, Ace, ioreg) share one window, and an interval this short holds a handful of frames at most. */
#define BSXE_BUSY_MIN_WINDOW_NS 100000000ull

/* How long a window stays open over a busy sum below its start. A sum dips when a client exits: its file leaves
 * the device's list at close and joins the gone sum when its last queue is destroyed, which waits for the GuC's
 * answers (milliseconds), and in between the file's whole run time is missing (bsxe_clients.c bsxe_clients_busy).
 * Closing the window on the dip would report the exited client's lifetime as busy time of the next window. A dip
 * that lasts this long is not that, and the window restarts from the lower sum. */
#define BSXE_BUSY_DIP_HOLD_NS 10000000000ull

static inline int bsxe_busy_window_due(const struct bsxe_busy_window *w, uint64_t now_ns)
{
	return !w->primed || now_ns - w->at_ns >= BSXE_BUSY_MIN_WINDOW_NS;
}

/* Ends the window at now_ns with the device's reading r, starts the next one there and returns the percentage. A
 * class's busy sum below the window's start leaves the window open and repeats the last percentage, so that the
 * reading after the dip covers both intervals; after BSXE_BUSY_DIP_HOLD_NS the window restarts there, and a class
 * that is below its start counts as idle. */
static inline uint32_t bsxe_busy_window_close(struct bsxe_busy_window *w, uint64_t now_ns,
					      const struct bsxe_busy_reading *r)
{
	uint32_t percent = 0;
	unsigned int c;

	if (w->primed && now_ns - w->at_ns < BSXE_BUSY_DIP_HOLD_NS)
		for (c = 0; c < BSXE_BUSY_CLASSES; c++)
			if (r->ns[c] < w->busy_ns[c])
				return w->percent;
	if (w->primed && now_ns > w->at_ns) {
		const uint64_t wall = now_ns - w->at_ns;

		for (c = 0; c < BSXE_BUSY_CLASSES; c++) {
			uint64_t busy, capacity;
			uint32_t share;

			if (!r->engines[c] || r->ns[c] <= w->busy_ns[c])
				continue;
			busy = r->ns[c] - w->busy_ns[c];
			capacity = wall * r->engines[c];
			/* A context's time arrives when it is switched out (xe 6.14 reads the saved image only),
			 * so a window can receive more busy time than its engines had. busy < capacity below, so
			 * busy * 100 fits while wall * engines is under 2^64 / 100 ns, 5.8 years of one engine. */
			share = busy >= capacity ? 100u : (uint32_t)(busy * 100u / capacity);
			if (share > percent)
				percent = share;
		}
	}
	w->at_ns = now_ns;
	for (c = 0; c < BSXE_BUSY_CLASSES; c++)
		w->busy_ns[c] = r->ns[c];
	w->percent = percent;
	w->primed = 1;
	return percent;
}

#ifdef __cplusplus
extern "C" {
#endif
/* "bsxeClientBusy" as one uAPI gate entry (bsxe_devfs.cpp): minor and *reading as in struct BsxeClientBusy. 0, or
 * an XNU errno with *reading untouched: the gate's (ENXIO window not open, EINTR a signal while the device is
 * suspended), EBADF no such open, or bsxe_clients_busy's. Any thread that may sleep; takes no lock of the
 * caller's. */
int bsxe_uapi_client_busy(int minor, struct bsxe_busy_reading *reading);
#ifdef __cplusplus
}
#endif

#ifndef __cplusplus
/* One DRM file's own busy time, answered by the node (fork edit E-1050-BUSY, bsxe_clients.c bsxe_client_busy):
 * the node's ioctl entry is the one place that maps an open's minor to its drm_file. Kernel callers only:
 * bsxe_clients_busy hands it straight to the node (nmx_cdev_ioctl), and the uAPI filter's allowlist
 * (glue/core/UapiFilter.cpp) does not hold it, so a process that issues it gets ENOTTY. 0x4a follows
 * BSXE_DRM_IOCTL_TDR_CRUMB (bsxe_tdr_crumb.h). */
struct bsxe_client_busy {
	uint64_t ns[BSXE_BUSY_CLASSES];		/* out: the file's run time per engine class */
};
#define BSXE_DRM_IOCTL_CLIENT_BUSY _IOR('N', 0x4a, struct bsxe_client_busy)

struct drm_file;
int bsxe_client_busy(struct drm_file *file, struct bsxe_client_busy *arg);
#endif

#endif
