/* SPDX-License-Identifier: MIT */
/*
 * Force-included into the xe-group units of stage profile disp only (#107): xe core, glue/xe, xe/display and the i915 display/soc code built with CONFIG_DRM_XE_DISPLAY. Other
 * profiles never see it. Each entry names the Linux header that provides the declaration transitively, which
 * the LinuxKPI copy does not.
 */
#ifndef BSXE_DISPLAY_COMPAT_H
#define BSXE_DISPLAY_COMPAT_H

/*
 * acpi_target_system_state (xe/display/xe_display.c:298 under CONFIG_ACPI_SLEEP): Linux reaches
 * <linux/acpi.h> through <linux/i2c.h>; LinuxKPI declares it in <acpi/acpi_bus.h> behind <linux/acpi.h>.
 */
#include <linux/acpi.h>

#endif
