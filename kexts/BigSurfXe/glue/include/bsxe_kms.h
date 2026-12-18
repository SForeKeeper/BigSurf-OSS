/* SPDX-License-Identifier: MIT */
/*
 * #107 S2 B0: contract between the KMS bridge in BigSurfXe (glue/xe/bsxe_kms_bridge.c) and the head framebuffers in
 * drivers/Display (KmsHead). Mirrored in drivers/Display/KmsHead.hpp
 * with size asserts.
 *
 * The framebuffer calls the BigSurfXeDrmNub platform functions
 *   "bsxeKmsBind"    a = struct BsxeKmsBind *
 *   "bsxeKmsUnbind"  a = BsxeKmsBind.head
 * bsxeKmsBind returns kIOReturnBadArgument (null, version, slot >= BSXE_KMS_SLOTS), kIOReturnUnsupported (display not
 * probed, or a build without the bridge), kIOReturnBusy (slot bound) or kIOReturnSuccess with ops and head set.
 * bsxeKmsUnbind returns after the last event callback has returned.
 *
 * Version 2 (#47 xe internal I2): BsxeKmsBind gains `dead`
 * and BsxeKmsHeadOps gains `check` and `backlightInfo`, both appended, so a version-1 caller keeps its layout (the
 * bridge reads `dead` only from a version-2 request; a version-1 caller never calls past `backlight`). Binding a
 * head whose CRTC xe adopted lit from the firmware runs the claim commit before bsxeKmsBind returns: one blocking
 * commit of the current mode on the head buffer, modeset allowed (a full modeset or a fastset, as Linux decides).
 * A failed claim refuses the bind with kIOReturnError and leaves the head unbound. From then on flips cannot
 * modeset: a flip whose commit would need one is refused with -EINVAL (the caller copies) and never completes.
 *
 * Version 3 (#121 B2): setMode of a mode with the current
 * mode's size, on the memory and pitch of the current head buffer, while the head is lit, first commits only the
 * CRTC's mode without allowing a modeset (as a KMS client without DRM_MODE_ATOMIC_ALLOW_MODESET). When Linux takes it
 * (a rate change it can make as a fastset, or the current mode again) setMode returns 1: the plane keeps the surface
 * it shows and the vblank event runs on. Otherwise, and for version-1/2 callers in every case, it returns 0 after the
 * blocking modeset that puts `memory` on the plane. The bridge accepts versions 1-3; a version-3 caller that a
 * version-2 bridge refuses binds again with version 2.
 *
 * Version 4 (#128 X6e): BsxeKmsHeadOps gains `sdp`, appended. The
 * bridge holds one 36-byte DisplayPort SDP per head (Apple's EDR packet, header 00 04 20 00) and writes it into the
 * head transcoder's GMP data-island slot with Linux's own dig_port->write_infoframe (hsw_write_infoframe,
 * HDMI_PACKET_TYPE_GAMUT_METADATA): at once when the head is lit on DisplayPort, again after every commit of the head
 * that is not a flip (a modeset or fastset runs intel_dp_set_infoframes, which clears the GMP enable). The bridge
 * accepts versions 1-4; a version-4 caller that a version-3 bridge refuses binds again with version 3.
 *
 * Version 5 (#128 X5b-1): scanout formats. BsxeKmsFlip gains
 * `format`, BsxeKmsHeadOps gains `setModeFormat`, BsxeKmsBind gains `format` and `deep`, all appended. Formats are
 * the macOS FourCCs BSXE_KMS_FORMAT_*: 'BGRA' = DRM_FORMAT_XRGB8888, 'l10r' = DRM_FORMAT_XRGB2101010, 'RGhA' =
 * DRM_FORMAT_XBGR16161616F; anything else is refused. The head buffer has a format (bind's, setModeFormat's; BGRA
 * for setMode and for every version-1..4 head). A flip names the format of its pin (BGRA for a version-1..4 head):
 * the pin's framebuffer must be of that format, else -EINVAL (the caller copies), and a format change between two
 * flips is an ordinary plane update. setModeFormat is setMode with the head buffer's format; its rate-only result 1
 * also needs the head buffer's current format. `deep` = 1: the head offers a depth above 8 bits; snapshots of a
 * version-5 deep head carry Linux's pipe depth for each mode in BsxeKmsMode.pipeBpp (0: not planned). #128 X5b-3:
 * a deep head's modesets, checks, recoveries, rate changes and wakes are planned with DSC forced (30 bpp) when Linux
 * plans them below 30 bpp and the sink has DSC; slot 0 (the eDP panel) is never deep. The bridge accepts versions 1-5; a version-5 caller that a version-4 bridge refuses binds again with version 4.
 *
 * Version 6 (#604, Night Shift): BsxeKmsHeadOps gains `gamma`, appended. gamma(head, lut, BSXE_KMS_GAMMA_ENTRIES)
 * keeps a post-CSC gamma table of 3 x 1024 16-bit entries (red, then green, then blue, 0 = black, 0xffff = full) as
 * the CRTC's `gamma_lut` (a drm_color_lut[1024] blob, which Linux's icl_gamma_mode turns into the 10-bit gamma mode;
 * a 256-entry table would select the 8-bit mode and cut 10-bit scanout); entries 0 (lut ignored) turns the gamma
 * stage off. The table goes to Linux in a commit of the CRTC alone with color_mgmt_changed, without allowing a
 * modeset, from the bridge's work within a frame (never with a flip: in this tree a LUT change on a DSB flip is not
 * loaded, see bsxe_kms_gamma_fn); a newer table replaces one not yet committed. Every later modeset, rate change,
 * wake or recovery of the head carries the table, on whichever CRTC the head lights. Returns 0 (kept; an unlit head
 * gets it with its next modeset), -EINVAL another entry count or a null lut, -ENOMEM. The bridge accepts versions
 * 1-6; a version-6 caller that a version-5 bridge refuses binds again with version 5.
 *
 * #838/#839 (VRR6/VRR7): with bigsurf-vrr=1 the snapshot's `vrr` word carries Linux's
 * VRR facts of the sink (bit 31: the connector's vrr_capable property; bits 0-11 and 12-23: display_info.monitor_range
 * min_vfreq and max_vfreq in Hz, from the EDID range descriptor) and BSXE_KMS_MODE_FLAG_JOINED marks each mode Linux runs
 * on joined pipes (intel_dp_num_joined_pipes > 1); without the boot argument both stay 0, as from a bridge before #838.
 * setMode's and setModeFormat's mode may then carry BSXE_KMS_MODE_VRR: the mode with Linux's VRR on (the CRTC's
 * vrr_enabled; vmax is the one Linux computes from the EDID minimum, which is the head's twin's vtotal plus its
 * verticalBlankingExtension). It is refused with -EINVAL while `vrr` does not say capable; a mode on joined pipes takes
 * it like any other (#968 VRR12, fork edit E-DISP-VRR-JOINER). A mode
 * change turns VRR off in its own fastset first and on again after, so no modeset or rate change runs with VRR on.
 *
 * Version 8 (#841 VRR9): BsxeKmsFlip gains `vrr`, appended, a pointer to the
 * caller's struct BsxeKmsFlipVrr (valid during the call; null: no request). On a head whose CRTC runs the VRR twin
 * (setMode with BSXE_KMS_MODE_VRR and Linux's vrr_enabled on) the bridge answers the request and commits the flip in
 * the same call, without waiting for the requested time: flip never sleeps for a present time, so a caller may hold
 * its gate across it. The commit runs as any flip does (Linux's vblank evasion and the arm in intel_pipe_update_end),
 * and the transcoder places the latch: at the flipline (vmin) for a push before it, at once past it, never later
 * than vmax. The answer is vrr = 1, minFrame and maxFrame, the outcome and `target`.
 * minFrame and maxFrame are the mode's own shortest and longest frame (Linux's vmin and vmax, mach_absolute_time
 * units), the same for every flip of the mode whatever limits it carried: they are what the caller reports to
 * WindowServer, which reads its display's frame range from them (Apple's framebuffer reports its timing's limits the
 * same way). `target` is the requested time clamped into the current frame's [start + shortest, start + longest]
 * (start: the CRTC's last vblank; shortest/longest: Linux's vmin plus minLines and plus maxLines, within
 * [vmin, vmax], as Apple's Validate_Populate_OS_Req_Min_Max). The limits are state: a flip with limits = 1 sets
 * them, a flip with limits = 0 keeps the last ones, and a mode or VRR change returns to [vmin, vmax]. The latch
 * the bridge aims at is the requested time itself, whatever the limits, within the transcoder's
 * [start + vmin, start + vmax]. At the flipline that is where Linux's push with the commit latches the flip. For a
 * later time the bridge keeps the commit's push and sends it from a timer one guardband before that time, so the
 * flip latches at the time or up to the timer's lateness after it, never before it, and at vmax at the latest. A
 * blocking commit on the head (pointer image, gamma, rate) sends a kept push at once instead of waiting for it. Any other head, flip or request is committed at once with vrr = 0. The bridge
 * accepts versions 1-8; a version-8 caller that a version-7 bridge refuses binds again with version 7.
 *
 * Version 10: BsxeKmsHeadOps gains `reclaim(head, want)`, appended. The bridge has no lid input, so the framebuffer
 * says with it whether it wants a head that is unlit while its sink is connected; it calls before it raises its own
 * connect change, and no commit runs inside the call.
 * want = 1: a framebuffer that turned a head off with `disable` while its sink stayed connected (the panel, lid
 * closed beside an external monitor) wants the head lit again. A head disabled that way is left out when the pipes
 * are shared out, so another head may hold every pipe by then: three pipes carry one monitor on two joined pipes and
 * a second monitor on the third. 0: a pipe is free, the next setMode lights the head. 1: the pipes are held by
 * another head's joined mode; the head's snapshot is a disconnected one (the hotplug pass issued it with a `connect`
 * when the joined mode was lit; if that pass has not run yet, reclaim issues it under a new epoch without a
 * `connect`, and a setMode with the old epoch answers -ESTALE), the bridge withdraws the other head's joined modes,
 * and `connect` follows when the pipe that head releases can light this one (the wait is counted, not bounded:
 * bsxe_kms_join_settle).
 * want = 0: the framebuffer does not want the unlit head after all (the lid closed again before the panel was lit).
 * The head is left out of the pipes' share again, as after `disable`, and the other heads' joined modes are listed
 * again; a head held disconnected stays so until a pipe is free. `disable` does not say this for an unlit head: the
 * framebuffer also sends it for a head it still wants (the offline mode set of a head it latched disconnected).
 * Returns 0; a lit head is not changed.
 * A version-10 caller that a version-9 bridge refuses binds again with version 9 and has no reclaim.
 *
 * Version 11 (#1028): HDR10 on a deep head. No struct or op changes; two flags.
 * BSXE_KMS_MODE_FLAG_HDR10 in a snapshot mode of a version-11 deep head: the mode can be set with HDR10. The bridge
 * sets it when the connector has Linux's Colorspace and HDR_OUTPUT_METADATA properties, the sink takes colorimetry
 * in the VSC SDP (DPCD 0x2210 bit 3, Linux's intel_dp->colorimetry_support), its EDID declares SMPTE ST 2084 with
 * static metadata type 1 (CTA-861 HDR static metadata block, as Linux parsed it), and Linux plans the mode's pipe
 * at 30 bpp or more (BsxeKmsMode.pipeBpp).
 * BSXE_KMS_MODE_HDR10 in the mode index of setMode, setModeFormat and setModeSource (beside BSXE_KMS_MODE_VRR): the
 * mode with HDR10 signalled. The two bits are independent: an HDR10 index without BSXE_KMS_MODE_VRR turns Linux's VRR
 * off like any other index without it, which is how the framebuffer sets every HDR10 mode (WindowServer treats a
 * mode with HDR10 dynamic range as a fixed-rate one). The modeset then carries what a Linux compositor sets for HDR10: Colorspace =
 * BT2020_RGB (the VSC SDP's colorimetry) and HDR_OUTPUT_METADATA = static metadata type 1 with EOTF ST 2084, the
 * BT.2020 primaries and D65 white point, and the luminances the sink's EDID block declares (maximum and
 * frame-average in cd/m2, minimum in 0.0001 cd/m2; 0 for a value the block leaves out), which Linux sends as the
 * CTA-861.3 Dynamic Range and Mastering infoframe SDP. Pixels are the caller's: the bridge programs no transfer
 * function, so the surfaces it is given must be ST 2084 encoded BT.2020 RGB. A change of the HDR10 state is a full
 * modeset in Linux (a blank of about a second), also for the mode already lit on the buffer already shown; setMode
 * then answers 0, never 1. The state belongs to the mode set: an index without the flag turns HDR10 off, every
 * later modeset the bridge makes for the head by itself (wake, link recovery, relight) keeps the state, and an
 * unbind forgets it. -EINVAL for a mode without BSXE_KMS_MODE_FLAG_HDR10 (the head is then as it was). While HDR10
 * is on, `sdp` answers -EBUSY and keeps nothing: Linux's HDR infoframe uses the GMP slot; turning HDR10 on forgets
 * a held packet. A version-11 caller that a version-10 bridge refuses binds again with version 10 and sees no
 * HDR10 flag.
 *
 * Ops return 0 or a negative errno (setMode also 1, above). setMode's mode is an index into modes[] of the snapshot whose epoch is passed
 * (the framebuffer's mode IDs are 0x1000 + index). Locking: done runs on xe's interrupt thread with DRM's event_lock
 * and the fence lock held, and vblankEnable takes event_lock, so done and connect call no op, and the framebuffer
 * calls ops without holding any lock done takes.
 *
 * Plain C with <stdint.h> types so the C++ nub, the xe-group C units and drivers/Display can include it.
 */
