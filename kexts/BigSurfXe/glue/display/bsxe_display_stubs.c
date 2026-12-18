// SPDX-License-Identifier: MIT
/*
 * Stage profile disp only (#107): symbols the xe display objects
 * reference that neither the shim nor the 25G241 kernel defines. Each stub gives the answer of an absent
 * facility before display is probed.
 */
#include <linux/acpi.h>
#include <linux/notifier.h>

#include "intel_acpi.h"

#include "bsxe_display.h"

/*
 * LinuxKPI linux_acpi.c (excluded, build-config linuxkpi group) answers these from FreeBSD's ACPI subsystem.
 * By decision (#107/#45) xe does not receive ACPI brightness or lid events: brightness keys stay with macOS
 * (Type Cover/SAM lane) and reach the panel through the framebuffer's brightness path, which calls
 * intel_backlight directly. intel_opregion.c:1194/1275 register for the ACPI video notifications; both calls
 * succeed and no notifier is ever called.
 */
int register_acpi_notifier(struct notifier_block *nb)
{
	(void)nb;
	return 0;
}

int unregister_acpi_notifier(struct notifier_block *nb)
{
	(void)nb;
	return 0;
}

/*
 * xe_display.c:298 (suspend_to_idle) under CONFIG_ACPI_SLEEP: the sleep state being entered, as Linux's ACPI sleep
 * core reports it across device system PM. S4 selects the opregion D3cold branch; suspend-to-idle
 * stays in ACPI S0 and selects the opregion D1 and s2idle power-domain branches.
 */
static uint32_t bsxe_sleep_target = ACPI_STATE_S0;

void bsxe_display_set_sleep_target(uint32_t state)
{
	WRITE_ONCE(bsxe_sleep_target, state == BSXE_DISPLAY_SLEEP_S4 ? ACPI_STATE_S4 : ACPI_STATE_S0);
}

uint32_t acpi_target_system_state(void)
{
	return READ_ONCE(bsxe_sleep_target);
}

/*
 * drm-kmod's intel_acpi.c is a 12-line placeholder that omits this; Linux's (intel_acpi.c:340) registers the
 * acpi_video backlight interface, which macOS does not have (#45 owns brightness).
 */
void intel_acpi_video_register(struct intel_display *display)
{
	(void)display;
}
