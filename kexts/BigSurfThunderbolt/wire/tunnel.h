// SPDX-License-Identifier: GPL-2.0
/*
 * Thunderbolt driver - Tunneling support
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2019, Intel Corporation
 */
/*
 * Thunderbolt driver - bus logic (NHI independent)
 *
 * Copyright (c) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2018, Intel Corporation
 */

// Protocol adapter HopIDs from tunnel.c and path limits from tb.h,
// Linux drivers/thunderbolt at c03c1a14507d.
#pragma once
namespace bstb { namespace wire {
constexpr unsigned TB_USB3_HOPID = 8;
constexpr unsigned TB_PCI_HOPID = 8;
constexpr unsigned TB_DP_AUX_TX_HOPID = 8;
constexpr unsigned TB_DP_AUX_RX_HOPID = 8;
constexpr unsigned TB_DP_VIDEO_HOPID = 9;
constexpr unsigned TB_PATH_MIN_HOPID = 8;
constexpr unsigned TB_PATH_MAX_HOPS = 7 * 2;
constexpr unsigned USB4_SWITCH_MAX_DEPTH = 5;
}} // namespace bstb::wire