#ifndef BSXE_KMS_H
#define BSXE_KMS_H

#include <stdint.h>

#define BSXE_KMS_VERSION 11        /* HDR10 mode flags (#1028); the bridge also accepts 1..10 unchanged */
/* #989 "bsxeKmsTransaction" (a = struct BsxeKmsTransaction *), from BigSurfAccel's display pipe when a WindowServer
 * transaction that will flip `slot`'s plane begins, before it waits for the surface's fence. `slot` is the head's
 * IOFBDependentIndex, the index BigSurfAccel pairs a pipe with its framebuffer by. kIOReturnSuccess: noted.
 * kIOReturnNotReady: the bridge has not started or the head is not bound; the next transaction calls again.
 * kIOReturnBadArgument: null, another version, slot >= BSXE_KMS_SLOTS. A nub before #989 does not know the name
 * (kIOReturnUnsupported, as with display not probed). After any answer but Success and NotReady the caller stops
 * calling, and a head that is never called decides its pointer pushes as before #989. Never blocks. */
#define BSXE_KMS_TRANSACTION_VERSION 1
struct BsxeKmsTransaction { uint32_t version, slot; };
#define BSXE_KMS_GAMMA_ENTRIES 1024 /* version 6, gamma: entries per channel */
#define BSXE_KMS_SDP_BYTES 36       /* version 4, sdp: header and 32 data bytes */
#define BSXE_KMS_FORMAT_BGRA 0x42475241u   /* version 5: 'BGRA', DRM_FORMAT_XRGB8888, 4 bytes per pixel */
#define BSXE_KMS_FORMAT_L10R 0x6c313072u   /* 'l10r', DRM_FORMAT_XRGB2101010 (kIO30BitDirectPixels), 4 bytes */
#define BSXE_KMS_FORMAT_RGHA 0x52476841u   /* 'RGhA', DRM_FORMAT_XBGR16161616F (half float), 8 bytes */
#define BSXE_KMS_SLOTS 4            /* 0 eDP; 1..3 physical DP or dynamic MST stream connectors */
#define BSXE_KMS_MAX_MODES 64
#define BSXE_KMS_EDID_MAX 1024      /* 8 blocks */
struct BsxeKmsMode {                /* 56 bytes; the ten numbers of BigSurfPanelTiming first */
    uint64_t clockHz;
    uint32_t hActive, hTotal, hSyncStart, hSyncEnd, vActive, vTotal, vSyncStart, vSyncEnd;
    uint32_t sync;                  /* bit 0 +h, bit 1 +v */
    uint32_t flags;                 /* BSXE_KMS_MODE_FLAG_*: bit 0 preferred, bit 1 current, bit 2 default, ... */
    uint32_t refreshMilliHz;
    uint32_t pipeBpp;               /* version 5, deep head: Linux's pipe bpp for the mode, 0 not planned */
};
struct BsxeKmsSnapshot {
    uint32_t version, epoch, connected, modeCount, edidBytes, widthMm, heightMm;
    uint32_t vrr;                   /* #838: BSXE_KMS_VRR_* (0: not capable, or bigsurf-vrr absent) */
    struct BsxeKmsMode modes[BSXE_KMS_MAX_MODES];
    uint8_t edid[BSXE_KMS_EDID_MAX];
};
struct BsxeKmsFlipVrr {             /* version 8: one flip's present request (in) and what the bridge made of it (out) */
    uint64_t present;               /* in: the requested latch, mach_absolute_time units; 0 none */
    uint32_t minLines, maxLines;    /* in: lines over Linux's vmin of the shortest and the longest frame */
    uint32_t limits;                /* in: 1 minLines and maxLines are given; 0 the last given ones stay */
    uint32_t vrr;                   /* out: 1 committed on the VRR twin with VRR on */
    uint32_t outcome;               /* out: BSXE_KMS_PRESENT_* */
    uint32_t sequence;             /* #963 in: flip request sequence, 0 from older callers */
    uint64_t minFrame, maxFrame;    /* out (vrr 1): the mode's shortest and longest frame, mach units */
    uint64_t target;                /* out: the requested latch clamped into the frame, mach units; 0 for an
                                     * outcome that names none (NONE, FREE, PAST, NO_FRAME) */
};
struct BsxeKmsFlip { void *pin; uint32_t width, height; uint64_t pitch;
                     void (*done)(void *ctx, uint64_t tick); void *ctx;
                     uint32_t format, reserved;   /* version 5: BSXE_KMS_FORMAT_* of pin (of the head buffer) */
                     struct BsxeKmsFlipVrr *vrr; };   /* version 8, in: null without a request */
