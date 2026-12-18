// SPDX-License-Identifier: MIT
/*
 * Fork edit E-LKPI-KMSG: LinuxKPI's dev_emerg..dev_notice,
 * pr_emerg..pr_notice and WARN_ON/WARN_ON_ONCE print through these two functions instead of device_printf, log
 * and printf. The kernel message buffer (dmesg) gets the text it got before; messages at notice level or above are
 * also copied into the kext's log ring (debug.bigsurfxe_log) as `BigSurfXe: kmsg` lines, because the unified log
 * keeps nothing this kext prints (no BigSurfXe line, v1 included, in any log show or log stream since D1) and the
 * message buffer holds 128 KiB (msgbuf=4194304 is over XNU's 1 MiB limit and ignored) that other drivers refill
 * within minutes. dev_info, pr_info and the drm_dbg family stay out of the ring.
 */
#include <linux/device.h>
#include <linux/kernel.h>

#include "bsxe_hooks.h"
#include "bsxe_xe_compat.h"

/* device_printf formats into 256 bytes; xe's wedge notice alone is longer */
#define BSXE_KMSG_TEXT 512

/* glue/xe/bsxe_printf.c: vsnprintf that expands Linux's %pV (drm_printer dumps print "%pV") */
int bsxe_vsnprintf(char *buf, size_t size, const char *fmt, va_list ap);

int bsxe_kmsg_dev(int level, device_t dev, const char *fmt, ...)
{
	char buf[BSXE_KMSG_TEXT];
	const char *who = dev ? device_get_nameunit(dev) : "?";
	va_list ap;

	va_start(ap, fmt);
	bsxe_vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	printf("%s: %s", who, buf);   /* what NullMoth's device_printf printed */
	bsxe_log_kmsg(level, who, buf);
	return 0;
}

void bsxe_kmsg_log(int level, const char *fmt, ...)
{
	char buf[BSXE_KMSG_TEXT];
	va_list ap;

	va_start(ap, fmt);
	bsxe_vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	log(level, "%s", buf);        /* what the pr_* macros' log(9) printed */
	bsxe_log_kmsg(level, NULL, buf);
}
