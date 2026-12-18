/* SPDX-License-Identifier: MIT */
/*
 * KMS framebuffer import and GT-frequency platform-function contracts.
 *
 * The display calls BigSurfXeDrmNub with:
 *   "bsxeScanoutPin"    a = struct BsxeScanoutPin *
 *   "bsxeScanoutUnpin"  a = BsxeScanoutPin.pin
 *   "bsxeGtFreq"        a = struct BsxeGtFreq *
 *
 * With the display profile, bsxe_kms_nub.cpp imports the prepared descriptor as
 * a DRM framebuffer. There is no parallel GGTT mapping or pipe-vblank path.
 * Layouts are mirrored in kexts/BigSurfAccel/src/ScanoutFlip.hpp.
 */
#ifndef BSXE_SCANOUT_H
#define BSXE_SCANOUT_H

#include <stdint.h>

struct BsxeScanoutPin {                  /* version 1 */
	uint32_t version, format;        /* in: 1, BSXE_SCANOUT_FORMAT_* */
	void *memory;                    /* in: IOMemoryDescriptor * */
	uint32_t width, height;          /* in */
	uint64_t pitch;                  /* in: bytes per row */
	void *pin;                       /* out: DRM framebuffer reference */
	uint64_t gpuAddress;             /* out: zero for the KMS path */
};

struct BsxeGtFreq {                      /* version 1; primary GT */
	uint32_t version, limits;        /* in: 1; limits also reads cached limits */
	uint32_t act, min, max, rpe, rp0;/* out: MHz; act 0 in RC6 */
	int32_t err;                     /* out: 0, or -EAGAIN while GuC PC is not ready */
};

#define BSXE_SCANOUT_PIN_VERSION 1
#define BSXE_SCANOUT_FORMAT_BGRA 0x42475241u /* 'BGRA' */
#define BSXE_SCANOUT_FORMAT_L10R 0x6c313072u /* 'l10r' (DRM_FORMAT_XRGB2101010) */
#define BSXE_SCANOUT_FORMAT_RGHA 0x52476841u /* 'RGhA' (DRM_FORMAT_XBGR16161616F) */
#define BSXE_GT_FREQ_VERSION 1

#endif