struct BsxeKmsEvents {              /* bridge → framebuffer; no head mutex held */
    void *ctx;
    void (*connect)(void *ctx, uint32_t epoch);               /* hotplug work thread */
    void (*vblank)(void *ctx, uint64_t tick, uint64_t count); /* vblank worker */
};
struct BsxeKmsPlan {                /* version 2, check: what Linux computed for a mode; nothing was written */
    uint32_t portClockKHz, lanes, pipeBpp;   /* link rate per lane, lane count, bits per pixel of the pipe */
    uint32_t dsc;                   /* 1: DSC compression on */
    uint32_t cdclkKHz;              /* CDCLK the commit would run at */
    uint32_t modeset;               /* 1: a full modeset; 0: a fastset or no change */
};
struct BsxeKmsBacklight {           /* version 2, backlightInfo */
    uint32_t level, max;            /* the panel's level and range (intel_panel backlight.level/max) */
    uint32_t enabled;               /* 1: Linux has the backlight enabled */
    uint32_t kind;                  /* BSXE_KMS_BACKLIGHT_*: the functions Linux installed for this panel */
};
/* Version 7: a new immutable padded square B,G,R,A descriptor (size 64/128/256), or memory NULL to reuse
 * the saved image (size ignored). x/y are signed, unclipped top-left coordinates after subtracting hotspot;
 * Linux clips the cursor plane. visible is 0/1; show without an image is -EINVAL. Offline requests are
 * saved and restored by the next modeset/power-on. Failed requests leave saved image/position/visibility
 * unchanged. A successful import retains memory independently of the caller. Thread context, may block. */
