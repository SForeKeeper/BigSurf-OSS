/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Thunderbolt service API
 *
 * Copyright (C) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2017, Intel Corporation
 * Authors: Michael Jamet <michael.jamet@intel.com>
 *          Mika Westerberg <mika.westerberg@linux.intel.com>
 */

// Raw control frame limits and descriptor framing for hop zero.
// Linux c03c1a14507d, include/linux/thunderbolt.h.
#pragma once

#include <stdint.h>

namespace bstb { namespace wire {

enum tb_cfg_pkg_type : uint32_t {
	TB_CFG_PKG_READ = 1,
	TB_CFG_PKG_WRITE = 2,
	TB_CFG_PKG_ERROR = 3,
	TB_CFG_PKG_NOTIFY_ACK = 4,
	TB_CFG_PKG_EVENT = 5,
};

enum ring_desc_flags : uint32_t {
	RING_DESC_COMPLETED = 0x2,
	RING_DESC_POSTED = 0x4,
	RING_DESC_INTERRUPT = 0x8,
};

constexpr uint32_t TB_FRAME_SIZE = 256;

} } // namespace bstb::wire
