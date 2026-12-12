/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Thunderbolt driver - NHI registers
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2018, Intel Corporation
 */

// BAR0 layout and device-visible descriptors for the Intel control ring pair.
// Linux c03c1a14507d, drivers/thunderbolt/nhi_regs.h.
#pragma once

#include <stdint.h>
#include "thunderbolt.h"

namespace bstb { namespace wire {

enum ring_flags : uint32_t {
	RING_FLAG_RAW = 1U << 30, /* ignore EOF/SOF mask, include checksum */
	RING_FLAG_ENABLE = 1U << 31,
};

/**
 * struct ring_desc - TX/RX ring entry
 * @phys: DMA mapped address of the frame
 * @length: Frame size in bytes (nhi.c:ring_write_descriptors and ring_work)
 * @eof: End of frame protocol defined field
 * @sof: Start of frame protocol defined field
 * @flags: Ring descriptor flags
 * @time: Fill with zero
 *
 * For TX set length/eof/sof.
 * For RX length/eof/sof are set by the NHI.
 */
struct ring_desc {
	uint64_t phys;
	uint32_t length:12;
	uint32_t eof:4;
	uint32_t sof:4;
	enum ring_desc_flags flags:12;
	uint32_t time; /* write zero */
} __attribute__((packed));

/* NHI registers in bar 0 */

/*
 * 16 bytes per entry, one entry for every hop (REG_CAPS)
 * 00: physical pointer to an array of struct ring_desc
 * 08: ring tail (set by NHI)
 * 10: ring head (index of first non posted descriptor)
 * 12: descriptor count
 */
constexpr uint32_t REG_TX_RING_BASE = 0x00000;

/*
 * 16 bytes per entry, one entry for every hop (REG_CAPS)
 * 00: physical pointer to an array of struct ring_desc
 * 08: ring head (index of first not posted descriptor)
 * 10: ring tail (set by NHI)
 * 12: descriptor count
 * 14: max frame sizes (anything larger than 0x100 has no effect)
 */
constexpr uint32_t REG_RX_RING_BASE = 0x08000;

/*
 * 32 bytes per entry, one entry for every hop (REG_CAPS)
 * 00: enum_ring_flags
 * 04: isoch time stamp ?? (write 0)
 * ..: unknown
 */
constexpr uint32_t REG_TX_OPTIONS_BASE = 0x19800;

/*
 * 32 bytes per entry, one entry for every hop (REG_CAPS)
 * 00: enum ring_flags
 *     If RING_FLAG_E2E_FLOW_CONTROL is set then bits 13-23 must be set to
 *     the corresponding TX hop id.
 * 04: EOF/SOF mask (ignored for RING_FLAG_RAW rings)
 * ..: unknown
 */
constexpr uint32_t REG_RX_OPTIONS_BASE = 0x29800;

/*
 * three bitfields: tx, rx, rx overflow
 * Every bitfield contains one bit for every hop (REG_CAPS).
 * New interrupts are fired only after ALL registers have been
 * read (even those containing only disabled rings).
 */
constexpr uint32_t REG_RING_NOTIFY_BASE = 0x37800;
constexpr uint32_t RING_NOTIFY_REG_COUNT(uint32_t hopCount) { return (31 + 3 * hopCount) / 32; }

constexpr uint32_t REG_RING_INTERRUPT_BASE = 0x38200;

constexpr uint32_t REG_RESET = 0x39898;
constexpr uint32_t REG_RESET_HRR = 1U << 0;

constexpr uint32_t REG_INT_THROTTLING_RATE = 0x38c00;
constexpr uint32_t REG_INT_THROTTLING_RATE_INTERVAL_MASK = 0xffffU;

/* Interrupt Vector Allocation */
constexpr uint32_t REG_INT_VEC_ALLOC_BASE = 0x38c40;
constexpr uint32_t REG_INT_VEC_ALLOC_BITS = 4;
constexpr uint32_t REG_INT_VEC_ALLOC_MASK = 0xfU;
constexpr uint32_t REG_INT_VEC_ALLOC_REGS = (32 / REG_INT_VEC_ALLOC_BITS);

/* nhi_probe() reads REG_CAPS[9:0] for the number of ring pairs. */
constexpr uint32_t REG_CAPS = 0x39640;

constexpr uint32_t REG_DMA_MISC = 0x39864;
constexpr uint32_t REG_DMA_MISC_INT_AUTO_CLEAR = 1U << 2;

static_assert(sizeof(ring_desc) == 16, "ring_desc layout");

} } // namespace bstb::wire