struct BsxeKmsCursor {
    void *memory;
    uint32_t size;
    int32_t x, y;
    uint32_t visible;
};
struct BsxeKmsHeadOps {             /* 0 or -errno; thread context that may block, except as noted */
    int (*snapshot)(void *head, struct BsxeKmsSnapshot *out);
    int (*setMode)(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch); /* -ESTALE: old epoch;
                                                                    * version 3: 1 = rate only, plane kept */
    int (*disable)(void *head);
    int (*power)(void *head, uint32_t on);
    int (*flip)(void *head, const struct BsxeKmsFlip *request);  /* -EINVAL copy, -EBUSY refused, -ENODEV offline */
    int (*vblankEnable)(void *head, uint32_t on);                /* callable from the vblank event */
    int (*backlight)(void *head, uint32_t set, uint32_t *level, uint32_t *max);
    /* version 2 */
    /* drm_atomic_check_only of mode `mode` of the epoch's snapshot on the head's CRTC (else the first free one),
     * modeset allowed; nothing is committed. -ESTALE old epoch, -ENODEV disconnected, -EINVAL index, check errors */
    int (*check)(void *head, uint32_t epoch, uint32_t mode, struct BsxeKmsPlan *out);
    int (*backlightInfo)(void *head, struct BsxeKmsBacklight *out);  /* slot 0 only; -ENODEV without a backlight */
    /* version 4 */
    /* bytes == BSXE_KMS_SDP_BYTES: keep the packet and write it now when lit (0, or the write's error; -ENODEV:
     * not lit or not DisplayPort, kept for the next commit); bytes == 0: forget it and clear the GMP enable.
     * Slots 1..3 only (-EINVAL otherwise, and for any other size). */
    int (*sdp)(void *head, const uint8_t *packet, uint32_t bytes);
    /* version 5: setMode with the format of memory (BSXE_KMS_FORMAT_*; -EINVAL another); same results */
    int (*setModeFormat)(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format);
    /* version 6: the post-CSC gamma table (above); lut = 3 x entries uint16_t, entries BSXE_KMS_GAMMA_ENTRIES or 0 */
    int (*gamma)(void *head, const uint16_t *lut, uint32_t entries);
    /* version 7 (#761): cursor plane only; no primary flip, composite or flip-complete event */
    int (*cursor)(void *head, const struct BsxeKmsCursor *request);
    /* version 9 (#1043): setModeFormat for a head buffer of width x height pixels that is not the mode's active
     * size. The primary plane scales the whole buffer to the whole mode (Linux's plane scaler, skl_scaler.c), and
     * until the next setMode a flip's width and height are this size. An unbind keeps the buffer and the scaling; the
     * next bind with memory ends them with one commit on that memory at the mode's size (a head that is dark, or
     * whose commit is refused, keeps them until setMode). The cursor plane is not scaled: a caller
     * hides the cursor first and draws it into the buffer. Same results; -EINVAL also for a zero size and for a
     * size Linux's plane check refuses (the head is then as it was). */
    int (*setModeSource)(void *head, uint32_t epoch, uint32_t mode, void *memory, uint64_t pitch, uint32_t format,
                         uint32_t width, uint32_t height);
    /* version 10 (#626), the header comment's "Version 10". want = 1: the head `disable` turned off with its sink
     * connected is wanted lit again. 0: a pipe is free for the next setMode; 1: held disconnected until another
     * head's joined mode releases a pipe, then `connect`. A lit head, and one already held, answer without a change.
     * want = 0: the unlit head is not wanted; it is left out of the pipes' share as after `disable`. Returns 0. */
    int (*reclaim)(void *head, uint32_t want);
};
struct BsxeKmsBind {                /* "bsxeKmsBind" a = struct BsxeKmsBind *; "bsxeKmsUnbind" a = head */
    uint32_t version, slot;         /* in */
    struct BsxeKmsEvents events;    /* in */
    void *memory; uint64_t pitch;   /* in: the head buffer of the current mode (slot 0: the RAM block), or null */
    const struct BsxeKmsHeadOps *ops; void *head;   /* out */
    /* version 2, in, may be null: the head cannot show a picture any more (BSXE_KMS_DEAD_*); hotplug work thread,
     * no head mutex held, like connect. Once per failure; a later successful setMode makes the head live again. */
    void (*dead)(void *ctx, int32_t reason);
    /* version 5, in: the format of memory (BSXE_KMS_FORMAT_*); deep = 1: the head offers a depth above 8 bits */
    uint32_t format, deep;
};

