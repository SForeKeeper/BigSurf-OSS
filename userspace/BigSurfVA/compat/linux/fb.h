/*
 * BigSurfVA compat (#450 E2): <linux/fb.h> for Darwin. media-driver reads the display size from
 * /dev/graphics/fb0 with FBIOGET_VSCREENINFO (ddi_decode_functions.cpp GetDisplayInfo, media_libva_decoder.cpp) and
 * uses 1280x720 when the open fails, which it always does on Darwin. Layout and number as Linux uapi/linux/fb.h.
 */
#ifndef BIGSURF_VA_COMPAT_LINUX_FB_H
#define BIGSURF_VA_COMPAT_LINUX_FB_H
#include <stdint.h>
#define FBIOGET_VSCREENINFO 0x4600
struct fb_bitfield { uint32_t offset, length, msb_right; };
struct fb_var_screeninfo {
    uint32_t xres, yres, xres_virtual, yres_virtual, xoffset, yoffset, bits_per_pixel, grayscale;
    struct fb_bitfield red, green, blue, transp;
    uint32_t nonstd, activate, height, width, accel_flags;
    uint32_t pixclock, left_margin, right_margin, upper_margin, lower_margin, hsync_len, vsync_len, sync, vmode, rotate,
             colorspace, reserved[4];
};
#endif
