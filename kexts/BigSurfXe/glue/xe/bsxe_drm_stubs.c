// SPDX-License-Identifier: MIT
/*
 * DRM core symbols that vendored drm-kmod units reference but whose upstream source is not vendored because
 * its CONFIG is off (PLAN.md addendum A31). Each stub gives the answer the absent facility would give.
 */
#include <drm/drm_connector.h>
#include <drm/drm_utils.h>

#include "bsxe_xe_compat.h"

/*
 * CONFIG_DRM_PANEL_ORIENTATION_QUIRKS is off (build-plan.md section 3.3), so drm_panel_orientation_quirks.c is
 * not built; drm_connector.c (drm_connector_set_panel_orientation_with_quirk) still calls this. No quirk table
 * means no known orientation, which is what the Linux file returns for an unlisted panel. Display is off in
 * D0/D1 (#96), so no connector reaches this path; the stub only satisfies the link.
 */
int drm_get_panel_orientation_quirk(int width, int height)
{
	(void)width;
	(void)height;
	return DRM_MODE_PANEL_ORIENTATION_UNKNOWN;
}