#define BSXE_KMS_MODE_SYNC_HPOS      (1u << 0)
#define BSXE_KMS_MODE_SYNC_VPOS      (1u << 1)
#define BSXE_KMS_MODE_FLAG_PREFERRED (1u << 0)
#define BSXE_KMS_MODE_FLAG_CURRENT   (1u << 1)
#define BSXE_KMS_MODE_FLAG_DEFAULT   (1u << 2) /* #120: the mode the bridge's claim (or link relight) lit */
#define BSXE_KMS_MODE_FLAG_JOINED    (1u << 3) /* #838, bigsurf-vrr: Linux runs the mode on joined pipes */
#define BSXE_KMS_MODE_FLAG_HDR10     (1u << 4) /* version 11: the mode can be set with BSXE_KMS_MODE_HDR10 */
#define BSXE_KMS_MODE_VRR            (1u << 31) /* #838: setMode's mode index with VRR on */
#define BSXE_KMS_MODE_HDR10          (1u << 30) /* version 11: setMode's mode index with HDR10 signalled */
#define BSXE_KMS_VRR_CAPABLE         (1u << 31) /* #838: snapshot vrr: Linux's vrr_capable */
#define BSXE_KMS_VRR_MIN_HZ(v)       ((v) & 0xfffu)
#define BSXE_KMS_VRR_MAX_HZ(v)       (((v) >> 12) & 0xfffu)
/* #841: BsxeKmsFlipVrr.outcome */
#define BSXE_KMS_PRESENT_NONE        0u /* not on the VRR twin (or no request): committed at once, vrr 0 */
#define BSXE_KMS_PRESENT_FREE        1u /* VRR twin, no requested time: committed at once */
#define BSXE_KMS_PRESENT_HONOURED    2u /* requested inside the frame's range: target is the requested time */
#define BSXE_KMS_PRESENT_PAST        3u /* the requested time had passed: committed at once */
#define BSXE_KMS_PRESENT_CLAMP_MAX   4u /* requested after the frame's latest latch: target is that latch */
#define BSXE_KMS_PRESENT_CLAMP_MIN   5u /* requested before the frame's earliest latch: target is that latch */
#define BSXE_KMS_PRESENT_NO_FRAME    6u /* the CRTC's last vblank is older than a longest frame: committed at once */
#define BSXE_KMS_PRESENT_LOST        7u /* reserved: a bridge that waits for the target answers it when VRR went off
                                         * during the wait (vrr 0); this bridge waits for none and never answers it */
