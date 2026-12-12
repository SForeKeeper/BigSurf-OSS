/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Thunderbolt control channel messages
 *
 * Copyright (C) 2014 Andreas Noever <andreas.noever@gmail.com>
 * Copyright (C) 2017, Intel Corporation
 */

// Host-order config DWORD layouts. The control channel swaps each DWORD before computing the wire CRC.
// Linux c03c1a14507d, drivers/thunderbolt/tb_msgs.h.
#pragma once

#include <stdint.h>

namespace bstb { namespace wire {

enum tb_cfg_space : uint32_t {
	TB_CFG_HOPS = 0,
	TB_CFG_PORT = 1,
	TB_CFG_SWITCH = 2,
	TB_CFG_COUNTERS = 3,
};

enum tb_cfg_error : uint32_t {
	TB_CFG_ERROR_PORT_NOT_CONNECTED = 0,
	TB_CFG_ERROR_LINK_ERROR = 1,
	TB_CFG_ERROR_INVALID_CONFIG_SPACE = 2,
	TB_CFG_ERROR_NO_SUCH_PORT = 4,
	TB_CFG_ERROR_ACK_PLUG_EVENT = 7, /* send as reply to TB_CFG_PKG_EVENT */
	TB_CFG_ERROR_LOOP = 8,
	TB_CFG_ERROR_HEC_ERROR_DETECTED = 12,
	TB_CFG_ERROR_FLOW_CONTROL_ERROR = 13,
	TB_CFG_ERROR_LOCK = 15,
	TB_CFG_ERROR_DP_BW = 32,
	TB_CFG_ERROR_ROP_CMPLT = 33,
	TB_CFG_ERROR_POP_CMPLT = 34,
	TB_CFG_ERROR_PCIE_WAKE = 35,
	TB_CFG_ERROR_DP_CON_CHANGE = 36,
	TB_CFG_ERROR_DPTX_DISCOVERY = 37,
	TB_CFG_ERROR_LINK_RECOVERY = 38,
	TB_CFG_ERROR_ASYM_LINK = 39,
};

/* common header */
struct tb_cfg_header {
	uint32_t route_hi:22;
	uint32_t unknown:10; /* highest order bit is set on replies */
	uint32_t route_lo;
} __attribute__((packed));

/* additional header for read/write packets */
struct tb_cfg_address {
	uint32_t offset:13; /* in dwords */
	uint32_t length:6; /* in dwords */
	uint32_t port:6;
	enum tb_cfg_space space:2;
	uint32_t seq:2; /* sequence number  */
	uint32_t zero:3;
} __attribute__((packed));

/* TB_CFG_PKG_READ, response for TB_CFG_PKG_WRITE */
struct cfg_read_pkg {
	struct tb_cfg_header header;
	struct tb_cfg_address addr;
} __attribute__((packed));

/* TB_CFG_PKG_WRITE, response for TB_CFG_PKG_READ */
struct cfg_write_pkg {
	struct tb_cfg_header header;
	struct tb_cfg_address addr;
	uint32_t data[64]; /* maximum size, tb_cfg_address.length has 6 bits */
} __attribute__((packed));

/* TB_CFG_PKG_ERROR */
struct cfg_error_pkg {
	struct tb_cfg_header header;
	enum tb_cfg_error error:8;
	uint32_t port:6;
	uint32_t reserved:16;
	uint32_t pg:2;
} __attribute__((packed));

struct cfg_ack_pkg {
	struct tb_cfg_header header;
};

constexpr uint32_t TB_CFG_ERROR_PG_HOT_PLUG = 0x2;
constexpr uint32_t TB_CFG_ERROR_PG_HOT_UNPLUG = 0x3;

/* TB_CFG_PKG_EVENT */
struct cfg_event_pkg {
	struct tb_cfg_header header;
	uint32_t port:6;
	uint32_t zero:25;
	bool unplug:1;
} __attribute__((packed));

static_assert(sizeof(tb_cfg_header) == 8, "tb_cfg_header layout");
static_assert(sizeof(tb_cfg_address) == 4, "tb_cfg_address layout");
static_assert(sizeof(cfg_read_pkg) == 12, "cfg_read_pkg layout");
static_assert(sizeof(cfg_write_pkg) == 268, "cfg_write_pkg layout");
static_assert(sizeof(cfg_error_pkg) == 12, "cfg_error_pkg layout");
static_assert(sizeof(cfg_ack_pkg) == 8, "cfg_ack_pkg layout");
static_assert(sizeof(cfg_event_pkg) == 12, "cfg_event_pkg layout");

} } // namespace bstb::wire