#define BSXE_KMS_BACKLIGHT_NONE      0u
#define BSXE_KMS_BACKLIGHT_PWM       1u /* the PCH PWM controller from the VBT (cnp_pwm_funcs) */
#define BSXE_KMS_BACKLIGHT_VESA_AUX  2u /* VESA eDP DPCD backlight (intel_dp_vesa_bl_funcs) */
#define BSXE_KMS_BACKLIGHT_INTEL_AUX 3u /* Intel HDR DPCD backlight (intel_dp_hdr_bl_funcs) */
#define BSXE_KMS_BACKLIGHT_OTHER     4u
/* dead reasons */
#define BSXE_KMS_DEAD_LINK 1            /* link status BAD on the current mode after the bridge's one recommit */
/* sizes of the version-1 structs (the prefix a version-1 caller has) */
#define BSXE_KMS_BIND_V1_BYTES 64
#define BSXE_KMS_OPS_V1_BYTES 56
#define BSXE_KMS_OPS_V3_BYTES 72
#define BSXE_KMS_OPS_V4_BYTES 80
#define BSXE_KMS_BIND_V4_BYTES 72
#define BSXE_KMS_FLIP_V4_BYTES 40
#define BSXE_KMS_OPS_V5_BYTES 88
#define BSXE_KMS_OPS_V6_BYTES 96
#define BSXE_KMS_FLIP_V7_BYTES 48
#define BSXE_KMS_OPS_V8_BYTES 104
#define BSXE_KMS_OPS_V9_BYTES 112

#ifdef __cplusplus
static_assert(sizeof(struct BsxeKmsMode) == 56, "BsxeKmsMode layout");
static_assert(sizeof(struct BsxeKmsSnapshot) == 4640, "BsxeKmsSnapshot layout");
static_assert(sizeof(struct BsxeKmsFlip) == 56, "BsxeKmsFlip layout");
static_assert(sizeof(struct BsxeKmsFlipVrr) == 56, "BsxeKmsFlipVrr layout");
static_assert(sizeof(struct BsxeKmsCursor) == 24, "BsxeKmsCursor layout");
static_assert(sizeof(struct BsxeKmsEvents) == 24, "BsxeKmsEvents layout");
static_assert(sizeof(struct BsxeKmsHeadOps) == 120, "BsxeKmsHeadOps layout");
static_assert(sizeof(struct BsxeKmsBind) == 80, "BsxeKmsBind layout");
static_assert(sizeof(struct BsxeKmsPlan) == 24, "BsxeKmsPlan layout");
static_assert(sizeof(struct BsxeKmsBacklight) == 16, "BsxeKmsBacklight layout");
#else
_Static_assert(sizeof(struct BsxeKmsMode) == 56, "BsxeKmsMode layout");
_Static_assert(sizeof(struct BsxeKmsSnapshot) == 4640, "BsxeKmsSnapshot layout");
_Static_assert(sizeof(struct BsxeKmsFlip) == 56, "BsxeKmsFlip layout");
_Static_assert(sizeof(struct BsxeKmsFlipVrr) == 56, "BsxeKmsFlipVrr layout");
_Static_assert(sizeof(struct BsxeKmsCursor) == 24, "BsxeKmsCursor layout");
_Static_assert(sizeof(struct BsxeKmsEvents) == 24, "BsxeKmsEvents layout");
_Static_assert(sizeof(struct BsxeKmsHeadOps) == 120, "BsxeKmsHeadOps layout");
_Static_assert(sizeof(struct BsxeKmsBind) == 80, "BsxeKmsBind layout");
_Static_assert(sizeof(struct BsxeKmsPlan) == 24, "BsxeKmsPlan layout");
_Static_assert(sizeof(struct BsxeKmsBacklight) == 16, "BsxeKmsBacklight layout");
#endif

#endif
